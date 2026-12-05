#!/usr/bin/env python3
"""Host tests for the MPSS lifecycle: SMP2P SSR ack, err-fatal edge, handover and the crash handler (annibale_modem_ssr.inc),
and the read-only operating mode query of bb=1."""
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
ANNIBALE = ROOT / "xnu/files/bsd/dev/annibale"

modem_src = (ANNIBALE / "annibale_modem.c").read_text()
boot_inc = (ANNIBALE / "annibale_modem_boot.inc").read_text()
uim_inc = (ANNIBALE / "annibale_modem_uim.inc").read_text()
voice_inc = (ANNIBALE / "annibale_modem_voice.inc").read_text()
ssr_inc = (ANNIBALE / "annibale_modem_ssr.inc").read_text()
proxy_inc = (ANNIBALE / "annibale_modem_proxy.inc").read_text()


def between(text, start, end):
    return text[text.index(start):text.index(end)]


# Wiring in the production sources.
assert modem_src.count('#include "annibale_modem_ssr.inc"') == 1
assert modem_src.index('#include "annibale_modem_svc.inc"') < modem_src.index('#include "annibale_modem_ssr.inc"')
assert 'static bool mpss_dsm_assigned;' in modem_src
assert modem_src.index('#include "annibale_modem_proxy.inc"') < modem_src.index('#include "annibale_modem_boot.inc"')
loop = between(modem_src, "modem_worker_thread(__unused void *arg", "/* ---- /dev/annibale-modem character device")
assert loop.index("modem_worker_glink_tick(") < loop.index("modem_ssr_tick(&smp2p_last_val);")
worker_exit = loop[loop.rindex("\tmodem_wds_route_remove();"):]
bringup = between(boot_inc, "static void\nmodem_bringup_sequence(", "static void mpss_glink_poll_rx(void);")
assert "uint32_t proxies = mpss_take_proxy_votes();" in bringup
assert 'annibale_rpmh_arc_vote(' not in bringup and 'annibale_rpmh_bcm_vote(' not in bringup
assert bringup.index("if (!mpss_dsm_assigned) {") < bringup.index("annibale_tz_assign_mem(MPSS_DSM1_MEM_PHYS")
assert bringup.index("smp2p_mpss_read_slave(&smp2p_prev, NULL);") < bringup.index("modem_pas_auth(fw_pas")
assert "uint32_t rose = val & ~smp2p_prev;" in bringup and "(rose & SMP2P_MPSS_READY) != 0" in bringup
assert "mpss_crashed = true;" in bringup and "mpss_running = true;" in bringup

# bb=1: CommCenter owns the operating mode; the kernel's DMS client reads it and never sets it.
poll_inc = (ANNIBALE / "annibale_modem_poll.inc").read_text()
bb_branch = between(poll_inc, "if (modem_bb_arg != 0) {", "goto loc;")
assert "QMI_DMS_GET_OPERATING_MODE" in bb_branch and "SET_OPERATING_MODE" not in bb_branch
assert "if (want_online && modem_bb_arg == 0 && dms_retry_count < 4u) {" in modem_src

smp2p_types = between(boot_inc, "struct modem_smp2p_item {", "static void\nsmem_read_bytes(")
flags_decl = between(boot_inc, "static volatile bool mpss_pas_dtb_authed", "static uint32_t\nsmem_find_mpss_item(")
read_slave = between(boot_inc, "static bool\nsmp2p_mpss_read_slave(", "static void\nmodem_sanitize_crash_str(")
glink_tick = between(boot_inc, "static void\nmodem_worker_glink_tick(", "static bool\nmodem_pas_shutdown_active(")
pas_stop = between(boot_inc, "static bool\nmodem_pas_shutdown_active(", "#endif /* _ANNIBALE_MODEM_BOOT_INC_ */")
wds_refresh_decl = between(uim_inc, "enum modem_wds_refresh {", "enum modem_uim_rx_result {")
voice_call_decl = between(voice_inc, "static int modem_voice_call_id", "static void\nmodem_voice_handle_rx(")

ipa_src = (ANNIBALE / "annibale_ipa.c").read_text()
tz_smc = between(ipa_src, "static int64_t\nannibale_tz_smc(", "\nextern bool annibale_ufs_fat16_fw_read")
_gs = tz_smc.index('\t\tregister uint64_t rx0 __asm__("x0") = x0;')
_ge = tz_smc.index('"memory");') + len('"memory");')
tz_smc = (tz_smc[:_gs]
    + '\t\tuint64_t rx0 = x0, rx1 = x1, rx2 = x2, rx3 = x3, rx4 = x4, rx5 = x5, rx6 = x6, rx7 = 0;\n'
      '\t\thost_smc(&rx0, &rx1, &rx2, &rx3, &rx4, &rx5, &rx6, &rx7);'
    + tz_smc[_ge:])

tz_infra = r'''
/* ---- W1 host coverage: the real annibale_tz_smc driven by a scriptable SMC ---- */
#define SCM_64                  (1ULL << 30)
#define SCM_SIP                 (2ULL << 24)
#define SCM_CALL(svc, cmd)      ((uint64_t)(svc) << 8 | (cmd))
#define SCM_PAS_SHUTDOWN        SCM_CALL(2, 6)
#define NSEC_PER_MSEC           1000000ull
static unsigned tz_delays;
static void delay_for_interval(uint32_t interval, uint64_t scale) { (void)interval; (void)scale; tz_delays++; }
static struct { uint64_t rx0, rx1; } tz_script[64];
static unsigned tz_script_len, tz_script_idx, tz_raw_calls;
static void host_smc(uint64_t *x0, uint64_t *x1, uint64_t *x2, uint64_t *x3,
    uint64_t *x4, uint64_t *x5, uint64_t *x6, uint64_t *x7) {
    (void)x2; (void)x3; (void)x4; (void)x5; (void)x6; (void)x7;
    uint64_t r0 = 0, r1 = 0;
    if (tz_script_len != 0) {
        unsigned i = tz_script_idx < tz_script_len ? tz_script_idx : tz_script_len - 1;
        if (tz_script_idx < tz_script_len) tz_script_idx++;
        r0 = tz_script[i].rx0; r1 = tz_script[i].rx1;
    }
    *x0 = r0; *x1 = r1;
    tz_raw_calls++;
}
'''

