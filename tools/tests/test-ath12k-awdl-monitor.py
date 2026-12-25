#!/usr/bin/env python3
"""Check what an AWDL window takes from the receive path and gives back (patches 0013 and 0014).

The WCN7850 puts every frame its monitor hears into one destination ring of 1024 frames, along with the receive
buffers and link descriptors of the station. The first part runs the driver's own loop over such a ring: a PPDU is
taken whole however little of the pass's budget is left, and when the window has closed nothing stays behind. The
second counts the filter commands: only the MAC that listens is changed, and it alone is put back.
"""
from pathlib import Path
import re
import subprocess
import tempfile

root = Path(__file__).resolve().parents[2]
driver = root / "xnu-deps/build/ath12k/src/ath12k"
if not (driver / "wifi7/dp_mon.c").is_file():
    print("SKIP: run tools/mk-ath12k.sh fetch first")
    raise SystemExit(77)


def section(text, begin, end="\n}\n"):
    start = text.index(begin)
    return text[start:text.index(end, start) + len(end)]


drain = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
typedef uint32_t u32;
#define RING 1024
#define DP_NOT_PPDU_ID_WRAP_AROUND 20000
#define DP_PPDU_STATUS_START 0
#define ATH12K_DBG_DATA 0
#define GFP_ATOMIC 0
#define LIST_HEAD(name) int name = 0
#define kzalloc_obj(object, flags) calloc(1, sizeof(object))
#define kfree free
#define ath12k_dbg(...) ((void)0)
#define spin_lock_bh(lock) assert(!(*(lock))++)
#define spin_unlock_bh(lock) assert(!--(*(lock)))
struct ieee80211_hw { struct ath12k *ar; };
struct sk_buff { u32 ppdu; };
struct napi_struct { int unused; };
struct dp_mon_mpdu { struct sk_buff *head, *tail; int err_bitmap, decap_format; };
struct ath12k_pdev_mon_stats { u32 dest_mon_not_reaped, dest_mon_stuck, dest_mpdu_done, dest_ppdu_done; };
struct hal_rx_mon_ppdu_info { u32 ppdu_id; };
struct ath12k_mon_data {
	struct ath12k_pdev_mon_stats rx_mon_stats;
	struct hal_rx_mon_ppdu_info mon_ppdu_info;
	int mon_lock, mon_ppdu_status, err_bitmap, decap_format;
	uintptr_t mon_last_linkdesc_paddr;
};
struct dp_srng { void *vaddr; int ring_id; };
struct ath12k_dp { struct dp_srng rxdma_err_dst_ring[1]; int rx_refill_buf_ring; u32 mon_dest_ring_stuck_cnt; };
struct hal_srng { int lock; unsigned tp, hp, cached_hp; };
struct ath12k_base { struct { int num_rxdma_dst_ring; } *hw_params; struct { struct hal_srng srng_list[1]; } hal; struct ath12k_dp *dp; };
struct ath12k { struct ath12k_base *ab; bool monitor_started; struct { struct ath12k_mon_data mon_data; } dp; struct ieee80211_hw *hw; };
#define ath12k_ab_to_dp(base) ((base)->dp)
#define ath12k_ar_to_hw(radio) ((radio)->hw)
#define ath12k_hw_to_ah(handle) (handle)
#define ath12k_ah_to_ar(handle, index) ((handle)->ar)
/* a frame in the ring: its PPDU, its receive buffers; 0 buffers: its descriptor makes no sense */
static struct { u32 ppdu, buffers; } ring[RING];
static bool listening;
static unsigned returned, delivered, wrong, passes;
static bool lx_awdl_listening(struct ieee80211_hw *hw) { return listening; }
static void ath12k_hal_srng_access_begin(struct ath12k_base *ab, struct hal_srng *s) { assert(s->lock); s->cached_hp = s->hp; }
static void ath12k_hal_srng_access_end(struct ath12k_base *ab, struct hal_srng *s) { assert(s->lock); }
static void *ath12k_hal_srng_dst_peek(struct ath12k_base *ab, struct hal_srng *s) {
	assert(++passes < 100000);		/* (the loop ends) */
	return s->tp == s->cached_hp ? NULL : &ring[s->tp % RING];
}
static void *ath12k_hal_srng_dst_get_next_entry(struct ath12k_base *ab, struct hal_srng *s) { assert(s->tp != s->cached_hp); return &ring[s->tp++ % RING]; }
static int ath12k_hal_srng_dst_num_free(struct ath12k_base *ab, struct hal_srng *s, bool sync) { assert(s->lock && sync); return (int)(s->hp - s->tp); }
static void ath12k_dp_rx_bufs_replenish(struct ath12k_dp *dp, int *rx, int *list, unsigned count) { returned += count; }
""" + section((driver / "dp_mon.c").read_text(), "u32 ath12k_dp_mon_comp_ppduid(") + r"""
static u32
ath12k_wifi7_dp_rx_mon_mpdu_pop(struct ath12k *ar, int mac_id, void *entry, struct sk_buff **head, struct sk_buff **tail,
    int *used, u32 *npackets, u32 *ppdu_id)
{
	__typeof__(ring[0]) *frame = entry;

	if (frame->buffers == 0 || ath12k_dp_mon_comp_ppduid(frame->ppdu, ppdu_id)) return 0;
	*head = *tail = malloc(sizeof(**head));
	(*head)->ppdu = frame->ppdu;
	return frame->buffers;
}
static int
ath12k_wifi7_dp_mon_rx_deliver(void *dp, struct dp_mon_mpdu *mpdu, struct hal_rx_mon_ppdu_info *info, struct napi_struct *napi)
{
	if (listening) {
		delivered++;
		wrong += mpdu->head->ppdu != info->ppdu_id;
	}
	free(mpdu->head);
	return 0;
}
#define MON_DEST_RING_STUCK_MAX_CNT 16
"""
harness = r"""
static __typeof__(*((struct ath12k_base *)0)->hw_params) params = { 1 };
static struct ath12k_dp dp = { .rxdma_err_dst_ring = { { ring, 0 } } };
static struct ath12k_base ab = { .hw_params = &params, .dp = &dp };
static struct ath12k ar = { .ab = &ab };
static struct ieee80211_hw hw = { &ar };
static struct hal_srng *const s = &ab.hal.srng_list[0];

