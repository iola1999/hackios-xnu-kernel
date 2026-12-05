#!/usr/bin/env python3
"""Exercise the GSI WAN transmit transport: frame copy, TRE submit, completion recycle, stop drain."""
from pathlib import Path
import subprocess
import tempfile

source_dir = Path(__file__).resolve().parents[2] / "xnu/files/bsd/dev/annibale"
HARNESS = r'''
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#define IPA_GSI_HOST_TEST 1
typedef uintptr_t vm_offset_t;
#include "annibale_ipa_gsi.inc"
#include "annibale_ipa_tx.inc"
#include "annibale_ipa_rx_poll.inc"

static uint32_t regs[0x30000 / 4];
static uint32_t wr_off[256]; static uint32_t wr_val[256]; static unsigned wr_n;
uint32_t ipa_gsi_host_rd(uint32_t off) { assert(off % 4 == 0 && off < sizeof(regs)); return regs[off / 4]; }
void ipa_gsi_host_wr(uint32_t off, uint32_t v)
{
    assert(off % 4 == 0 && off < sizeof(regs));
    assert(wr_n < 256); wr_off[wr_n] = off; wr_val[wr_n] = v; wr_n++;
    regs[off / 4] = v;
    if (off == GSI_REG_CH_CMD && (v >> 24) == GSI_CMD_ALLOCATE)
        regs[GSI_REG_CH_CNTXT_0(v & 0xff) / 4] |= GSI_STATE_ALLOCATED << GSI_CHSTATE_SHIFT;
    if (off == GSI_REG_EV_CH_CMD && (v >> 24) == GSI_CMD_ALLOCATE)
        regs[GSI_REG_EV_CNTXT_0(v & 0xff) / 4] |= GSI_STATE_ALLOCATED << GSI_CHSTATE_SHIFT;
    if (off == GSI_REG_CH_CMD && (v >> 24) == GSI_CMD_START) {
        uint32_t *r = &regs[GSI_REG_CH_CNTXT_0(v & 0xff) / 4];
        *r = (*r & ~(GSI_CHSTATE_MASK << GSI_CHSTATE_SHIFT)) |
            (GSI_STATE_STARTED << GSI_CHSTATE_SHIFT);
    }
}
static int find_wr(uint32_t off)
{ for (unsigned i = 0; i < wr_n; i++) if (wr_off[i] == off) return (int)i; return -1; }

#define EVT_PA 0x10000000ULL
#define RX_PA  0x20000000ULL
#define TX_PA  0x30000000ULL
#define RXPOOL_PA 0x40000000ULL
#define TXPOOL_PA 0x50000000ULL
#define EVT_LEN 0x1000u
#define XFER_LEN 0x4000u
#define TX_CAP 2056u
#define TX_STRIDE 0x840u
#define TX_COUNT 16u
#define RX_CAP 2080u
#define RX_STRIDE 0x840u
#define RX_COUNT 8u
static uint8_t evt_mem[EVT_LEN];
static uint8_t rx_xfer[XFER_LEN], tx_xfer[XFER_LEN];
static uint8_t rx_pool[RX_COUNT * RX_STRIDE], tx_pool[TX_COUNT * TX_STRIDE];
static uint16_t rx_slot[XFER_LEN / 16], tx_slot[XFER_LEN / 16];
static bool rx_busy[RX_COUNT], tx_busy[TX_COUNT];
static struct ipa_rx_ring rx;
static struct ipa_tx_ring tx;

static unsigned fed; static size_t fed_len;
static int feed(const uint8_t *d, size_t n) { (void)d; fed++; fed_len = n; return 0; }
static void tx_complete_cb(void *ctx, uint64_t ptr) { (void)ctx; ipa_tx_complete(&tx, ptr); }
static const struct ipa_evt_dispatch disp = { IPA_GSI_WAN_TX_CH, tx_complete_cb, NULL };

static void reset_rings(void)
{
    memset(evt_mem, 0, sizeof(evt_mem));
    memset(rx_xfer, 0, sizeof(rx_xfer)); memset(tx_xfer, 0, sizeof(tx_xfer));
    memset(rx_pool, 0, sizeof(rx_pool)); memset(tx_pool, 0, sizeof(tx_pool));
    rx = (struct ipa_rx_ring){
        .evt_va = evt_mem, .evt_pa = EVT_PA, .evt_len = EVT_LEN, .evt_id = 0,
        .xfer_va = rx_xfer, .xfer_pa = RX_PA, .xfer_len = XFER_LEN, .ch_id = IPA_GSI_WAN_RX_CH,
        .pool_va = rx_pool, .pool_pa = RXPOOL_PA, .buf_stride = RX_STRIDE, .buf_cap = RX_CAP,
        .buf_count = RX_COUNT, .slot_buf = rx_slot, .buf_busy = rx_busy,
    };
    tx = (struct ipa_tx_ring){
        .xfer_va = tx_xfer, .xfer_pa = TX_PA, .xfer_len = XFER_LEN, .ch_id = IPA_GSI_WAN_TX_CH,
        .pool_va = tx_pool, .pool_pa = TXPOOL_PA, .buf_stride = TX_STRIDE, .buf_cap = TX_CAP,
        .buf_count = TX_COUNT, .slot_buf = tx_slot, .buf_busy = tx_busy,
    };
    assert(ipa_rx_ring_reset(&rx) == 0);
    assert(ipa_tx_ring_reset(&tx) == 0);
    fed = 0; fed_len = 0; wr_n = 0;
}
static void put_evt(uint32_t off, uint64_t ptr, uint16_t len, uint8_t code, uint8_t type, uint8_t chid)
{
    uint8_t *e = evt_mem + off;
    memcpy(e + 0, &ptr, 8); memcpy(e + 8, &len, 2);
    e[11] = code; e[14] = type; e[15] = chid;
}
static void set_boundary(uint64_t rp)
{
    regs[GSI_REG_EV_CNTXT_4(0) / 4] = (uint32_t)rp;
    regs[GSI_REG_EV_CNTXT_5(0) / 4] = (uint32_t)(rp >> 32);
}

static void test_gsi_setup(void)
{
    memset(regs, 0, sizeof(regs));
    annibale_gsi_enable();
    assert(annibale_gsi_evt_ring_alloc(0, EVT_PA, EVT_LEN) == 0);
    assert(annibale_gsi_channel_alloc(IPA_GSI_WAN_TX_CH, true, 0, TX_PA, XFER_LEN) == 0);
    assert(annibale_gsi_channel_alloc(IPA_GSI_WAN_RX_CH, false, 0, RX_PA, XFER_LEN) == 0);
    assert(annibale_gsi_channel_start(IPA_GSI_WAN_TX_CH, TX_PA) == 0);
    assert(annibale_gsi_channel_start(IPA_GSI_WAN_RX_CH, RX_PA) == 0);
}
static void test_tx_reset_invalid(void)
{
    struct ipa_tx_ring bad = tx; bad.xfer_va = NULL;
    assert(ipa_tx_ring_reset(&bad) == EINVAL);
    bad = tx; bad.buf_stride = TX_CAP - 1;
    assert(ipa_tx_ring_reset(&bad) == EINVAL);
}
static void test_tx_submit(void)
{
    reset_rings();
    uint8_t frame[64]; for (unsigned i = 0; i < 64; i++) frame[i] = (uint8_t)(0x30 + i);
    assert(ipa_tx_submit(&tx, frame, 64) == 0);
    assert(tx.inflight == 1 && tx.buf_busy[0] && tx.slot_buf[0] == 0);
    assert(tx.xfer_wp == TX_PA + 16);
    assert(!memcmp(tx_pool, frame, 64));            /* frame copied into transport storage */
    uint8_t *tre = tx_xfer; uint64_t ptr; uint16_t len, flags;
    memcpy(&ptr, tre + 0, 8); memcpy(&len, tre + 8, 2); memcpy(&flags, tre + 12, 2);
    assert(ptr == TXPOOL_PA && len == 64 && flags == IPA_TX_TRE_FLAGS && tre[14] == IPA_TX_RE_XFER);
    int msb = find_wr(GSI_REG_CH_DOORBELL_1(IPA_GSI_WAN_TX_CH));
    int lsb = find_wr(GSI_REG_CH_DOORBELL_0(IPA_GSI_WAN_TX_CH));
    assert(msb >= 0 && lsb >= 0 && msb < lsb && wr_val[lsb] == (uint32_t)tx.xfer_wp);
}
static void test_tx_submit_limits(void)
{
    reset_rings();
    uint8_t frame[8] = {0};
    assert(ipa_tx_submit(&tx, NULL, 8) == EMSGSIZE);
    assert(ipa_tx_submit(&tx, frame, 0) == EMSGSIZE);
    assert(ipa_tx_submit(&tx, frame, TX_CAP + 1) == EMSGSIZE);
    for (unsigned i = 0; i < TX_COUNT; i++) assert(ipa_tx_submit(&tx, frame, 8) == 0);
    assert(tx.inflight == TX_COUNT);
    assert(ipa_tx_submit(&tx, frame, 8) == EBUSY);   /* pool exhausted */
    assert(ipa_tx_stop(&tx) == TX_COUNT);
    assert(ipa_tx_submit(&tx, frame, 8) == EPIPE);   /* stopped refuses new submit */
}
static void test_tx_complete(void)
{
    reset_rings();
    uint8_t frame[8] = {0};
    assert(ipa_tx_submit(&tx, frame, 8) == 0);
    assert(ipa_tx_submit(&tx, frame, 8) == 0);
    assert(tx.inflight == 2);
    assert(ipa_tx_complete(&tx, TX_PA) == 1);        /* slot 0 -> buffer 0 */
    assert(tx.inflight == 1 && !tx.buf_busy[0]);
    assert(ipa_tx_complete(&tx, TX_PA) == 0);        /* already recycled */
    assert(ipa_tx_complete(&tx, TX_PA + XFER_LEN) == 0);  /* out of range */
    assert(ipa_tx_complete(&tx, TX_PA + 3) == 0);    /* misaligned */
    assert(ipa_tx_complete(&tx, TX_PA + 16) == 1);   /* slot 1 -> buffer 1 */
    assert(tx.inflight == 0);
}
static void test_shared_poll(void)
{
    reset_rings();
    ipa_rx_post_initial(&rx);                        /* supply RX pipe */
    uint8_t frame[48]; memset(frame, 0x5a, 48);
    assert(ipa_tx_submit(&tx, frame, 48) == 0);      /* TX slot 0 */
    /* Hardware completes the TX buffer (ch 11) and delivers an RX frame (ch 1) on the shared ring. */
    memset(rx_pool, 0x77, 48);
    put_evt(0, TX_PA, 48, IPA_GSI_EVT_EOB, 0x2, IPA_GSI_WAN_TX_CH);
    put_evt(16, RX_PA, 48, IPA_GSI_EVT_EOT, 0x2, IPA_GSI_WAN_RX_CH);
    set_boundary(EVT_PA + 32);
    wr_n = 0;
    assert(ipa_gsi_evt_poll(&rx, feed, &disp) == 1); /* one RX delivery */
    assert(fed == 1 && fed_len == 48);
    assert(tx.inflight == 0 && !tx.buf_busy[0]);     /* TX buffer recycled by dispatch */
    assert(rx.posted == RX_COUNT);                   /* RX buffer re-posted */
    assert(find_wr(GSI_REG_EV_DOORBELL_0(0)) >= 0);
    assert(find_wr(GSI_REG_CH_DOORBELL_0(IPA_GSI_WAN_RX_CH)) >= 0);
}
static void test_stop_drain(void)
{
    reset_rings();
    uint8_t frame[8] = {0};
    assert(ipa_tx_submit(&tx, frame, 8) == 0);
    assert(ipa_tx_submit(&tx, frame, 8) == 0);
    unsigned left = ipa_tx_stop(&tx);
    assert(left == 2);
    /* Drain: completions arrive while stopped; poll recycles them until none remain. */
    put_evt(0, TX_PA, 8, IPA_GSI_EVT_EOB, 0x2, IPA_GSI_WAN_TX_CH);
    put_evt(16, TX_PA + 16, 8, IPA_GSI_EVT_EOB, 0x2, IPA_GSI_WAN_TX_CH);
    set_boundary(EVT_PA + 32);
    ipa_gsi_evt_poll(&rx, feed, &disp);
    assert(tx.inflight == 0);
    assert(ipa_tx_submit(&tx, frame, 8) == EPIPE);
}
int main(void)
{
    test_gsi_setup();
    reset_rings();
    test_tx_reset_invalid();
    test_tx_submit();
    test_tx_submit_limits();
    test_tx_complete();
    test_shared_poll();
    test_stop_drain();
    printf("PASS: GSI WAN transmit copy/submit, completion recycle, shared-ring dispatch and stop drain\n");
    return 0;
}
'''
with tempfile.TemporaryDirectory() as tmp:
    source = Path(tmp) / "test.c"
    exe = source.with_suffix("")
    source.write_text(HARNESS)
    subprocess.run(["clang", "-std=c17", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                    "-I", str(source_dir), str(source), "-o", str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