tz_mock = r'''
static int64_t tz_call(const uint64_t *r0s, unsigned n, bool tracked, bool *term_out) {
    tz_script_len = n; tz_script_idx = 0; tz_raw_calls = 0; tz_delays = 0;
    for (unsigned i = 0; i < n; i++) { tz_script[i].rx0 = r0s[i]; tz_script[i].rx1 = 0; }
    bool term = false; uint64_t res1 = 0;
    int64_t rc = annibale_tz_smc(SCM_PAS_SHUTDOWN, 1u, MPSS_FW_PAS_ID, 0, 0, 0, &res1, tracked ? &term : NULL);
    if (term_out) *term_out = term;
    return rc;
}
static unsigned pas_fail_left;
static bool pas_pending, dtb_shutdown_failed;
/* W1: arm the real retry path. pas_waitq_replies WAITQ replies then a settled success;
 * pas_waitq_stuck keeps replying WAITQ so the bounded outer loop exhausts. */
static unsigned pas_waitq_replies;
static bool pas_waitq_stuck;
static void tz_arm_waitq(unsigned replies, bool stuck) {
    tz_script_len = 0; tz_script_idx = 0; tz_raw_calls = 0; tz_delays = 0;
    if (stuck) {
        tz_script[0].rx0 = (uint64_t)(int64_t)-3145800; tz_script[0].rx1 = 0; tz_script_len = 1;
    } else {
        for (unsigned i = 0; i < replies; i++) { tz_script[i].rx0 = (uint64_t)(int64_t)-3145800; tz_script[i].rx1 = 0; }
        tz_script[replies].rx0 = 0; tz_script[replies].rx1 = 0; tz_script_len = replies + 1;
    }
}
static int64_t annibale_tz_pas_shutdown(uint32_t pas, uint64_t *res1, bool *terminal) {
    ev("PAS_SHUTDOWN %u", pas);
    if (pas_waitq_replies != 0 || pas_waitq_stuck) {
        tz_arm_waitq(pas_waitq_replies, pas_waitq_stuck);
        pas_waitq_replies = 0; pas_waitq_stuck = false;
        return annibale_tz_smc(SCM_PAS_SHUTDOWN, 1u, pas, 0, 0, 0, res1, terminal);
    }
    *terminal = !pas_pending;
    if (pas_pending) { *res1 = 0; return 2; }
    if (pas == MPSS_FW_PAS_ID && pas_fail_left != 0) { pas_fail_left--; *res1 = 0; return -4; }
    *res1 = pas == MPSS_DTB_PAS_ID && dtb_shutdown_failed ? 1u : 0u;
    return 0;
}
'''

tz_tests = r'''
    /* 9. W1: a WAITQ reply (-3145800) is retried inside annibale_tz_smc until it settles, so the
     *    crash handler reaches release: AOSS load_state off, proxy votes dropped, SMEM lock freed. */
    running_state();
    mpss_restart_count = 0;
    mock_tcsr_lock = MPSS_SMEM_HWLOCK_OWNER;
    pas_pending = false; pas_fail_left = 0; dtb_shutdown_failed = false; bringup_starts = true;
    pas_waitq_replies = 3;
    mpss_crashed = true;
    modem_ssr_tick(&sv);
    assert(tz_raw_calls == 4);
    assert(find_ev("aoss off") >= 0 && find_ev("arc cx.lvl 0") >= 0 && find_ev("bcm MC0 0 0 keepalive") >= 0);
    assert(find_ev("lock<-0") >= 0 && mock_tcsr_lock == 0);
    assert(find_ev("bringup") >= 0 && mpss_restart_count == 1);
    assert(strstr(last_log, "PAS_SHUTDOWN modem=(0,0) tries=1") != NULL);
    assert(strstr(last_log, "load_state off=1, proxy votes dropped=1, SMEM lock owner=0x2") != NULL);

    /* 10. Negative control: firmware stuck in WAITQ exhausts the bounded retry; the call stays
     *     unsettled and every resource is retained (5c82a954). */
    running_state();
    mpss_restart_count = 0;
    mock_tcsr_lock = MPSS_SMEM_HWLOCK_OWNER;
    pas_pending = false; pas_fail_left = 0; dtb_shutdown_failed = false; bringup_starts = true;
    pas_waitq_stuck = true;
    mpss_crashed = true;
    modem_ssr_tick(&sv);
    assert(tz_raw_calls == 2000);
    assert(find_ev("aoss off") < 0 && mpss_proxy_held == ALL_PROXIES && mock_tcsr_lock == MPSS_SMEM_HWLOCK_OWNER);
    assert(find_ev("lock<-0") < 0 && find_ev("bringup") < 0 && mpss_offline);
    assert(mpss_pas_fw_authed && mpss_pas_dtb_authed && modem_pas_metadata == MODEM_PAS_HELD);
    assert(strstr(last_log, "left off: PAS transaction not settled") != NULL);

    /* 11. Direct annibale_tz_smc semantics: only the WAITQ code changed. */
    bool term = false;
    const uint64_t waitq_ok[] = { (uint64_t)(int64_t)-3145800, (uint64_t)(int64_t)-3145800, 0 };
    assert(tz_call(waitq_ok, 3, true, &term) == 0 && term && tz_raw_calls == 3);
    const uint64_t two[] = { 2 };
    assert(tz_call(two, 1, true, &term) == 2 && !term && tz_raw_calls == 1);
    const uint64_t unk[] = { (uint64_t)(int64_t)-100 };
    assert(tz_call(unk, 1, true, &term) == -100 && !term && tz_raw_calls == 1);
    const uint64_t restart[] = { 1, 0 };
    assert(tz_call(restart, 2, true, &term) == 0 && term && tz_raw_calls == 2);
    const uint64_t two_ok[] = { 2, 0 };
    assert(tz_call(two_ok, 2, false, &term) == 0 && tz_raw_calls == 2);
    const uint64_t busy[] = { (uint64_t)(int64_t)-12, 0 };
    assert(tz_call(busy, 2, true, &term) == 0 && term && tz_raw_calls == 2);
    const uint64_t ok[] = { 0 };
    assert(tz_call(ok, 1, true, &term) == 0 && term && tz_raw_calls == 1);
    for (int64_t e = -1; e >= -5; e--) {
        const uint64_t sc[] = { (uint64_t)e };
        assert(tz_call(sc, 1, true, &term) == e && term && tz_raw_calls == 1);
    }
'''