static void
start(void)
{
	s->tp = s->hp = 0;
	dp.mon_dest_ring_stuck_cnt = 0;
	memset(&ar.dp, 0, sizeof(ar.dp));
	returned = delivered = wrong = passes = 0;
	listening = true;
}
static void
hear(u32 ppdu, unsigned frames, unsigned buffers)
{
	while (frames--) {
		assert(s->hp - s->tp < RING - 1);	/* full: the radio's receive DMA would stand still */
		ring[s->hp % RING].ppdu = ppdu;
		ring[s->hp++ % RING].buffers = buffers;
	}
}
static void
status(u32 ppdu, u32 budget)
{
	ar.dp.mon_data.mon_ppdu_info.ppdu_id = ppdu;
	ath12k_wifi7_dp_rx_mon_dest_process(&ar, 1, budget, NULL);
}

int
main(void)
{
	ar.hw = &hw;
	/* a PPDU of 256 frames goes whole, with a budget spent on the status ring as with a full one */
	start(); hear(7, 256, 3); status(7, 0);
	assert(s->tp == s->hp && delivered == 256 && !wrong && returned == 768);
	start(); hear(7, 256, 3); status(7, 62);
	assert(s->tp == s->hp && delivered == 256);

	/* window after window of a download: 18 PPDUs of 128 each, the budget spent; nothing piles up */
	start();
	for (u32 window = 0, ppdu = 100; window < 40; window++, passes = 0) {
		listening = true;
		for (unsigned i = 0; i < 18; i++, ppdu++) { hear(ppdu, 128, 3); status(ppdu, 0); }
		hear(ppdu, 40, 3);			/* its status does not come: the window closes */
		listening = false;
		assert(lx_ath12k_awdl_drain(&hw) == 40 && s->tp == s->hp && lx_ath12k_awdl_drain(&hw) == 0);
	}
	assert(returned == 40 * (18 * 128 + 40) * 3 && delivered == 40 * 18 * 128 && !wrong);

	/* a frame ahead of its status waits for it while the window is open, and is told apart */
	start(); hear(10, 2, 1); hear(12, 3, 1); status(10, 64);
	assert(delivered == 2 && s->hp - s->tp == 3); status(11, 64); assert(delivered == 2); status(12, 64);
	assert(delivered == 5 && !wrong && s->tp == s->hp);
	/* ... and does not wait when it has closed, whatever PPDU it is of; nothing is delivered then */
	start(); hear(9000, 5, 2); hear(3, 5, 2); hear(9001, 5, 2); hear(4, 5, 2); listening = false;
	assert(lx_ath12k_awdl_drain(&hw) == 20 && s->tp == s->hp && returned == 40 && delivered == 0);

	/* descriptors that make no sense are passed over, also more of them than the ring may stand still for */
	start(); hear(5, 40, 0); hear(5, 1, 1); status(5, 64);
	assert(s->tp == s->hp && delivered == 1);

	/* a monitor interface owns the ring, or there is none: hands off */
	start(); hear(5, 4, 1); ar.monitor_started = true; assert(lx_ath12k_awdl_drain(&hw) == 0 && s->tp == 0);
	ar.monitor_started = false; dp.rxdma_err_dst_ring[0].vaddr = NULL; assert(lx_ath12k_awdl_drain(&hw) == 0 && s->tp == 0);
	puts("the monitor destination ring: ok");
	return 0;
}
"""

filters = r"""
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
typedef uint32_t u32;
#define CONSTANTS
struct htt_rx_ring_tlv_filter {
	u32 rx_filter, pkt_filter_flags0, pkt_filter_flags1, pkt_filter_flags2, pkt_filter_flags3, rx_drop_threshold, conf_len_mgmt,
	    conf_len_data, rx_tlv_offset, rx_packet_offset, rx_header_offset, rx_mpdu_start_offset, rx_msdu_end_offset;
	bool drop_threshold_valid, enable_log_mgmt_type, enable_log_data_type, enable_rx_tlv_offset, rxmon_disable, offset_valid;
};
struct hal_rx_desc_wcn7850 { int before, pkt_hdr_tlv; };
struct dp_srng { void *vaddr; u32 ring_id; };
struct dp_ring { struct dp_srng refill_buf_ring; };
struct ath12k_dp { struct dp_ring rx_refill_buf_ring, rx_mon_status_refill_ring[2]; struct dp_srng rx_mac_buf_ring[2]; };
struct ath12k_hw_mode_freq_range_arg { u32 low_2ghz_freq, high_2ghz_freq, low_5ghz_freq, high_5ghz_freq; };
enum { ATH12K_HW_MODE_SMM, ATH12K_HW_MODE_DBS, ATH12K_HW_MODE_MAX };
struct ath12k_base {
	struct { bool rx_mac_buf_ring, rxdma1_enable; int num_rxdma_per_pdev; } *hw_params;
	struct { u32 hal_desc_sz; } hal;
	struct { struct { struct ath12k_hw_mode_freq_range_arg freq_range_caps[ATH12K_HW_MODE_MAX][3]; } hw_mode_info; } wmi_ab;
	struct ath12k_dp *dp;
};
struct ath12k { struct ath12k_base *ab; bool monitor_started; };
struct ieee80211_hw { struct ath12k *ar; };
#define ath12k_ab_to_dp(base) ((base)->dp)
#define ath12k_hw_to_ah(handle) (handle)
#define ath12k_ah_to_ar(handle, index) ((handle)->ar)
static u32 ath12k_hal_rx_desc_get_mpdu_start_offset_wcn7850(void) { return 1; }
static u32 ath12k_hal_rx_desc_get_msdu_end_offset_wcn7850(void) { return 2; }
static char said[64];			/* the commands: s/b a status or buffer ring, the MAC, + monitored, - not */
static int
ath12k_dp_tx_htt_rx_filter_setup(struct ath12k_base *ab, u32 ring, int mac, int type, int size, struct htt_rx_ring_tlv_filter *f)
{
	bool status = type == HAL_RXDMA_MONITOR_STATUS;
	assert(ring == (status ? 20u : 10u) + mac);
	snprintf(said + strlen(said), sizeof(said) - strlen(said), "%c%d%c ", status ? 's' : 'b', mac, (status ? !f->rxmon_disable : f->enable_log_mgmt_type) ? '+' : '-');
	return 0;
}
"""
filter_harness = r"""
int
main(void)
{
	__typeof__(*((struct ath12k_base *)0)->hw_params) params = { true, false, 2 };
	struct ath12k_dp dp = { .rx_mac_buf_ring = { { &dp, 10 }, { &dp, 11 } },
	    .rx_mon_status_refill_ring = { { { &dp, 20 } }, { { &dp, 21 } } } };
	struct ath12k_base ab = { .hw_params = &params, .dp = &dp };
	struct ath12k ar = { .ab = &ab };
	struct ieee80211_hw hw = { &ar };
	/* the ranges in the phone's log: "DBS(1) mac 0 2 GHz [2401 - 2495] 5 GHz [0 - 0]", "mac 1 ... [4900 - 7125]" */
	struct ath12k_hw_mode_freq_range_arg *range = ab.wmi_ab.hw_mode_info.freq_range_caps[ATH12K_HW_MODE_DBS];
	range[0] = (struct ath12k_hw_mode_freq_range_arg){ 2401, 2495, 0, 0 };
	range[1] = (struct ath12k_hw_mode_freq_range_arg){ 0, 0, 4900, 7125 };
#define SAYS(call, what) (said[0] = 0, assert(!(call)), assert(!strcmp(said, what)))
	SAYS(ath12k_dp_rxdma_ring_sel_config_wcn7850(&ab), "b0- b1- ");
	SAYS(lx_ath12k_awdl_filter(&hw, 2437, true, true), "b0+ s0+ ");
	SAYS(lx_ath12k_awdl_filter(&hw, 2437, false, false), "s0- b0- ");
	SAYS(lx_ath12k_awdl_filter(&hw, 5745, true, true), "b1+ s1+ ");
	SAYS(lx_ath12k_awdl_filter(&hw, 5745, false, false), "s1- b1- ");
	/* a firmware that gives no ranges: both, as it was */
	memset(range, 0, 2 * sizeof(*range));
	SAYS(lx_ath12k_awdl_filter(&hw, 2437, true, true), "b0+ b1+ s0+ s1+ ");
	SAYS(lx_ath12k_awdl_filter(&hw, 2437, false, false), "s0- s1- b0- b1- ");
	puts("the filter of one MAC: ok");
	return 0;
}
"""


def run(work, name, code):
    (work / (name + ".c")).write_text(code)
    subprocess.run(["/usr/bin/cc", "-std=gnu11", "-Wall", "-Werror", "-Wno-unused-function", "-Wno-unused-variable",
                    "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-o", work / name, work / (name + ".c")],
                   check=True)
    subprocess.run([work / name], check=True)


with tempfile.TemporaryDirectory() as directory:
    work = Path(directory)
    (work / "wifi7").mkdir()
    for name, mark, patch in [("dp_mon", "lx_ath12k_awdl_drain", "0013-drain-monitor-destination"),
                              ("dp_rx", "wcn7850_channel_mac", "0014-monitor-one-mac")]:
        text = (driver / f"wifi7/{name}.c").read_text()
        (work / f"wifi7/{name}.c").write_text(text)
        if mark not in text:
            subprocess.run(["patch", "-s", "--fuzz=0", "-p1", "-d", work, "-i",
                            root / f"wifi/lx/ath12k/patches/{patch}.patch"], check=True)
    monitor = (work / "wifi7/dp_mon.c").read_text()
    run(work, "drain", drain + section(monitor, "static void\nath12k_wifi7_dp_rx_mon_dest_process(") +
        section(monitor, "int lx_ath12k_awdl_drain(") + harness)
    receive = section((work / "wifi7/dp_rx.c").read_text(), "static int wcn7850_rx_filter(",
                      "\nint ath12k_dp_rxdma_ring_sel_config_qcc2072(").rsplit("\nint ", 1)[0]
    names = sorted(set(re.findall(r"\b(?:HTT_|HAL_RXDMA_|DP_RXDMA_|RX_MON_)\w+", receive)) | {"HAL_RXDMA_MONITOR_STATUS"})
    constants = "enum { " + ", ".join(f"{name} = {i + 1}" for i, name in enumerate(names)) + " };"
    run(work, "filters", filters.replace("#define CONSTANTS", constants) + receive + filter_harness)