harness = rf'''
#include <assert.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include "annibale_bb_qmux.h"

#define os_atomic_load(p, order) __atomic_load_n(p, __ATOMIC_SEQ_CST)
#define os_atomic_store(p, value, order) __atomic_store_n(p, value, __ATOMIC_SEQ_CST)
#define os_atomic_xchg(p, value, order) __atomic_exchange_n(p, value, __ATOMIC_SEQ_CST)
#define os_atomic_cmpxchg(p, old, new, order) ({{ __typeof__(*(p)) expected = (old); \
    __atomic_compare_exchange_n(p, &expected, (new), false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST); }})

typedef uintptr_t vm_offset_t;
#define SMEM_HOST_MPSS                  1u
#define ITEM_SMP2P_MPSS_OURS            428u
#define ITEM_SMP2P_MPSS_THEIRS          435u
#define SMP2P_MAGIC                     0x504d5324u
#define SMP2P_VERSION                   1u
#define SMP2P_SSR_ACK                   (1u << 0)
#define SMP2P_MPSS_FATAL                (1u << 0)
#define SMP2P_MPSS_READY                (1u << 1)
#define SMP2P_MPSS_HANDOVER             (1u << 2)
#define IPCC_SIG_GLINK                  0u
#define IPCC_SIG_SMP2P                  2u
#define GLINK_CMD_VERSION               0u
#define QRTR_NODE_MPSS                  0u
#define MPSS_FW_PAS_ID                  4u
#define MPSS_DTB_PAS_ID                 38u
#define ANNIBALE_RPMPD_LEVEL_OFF        0u
#define MODEM_STATE_OFF                 0u
#define MODEM_STATE_REGISTERED          5u
#define SLOT_COUNT                      7u
#define RMTFS_MAX_CALLERS               16u

static char events[160][96];
static unsigned n_events;
static void ev(const char *fmt, ...) {{
    va_list ap;
    va_start(ap, fmt);
    assert(n_events < 160u);
    vsnprintf(events[n_events++], sizeof(events[0]), fmt, ap);
    va_end(ap);
}}
static int find_ev(const char *s) {{
    for (unsigned i = 0; i < n_events; i++) if (strcmp(events[i], s) == 0) return (int)i;
    return -1;
}}
static char last_log[512];
static int host_printf(const char *fmt, ...) {{
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(last_log, sizeof(last_log), fmt, ap);
    va_end(ap);
    fputs(last_log, stdout);
    return n;
}}
#define printf host_printf
static size_t host_strlcpy(char *d, const char *s, size_t n) {{
    size_t l = strlen(s);
    if (n != 0) {{ size_t c = l < n - 1 ? l : n - 1; memcpy(d, s, c); d[c] = 0; }}
    return l;
}}
#define strlcpy host_strlcpy

/* SMEM: our item and the remote's, and the TCSR mutex 3 register. */
static uint32_t mock_smem[0x800];
#define OURS_OFF   0x100u
#define THEIRS_OFF 0x400u
static bool theirs_present = true;
static unsigned ipcc_smp2p_rings, smp2p_reads;
static uint32_t smem_rd(uint32_t off) {{ return mock_smem[off / 4u]; }}
static void smem_wr(uint32_t off, uint32_t v) {{ mock_smem[off / 4u] = v; }}
static void smem_read_bytes(uint32_t off, void *dst, uint32_t len) {{ memcpy(dst, (uint8_t *)mock_smem + off, len); }}
static uint32_t smem_find_mpss_item(uint32_t item, uint32_t *size_out) {{
    if (item == ITEM_SMP2P_MPSS_THEIRS) smp2p_reads++;
    if (item == ITEM_SMP2P_MPSS_THEIRS && !theirs_present) return 0;
    *size_out = 0x200u;
    return item == ITEM_SMP2P_MPSS_OURS ? OURS_OFF : item == ITEM_SMP2P_MPSS_THEIRS ? THEIRS_OFF : 0;
}}
static void ipcc_ring_mpss(uint32_t sig) {{ if (sig == IPCC_SIG_SMP2P) ipcc_smp2p_rings++; }}
static uint32_t mock_tcsr_lock;
static vm_offset_t tcsr_lock_base = (vm_offset_t)&mock_tcsr_lock;
static void mmio_wr(vm_offset_t a, uint32_t v) {{ *(volatile uint32_t *)a = v; ev("lock<-%u", v); }}

/* Locks and the driver state the handler resets. */
static int modem_lock, mpss_glink_lock;
static void lck_mtx_lock(int *l) {{ assert(*l == 0); *l = 1; }}
static void lck_mtx_unlock(int *l) {{ assert(*l == 1); *l = 0; }}
static struct {{
    bool ready, ipcrtr_open, logged_stall, version_sent, qrtr_attached, qrtr_hello_pending;
    uint32_t our_features, their_cid, their_intent_count, rx_count, tx_count;
}} mpss_glink;
static volatile uint32_t *smem_base = mock_smem;
static bool mpss_glink_locate_queues(void) {{ return false; }}
static unsigned glink_rx_polls;
static void mpss_glink_poll_rx(void) {{ glink_rx_polls++; }}
static bool mpss_glink_write_raw(uint16_t c, uint16_t p1, uint32_t p2, const void *d, uint32_t l) {{
    (void)c; (void)p1; (void)p2; (void)d; (void)l; return true;
}}
static bool mpss_glink_has_free_intent(uint32_t s) {{ (void)s; return true; }}
static void mpss_glink_log_stall_diag(unsigned t) {{ (void)t; }}
static unsigned crash_reason_logs;
static void modem_log_crash_reason(void) {{ crash_reason_logs++; }}

static struct {{ bool queried; }} qmi_slots[SLOT_COUNT];
static bool loc_rev_done, loc_reg_sent, loc_reg_ok, loc_min_retried, loc_probe_started, loc_probe_stopped;
static uint16_t dms_pending_txn;
static bool uim_requeried_online;
static uint8_t dms_retry_count;
static uint32_t dms_retry_at_tick, wds_pkt_handle, modem_wds_manual_arg, modem_no_wds_arg, modem_bb_arg;
static bool wds_data_wanted;
static void modem_wds_diag_dms_mode(bool online) {{ assert(!online && modem_lock); }}
static void modem_wds_diag_cancel(const char *status) {{ (void)status; assert(modem_lock); }}
static bool modem_wds_route_clear(void) {{ assert(modem_lock); return false; }}
static void modem_wds_route_remove(void) {{ assert(!modem_lock); }}

static uint16_t modem_uim_status_txn, nas_serving_txn;
static void modem_wms_forget_endpoint(void) {{ assert(modem_lock == 1); }}
static void modem_uim_events_reset(void) {{ assert(modem_lock == 1); }}
static bool modem_nas_trace_enabled(void) {{ return false; }}
static void modem_nas_trace_ssr(void) {{ assert(0); }}
static uint16_t wds_pending_txn;
{wds_refresh_decl}
static struct {{
    uint32_t state, sim_state, reg_state, signal_bars, call_state;
    int32_t rsrp_dbm;
    uint16_t mcc, mnc;
    uint32_t ipv4_addr, ipv4_gw, ipv4_dns1, ipv4_dns2;
    char rat[16], operator_name[32];
}} modem_status;
static struct {{ uint8_t uim_card, uim_err; }} modem_loc_diag;
static unsigned sysctl_syncs;
static void modem_sync_sysctls(void) {{ assert(modem_lock == 1); sysctl_syncs++; }}
static struct {{ bool open; uint32_t part_idx, rd_ops, wr_ops; }} rmtfs_callers[RMTFS_MAX_CALLERS];
static void rmtfs_diag_reset(void) {{}}

#define ANNIBALE_RPMPD_LEVEL_NOM_L1     320u
#define ANNIBALE_RPMPD_LEVEL_TURBO      384u
#define ANNIBALE_RPMH_CLIENT_MODEM      1u
static bool annibale_rpmh_arc_request(uint32_t client, const char *n, uint32_t lv) {{
    assert(client == ANNIBALE_RPMH_CLIENT_MODEM); ev("arc %s %u", n, lv); return true;
}}
static bool annibale_rpmh_bcm_request(uint32_t client, const char *n, uint32_t x, uint32_t y, bool keep) {{
    assert(client == ANNIBALE_RPMH_CLIENT_MODEM); ev("bcm %s %u %u%s", n, x, y, keep ? " keepalive" : ""); return true;
}}
static uint32_t annibale_rpmh_bcm_kbps(const char *n, uint64_t kbps, uint32_t divisor) {{
    (void)n; assert(kbps == 1600000u && divisor == 0); return 42u;
}}
{proxy_inc}
#define ALL_PROXIES ((1u << MPSS_PROXY_VOTES) - 1u)
{flags_decl}
static void modem_sleep_ms(uint32_t ms) {{ ev("sleep %u", ms); }}

/* Platform calls, recorded in order. */
static struct bbq_bridge bridge;
static bool mpss_nas_advertised, mpss_transport_attached;

static int find_nas(void *context, uint32_t service, uint32_t *node, uint32_t *port) {{
    (void)context;
    if (service != 3u || !mpss_nas_advertised) return 0;
    *node = QRTR_NODE_MPSS;
    *port = 41u;
    return 1;
}}

static struct bbq_result get_nas_client(void) {{
    static const uint8_t request[] = {{
        BBQ_IF_TYPE, 15, 0, 0, 0, 0, BBQ_REQUEST, 1, BBQ_CTL_GET_CLIENT_ID, 0, 4, 0, 1, 1, 0, 3,
    }};
    uint8_t response[32];
    struct bbq_result r = bbq_host(&bridge, 0, request, sizeof(request), response, sizeof(response));
    assert(r.action == BBQ_REPLY && r.len >= 19u && response[6] == BBQ_CTL_RESPONSE);
    assert(bbq_rd16(response + 17) == (r.slot < 0 ? BBQ_ERR_INVALID_SERVICE_TYPE : 0));
    return r;
}}

static void annibale_bb_modem_reset(void) {{
    uint8_t sync[32];
    uint32_t size = bbq_restart(&bridge, sync, sizeof(sync));
    assert(size != 0 && sync[6] == BBQ_CTL_INDICATION && bbq_rd16(sync + 8) == BBQ_CTL_SYNC);
    struct bbq_result r = get_nas_client();
    assert(r.action == BBQ_REPLY && r.slot < 0 && "Sync must not expose the withdrawn MPSS endpoint");
    assert(!mpss_transport_attached && !mpss_glink.ready && !mpss_glink.ipcrtr_open);
    assert(mpss_glink_lock == 0 && modem_lock == 0);
    ev("bb reset");
}}
static uint32_t last_bye[13];
static void annibale_qrtr_input(const void *d, uint32_t len) {{
    assert(mpss_glink_lock == 0 && modem_lock == 0 && len == sizeof(last_bye));
    memcpy(last_bye, d, len);
    mpss_nas_advertised = false;
    ev("qrtr bye");
}}
static void annibale_qrtr_attach_node(uint32_t node, int (*send)(const void *, uint32_t)) {{
    assert(node == QRTR_NODE_MPSS && mpss_glink_lock == 0 && modem_lock == 0);
    mpss_transport_attached = send != NULL;
    ev("attach %u %s", node, send == NULL ? "none" : "send");
}}
{tz_infra}
{tz_smc}
{tz_mock}
static bool annibale_aoss_send_msg(const char *m) {{ ev("aoss %s", strstr(m, "val: off") ? "off" : "on"); return true; }}
static bool bringup_starts = true;
static void modem_bringup_sequence(void) {{
    ev("bringup");
    mpss_pas_fw_authed = mpss_pas_dtb_authed = bringup_starts;
    mpss_proxy_held = ALL_PROXIES;
    mpss_running = bringup_starts;
}}

{smp2p_types}
{read_slave}
{glink_tick}
static uint32_t modem_boot_arg = 3;
static void smp2p_mpss_set_stop(void) {{ ev("smp2p stop"); }}
{pas_stop}
static uint16_t modem_uim_config_txn;
static void modem_pin_invalidate(bool session) {{ assert(session); }}
{voice_call_decl}
{ssr_inc}

static void worker_exit_path(void) {{
{worker_exit}

static void set_theirs(uint32_t features, uint32_t flags, uint32_t val) {{
    struct modem_smp2p_item it;
    memset(&it, 0, sizeof(it));
    it.magic = SMP2P_MAGIC;
    it.version = SMP2P_VERSION | (features << 8);
    it.valid = 1;
    it.flags = flags;
    strcpy(it.entry[0].name, "slave-kernel");
    it.entry[0].value = val;
    memcpy((uint8_t *)mock_smem + THEIRS_OFF, &it, sizeof(it));
}}

static void running_state(void) {{
    modem_pas_metadata = MODEM_PAS_IDLE;
    mpss_pas_fw_authed = mpss_pas_dtb_authed = true;
    mpss_running = true;
    mpss_crashed = mpss_offline = mpss_stopping = false;
    mpss_proxy_held = ALL_PROXIES;
    mpss_glink.ready = mpss_glink.ipcrtr_open = true;
    bbq_init(&bridge, find_nas, NULL);
    mpss_nas_advertised = mpss_transport_attached = true;
    mpss_glink.rx_count = 41u;
    mpss_glink.tx_count = 17u;
    set_theirs(SMP2P_SSR_ACK, 0u, 0x107u);
    n_events = 0;
}}

int main(void) {{
    /* 1. SSR ack: RESTART_ACK of our item follows the remote's RESTART_DONE when both carry SSR_ACK. */
    uint32_t v = 0, f = 0;
    smem_wr(OURS_OFF + 16u, 0u);
    set_theirs(SMP2P_SSR_ACK, 0u, 0x6u);
    assert(smp2p_mpss_read_slave(&v, &f) && v == 0x6u && f == 0u && smem_rd(OURS_OFF + 16u) == 0u && ipcc_smp2p_rings == 0);
    set_theirs(SMP2P_SSR_ACK, SMP2P_FLAG_RESTART_DONE, 0u);
    assert(smp2p_mpss_read_slave(&v, NULL) && smem_rd(OURS_OFF + 16u) == SMP2P_FLAG_RESTART_ACK && ipcc_smp2p_rings == 1);
    assert(smp2p_mpss_read_slave(&v, NULL) && ipcc_smp2p_rings == 1);
    set_theirs(SMP2P_SSR_ACK, 0u, 0u);
    assert(smp2p_mpss_read_slave(&v, NULL) && smem_rd(OURS_OFF + 16u) == 0u && ipcc_smp2p_rings == 2);
    set_theirs(0u, SMP2P_FLAG_RESTART_DONE, 0u);
    assert(smp2p_mpss_read_slave(&v, NULL) && smem_rd(OURS_OFF + 16u) == 0u && ipcc_smp2p_rings == 2);

    /* 2. Worker tick: READY marks it running, err-fatal counts once when it rises. */
    bool seen = false, n_open, r_hello, is_open;
    uint32_t sv = 0, sf = 0, rcid, intents;
    mpss_running = mpss_crashed = false;
    set_theirs(SMP2P_SSR_ACK, 0u, 0x6u);
    modem_worker_glink_tick(0u, &seen, &sv, &sf, &n_open, &r_hello, &is_open, &rcid, &intents);
    assert(seen && sv == 0x6u && mpss_running && !mpss_crashed && crash_reason_logs == 0);
    set_theirs(SMP2P_SSR_ACK, 0u, 0x106u);
    modem_worker_glink_tick(4u, &seen, &sv, &sf, &n_open, &r_hello, &is_open, &rcid, &intents);
    assert(!mpss_crashed);
    mpss_glink.ready = mpss_glink.ipcrtr_open = true;
    unsigned rx_polls = glink_rx_polls;
    set_theirs(SMP2P_SSR_ACK, 0u, 0x107u);
    modem_worker_glink_tick(8u, &seen, &sv, &sf, &n_open, &r_hello, &is_open, &rcid, &intents);
    assert(mpss_crashed && crash_reason_logs == 1);
    assert(!n_open && !r_hello && !is_open && !mpss_glink.qrtr_attached && glink_rx_polls == rx_polls);
    mpss_glink.ready = mpss_glink.ipcrtr_open = false;
    mpss_crashed = false;
    set_theirs(SMP2P_SSR_ACK, SMP2P_FLAG_RESTART_DONE, 0x107u);
    modem_worker_glink_tick(12u, &seen, &sv, &sf, &n_open, &r_hello, &is_open, &rcid, &intents);
    assert(!mpss_crashed && crash_reason_logs == 1);
    set_theirs(SMP2P_SSR_ACK, 0u, 0x6u);
    mpss_offline = true;
    unsigned reads = smp2p_reads;
    modem_worker_glink_tick(16u, &seen, &sv, &sf, &n_open, &r_hello, &is_open, &rcid, &intents);
    assert(smp2p_reads == reads && sv == 0x107u);
    mpss_offline = false;

    /* 3. Proxy votes in, as qcom_q6v5_prepare()/adsp_start(); out at handover once MPSS is up, not before. */
    n_events = 0;
    mpss_proxy_held = 0;
    assert(mpss_take_proxy_votes() == ALL_PROXIES && n_events == 5);
    const char *taken[] = {{ "arc cx.lvl 384", "arc mss.lvl 320", "bcm CE0 42 42", "bcm SH0 42 42 keepalive", "bcm MC0 42 42 keepalive" }};
    for (unsigned i = 0; i < 5; i++) assert(strcmp(events[i], taken[i]) == 0);
    running_state();
    set_theirs(SMP2P_SSR_ACK, 0u, 0x2u);
    modem_ssr_tick(&sv);
    assert(n_events == 0 && mpss_proxy_held == ALL_PROXIES);
    mpss_running = false;
    set_theirs(SMP2P_SSR_ACK, 0u, 0x6u);
    modem_ssr_tick(&sv);
    assert(n_events == 0);
    mpss_running = true;
    modem_ssr_tick(&sv);
    const char *dropped[] = {{ "arc cx.lvl 0", "arc mss.lvl 0", "bcm CE0 0 0", "bcm SH0 0 0 keepalive", "bcm MC0 0 0 keepalive" }};
    assert(n_events == 5);
    for (unsigned i = 0; i < 5; i++) assert(strcmp(events[i], dropped[i]) == 0);
    assert(mpss_proxy_held == 0 && strstr(last_log, "handover, proxy votes dropped: cx.lvl=1 mss.lvl=1 CE0=1 SH0=1 MC0=1"));
    modem_ssr_tick(&sv);
    assert(n_events == 5);

    /* 4. Withdraw MPSS before the bridge sends Sync, then restart. */
    running_state();
    struct bbq_result previous_nas = get_nas_client();
    assert(previous_nas.slot >= 0);
    for (unsigned i = 0; i < SLOT_COUNT; i++) qmi_slots[i].queried = true;
    loc_rev_done = loc_reg_sent = loc_reg_ok = loc_probe_started = loc_probe_stopped = true;
    dms_retry_count = 3; wds_pkt_handle = 9; wds_pending_txn = 13; nas_serving_txn = 14;
    wds_refresh = WDS_REFRESH_NAS;
    modem_status.state = MODEM_STATE_REGISTERED; modem_status.reg_state = 1;
    modem_status.signal_bars = 3; modem_status.rsrp_dbm = -90;
    modem_status.mcc = 1; modem_status.mnc = 2;
    strcpy(modem_status.rat, "LTE"); strcpy(modem_status.operator_name, "x");
    rmtfs_callers[1].open = rmtfs_callers[2].open = true;
    mock_tcsr_lock = MPSS_SMEM_HWLOCK_OWNER;
    pas_fail_left = 2;
    mpss_crashed = true;
    modem_ssr_tick(&sv);
    const char *order[] = {{
        "qrtr bye", "attach 0 none", "bb reset", "PAS_SHUTDOWN 4", "sleep 100", "PAS_SHUTDOWN 4", "sleep 100",
        "PAS_SHUTDOWN 4", "PAS_SHUTDOWN 38", "aoss off", "arc cx.lvl 0", "arc mss.lvl 0", "bcm CE0 0 0",
        "bcm SH0 0 0 keepalive", "bcm MC0 0 0 keepalive", "lock<-0", "bringup",
    }};
    assert(n_events == sizeof(order) / sizeof(order[0]));
    for (unsigned i = 0; i < n_events; i++) assert(strcmp(events[i], order[i]) == 0);
    const uint32_t bye[13] = {{ 1u, 3u, 0u, 0xfffffffeu, 0u, 20u, 1u, 0xfffffffeu, 3u, 0u, 0u, 0u, 0u }};
    assert(memcmp(last_bye, bye, sizeof(bye)) == 0);
    assert(bridge.client[previous_nas.slot].state == BBQ_CLOSING);
    assert(get_nas_client().slot < 0);
    mpss_nas_advertised = true;
    struct bbq_result current_nas = get_nas_client();
    assert(current_nas.slot >= 0 && current_nas.cid != previous_nas.cid);
    assert(bridge.client[current_nas.slot].node == QRTR_NODE_MPSS && bridge.client[current_nas.slot].port == 41u);
    assert(!mpss_glink.ready && !mpss_glink.ipcrtr_open && !mpss_crashed && !mpss_offline && mpss_running);
    for (unsigned i = 0; i < SLOT_COUNT; i++) assert(!qmi_slots[i].queried);
    assert(!loc_rev_done && !loc_reg_sent && !loc_reg_ok && !loc_probe_started && !loc_probe_stopped);
    assert(nas_serving_txn == 0 && modem_status.reg_state == 0 && !modem_status.mcc && !modem_status.mnc);
    assert(dms_retry_count == 0 && wds_pkt_handle == 0 && wds_pending_txn == 0 && !rmtfs_callers[1].open && !rmtfs_callers[2].open);
    assert(wds_refresh == WDS_REFRESH_NONE);
    assert(modem_status.state == MODEM_STATE_OFF && modem_status.signal_bars == 0 && modem_status.rsrp_dbm == -140);
    assert(strcmp(modem_status.rat, "None") == 0 && modem_status.operator_name[0] == 0 && sysctl_syncs > 0);
    assert(mock_tcsr_lock == 0 && mpss_crash_count == 1 && mpss_restart_count == 1);
    assert(strstr(last_log, "MPSS crash #1 handled: GLINK rx=41 tx=17, PAS_SHUTDOWN modem=(0,0) tries=3 dtb=(0,0)") != NULL);
    assert(strstr(last_log, "load_state off=1, proxy votes dropped=1, SMEM lock owner=0x2; restarting (restart 1 of 3)") != NULL);

    /* Bringup consumed READY before the worker could poll, then another FATAL arrived. */
    assert(seen && sv == 0x106u && mpss_running);
    set_theirs(SMP2P_SSR_ACK, sf, 0x107u);
    modem_worker_glink_tick(20u, &seen, &sv, &sf, &n_open, &r_hello, &is_open, &rcid, &intents);
    assert(mpss_crashed && crash_reason_logs == 2);

    /* 5. After handover the crash drops nothing more; an SMEM lock held by another host stays. */
    running_state();
    mpss_proxy_held = 0;
    mock_tcsr_lock = 1u;
    mpss_crashed = true;
    modem_ssr_tick(&sv);
    assert(find_ev("arc cx.lvl 0") < 0 && find_ev("bcm MC0 0 0 keepalive") < 0 && find_ev("lock<-0") < 0 && mock_tcsr_lock == 1u);
    assert(find_ev("aoss off") >= 0 && find_ev("bringup") >= 0 && mpss_restart_count == 2);

    /* 6. The restarts per boot are bounded; past them MPSS is left off and the worker stops polling it. */
    running_state();
    mpss_crashed = true;
    modem_ssr_tick(&sv);
    assert(mpss_restart_count == 3 && find_ev("bringup") >= 0);
    running_state();
    mpss_crashed = true;
    modem_ssr_tick(&sv);
    assert(find_ev("bringup") < 0 && mpss_offline && find_ev("PAS_SHUTDOWN 4") >= 0 && find_ev("aoss off") >= 0);
    assert(strstr(last_log, "MPSS crash #4 handled") != NULL && strstr(last_log, "left off: restart limit reached (restart 3 of 3)") != NULL);
    mpss_restart_count = 0;

    /* 7. A crash before READY, a failed shutdown and a stop request leave MPSS off. */
    running_state();
    mpss_running = false;
    mpss_crashed = true;
    modem_ssr_tick(&sv);
    assert(find_ev("bringup") < 0 && mpss_offline && strstr(last_log, "left off: it had not reached READY"));
    running_state();
    pas_fail_left = 1000;
    mock_tcsr_lock = MPSS_SMEM_HWLOCK_OWNER;
    mpss_crashed = true;
    modem_ssr_tick(&sv);
    assert(find_ev("PAS_SHUTDOWN 38") < 0 && "PAS 38 stays owned until PAS 4 has stopped");
    assert(find_ev("bringup") < 0 && mpss_offline && mpss_pas_fw_authed && mpss_pas_dtb_authed);
    assert(find_ev("aoss off") < 0 && mpss_proxy_held == ALL_PROXIES &&
        find_ev("lock<-0") < 0 && mock_tcsr_lock == MPSS_SMEM_HWLOCK_OWNER);
    assert(modem_pas_metadata == MODEM_PAS_IDLE);
    assert(strstr(last_log, "tries=50") && strstr(last_log, "left off: PAS_SHUTDOWN failed"));
    unsigned sleeps = 0;
    for (unsigned i = 0; i < n_events; i++) sleeps += strcmp(events[i], "sleep 100") == 0;
    assert(sleeps == 49);
    pas_fail_left = 0;

    running_state();
    dtb_shutdown_failed = true;
    mpss_crashed = true;
    modem_ssr_tick(&sv);
    assert(find_ev("PAS_SHUTDOWN 38") > find_ev("PAS_SHUTDOWN 4") && find_ev("PAS_SHUTDOWN 4") >= 0);
    assert(find_ev("bringup") < 0 && mpss_offline && !mpss_pas_fw_authed && mpss_pas_dtb_authed);
    assert(find_ev("aoss off") < 0 && mpss_proxy_held == ALL_PROXIES &&
        find_ev("lock<-0") < 0 && mock_tcsr_lock == MPSS_SMEM_HWLOCK_OWNER);
    assert(modem_pas_metadata == MODEM_PAS_IDLE && strstr(last_log, "left off: PAS_SHUTDOWN failed"));
    dtb_shutdown_failed = false;

    running_state();
    pas_pending = true;
    mpss_crashed = true;
    modem_ssr_tick(&sv);
    unsigned shutdown_calls = 0;
    for (unsigned i = 0; i < n_events; i++) shutdown_calls += strcmp(events[i], "PAS_SHUTDOWN 4") == 0;
    assert(shutdown_calls == 1 && find_ev("PAS_SHUTDOWN 38") < 0 && find_ev("bringup") < 0);
    assert(find_ev("aoss off") < 0 && mpss_pas_fw_authed && mpss_pas_dtb_authed);
    assert(mpss_offline && modem_pas_metadata == MODEM_PAS_HELD);
    assert(mpss_proxy_held == ALL_PROXIES && mock_tcsr_lock == MPSS_SMEM_HWLOCK_OWNER);
    assert(strstr(last_log, "left off: PAS transaction not settled"));
    pas_pending = false;

    running_state();
    mpss_stopping = true;
    mpss_crashed = true;
    modem_ssr_tick(&sv);
    assert(find_ev("bringup") < 0 && mpss_offline && strstr(last_log, "left off: stop requested"));

    /* 8. A restart whose image does not start gives the start's votes back and stays off. */
    running_state();
    bringup_starts = false;
    sv = 0x107u;
    mpss_crashed = true;
    modem_ssr_tick(&sv);
    assert(sv == 0x107u);
    int b = find_ev("bringup");
    assert(b >= 0 && (unsigned)b + 7u == n_events && strcmp(events[b + 1], "aoss off") == 0);
    assert(strcmp(events[b + 2], "arc cx.lvl 0") == 0 && strcmp(events[b + 6], "bcm MC0 0 0 keepalive") == 0);
    assert(mpss_offline && mpss_proxy_held == 0 && strstr(last_log, "did not start the image; left off"));

    modem_wds_manual_arg = 1;
    wds_data_wanted = true;
    wds_pkt_handle = 42;
    wds_refresh = WDS_REFRESH_NONE;
    modem_ssr_forget_clients();
    assert(!wds_data_wanted && !wds_pkt_handle && wds_refresh == WDS_REFRESH_UIM);

    running_state();
    assert(get_nas_client().slot >= 0);
    mpss_stopping = true;
    worker_exit_path();
    assert(n_events == 3 && strcmp(events[0], "qrtr bye") == 0 &&
        strcmp(events[1], "attach 0 none") == 0 && strcmp(events[2], "bb reset") == 0);
    assert(get_nas_client().slot < 0);

    running_state();
    pas_fail_left = 1;
    annibale_modem_stop();
    assert(find_ev("PAS_SHUTDOWN 38") < 0 && "normal stop released DTB while PAS 4 remained owned");
    assert(find_ev("aoss off") < 0 && mpss_pas_fw_authed && mpss_pas_dtb_authed);
    assert(modem_pas_metadata == MODEM_PAS_IDLE);
    n_events = 0;
    assert(annibale_modem_return_quiesce());
    assert(find_ev("PAS_SHUTDOWN 4") >= 0 && find_ev("PAS_SHUTDOWN 38") > find_ev("PAS_SHUTDOWN 4"));
    assert(!mpss_pas_fw_authed && !mpss_pas_dtb_authed);

    running_state();
    dtb_shutdown_failed = true;
    annibale_modem_stop();
    assert(find_ev("PAS_SHUTDOWN 38") > find_ev("PAS_SHUTDOWN 4"));
    assert(find_ev("aoss off") < 0 && !mpss_pas_fw_authed && mpss_pas_dtb_authed);
    assert(modem_pas_metadata == MODEM_PAS_IDLE);
    dtb_shutdown_failed = false;
    n_events = 0;
    assert(annibale_modem_return_quiesce());
    assert(find_ev("PAS_SHUTDOWN 4") < 0 && find_ev("PAS_SHUTDOWN 38") >= 0);
    assert(!mpss_pas_fw_authed && !mpss_pas_dtb_authed);

    running_state();
    pas_pending = true;
    annibale_modem_stop();
    assert(find_ev("PAS_SHUTDOWN 4") >= 0 && find_ev("PAS_SHUTDOWN 38") < 0 && find_ev("aoss off") < 0);
    assert(modem_pas_metadata == MODEM_PAS_HELD && mpss_pas_fw_authed && mpss_pas_dtb_authed);
    n_events = 0;
    assert(!annibale_modem_return_quiesce() && n_events == 0);

{tz_tests}
    printf("ok  test-annibale-modem-ssr (MPSS withdrawal, PAS ownership, bounded restart and normal stop)\n");
    return 0;
}}
'''

with tempfile.TemporaryDirectory() as tmp:
    src = Path(tmp) / "test.c"
    exe = Path(tmp) / "test"
    src.write_text(harness)
    subprocess.run([
        "cc", "-std=gnu11", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
        "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-I", str(ANNIBALE), str(src), "-o", str(exe),
    ], check=True)
    subprocess.run([str(exe)], check=True)
