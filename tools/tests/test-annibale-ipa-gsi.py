#!/usr/bin/env python3
"""Exercise the GSI 5.5 AP-EE register transport against a simulated register file."""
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

static uint32_t regs[0x30000 / 4];
static bool alloc_complete = true;
static uint32_t wr_off[64]; static uint32_t wr_val[64]; static unsigned wr_n;
uint32_t ipa_gsi_host_rd(uint32_t off) { assert(off % 4 == 0 && off < sizeof(regs)); return regs[off / 4]; }
void ipa_gsi_host_wr(uint32_t off, uint32_t v)
{
    assert(off % 4 == 0 && off < sizeof(regs));
    assert(wr_n < 64); wr_off[wr_n] = off; wr_val[wr_n] = v; wr_n++;
    /* chstate is a read-only hardware status field: context writes do not clear it. */
    if (off >= 0x14000 && off < 0x14000 + 0x80 * 36 && (off - 0x14000) % 0x80 == 0)
        v = (v & ~(GSI_CHSTATE_MASK << GSI_CHSTATE_SHIFT)) |
            (regs[off / 4] & (GSI_CHSTATE_MASK << GSI_CHSTATE_SHIFT));
    if (off >= 0x1c000 && off < 0x1c000 + 0x80 * 31 && (off - 0x1c000) % 0x80 == 0)
        v = (v & ~(GSI_CHSTATE_MASK << GSI_CHSTATE_SHIFT)) |
            (regs[off / 4] & (GSI_CHSTATE_MASK << GSI_CHSTATE_SHIFT));
    regs[off / 4] = v;
    if (off == GSI_REG_CH_CMD && (v >> 24) == GSI_CMD_ALLOCATE && alloc_complete)
        regs[GSI_REG_CH_CNTXT_0(v & 0xff) / 4] |= GSI_STATE_ALLOCATED << GSI_CHSTATE_SHIFT;
    if (off == GSI_REG_EV_CH_CMD && (v >> 24) == GSI_CMD_ALLOCATE && alloc_complete)
        regs[GSI_REG_EV_CNTXT_0(v & 0xff) / 4] |= GSI_STATE_ALLOCATED << GSI_CHSTATE_SHIFT;
    if (off == GSI_REG_CH_CMD && (v >> 24) == GSI_CMD_START && alloc_complete) {
        uint32_t *r = &regs[GSI_REG_CH_CNTXT_0(v & 0xff) / 4];
        *r = (*r & ~(GSI_CHSTATE_MASK << GSI_CHSTATE_SHIFT)) |
            (GSI_STATE_STARTED << GSI_CHSTATE_SHIFT);
    }
}
static int find_wr(uint32_t off)
{ for (unsigned i = 0; i < wr_n; i++) if (wr_off[i] == off) return (int)i; return -1; }

static void test_enable(void)
{
    wr_n = 0;
    annibale_gsi_enable();
    assert(regs[GSI_REG_MCS_CFG / 4] == 1);
    assert(regs[GSI_REG_CFG / 4] == (GSI_CFG_GSI_ENABLE | GSI_CFG_DOUBLE_MCS_CLK_FREQ));
}

static void test_evt_ring(void)
{
    uint64_t base = 0x12345000ULL;
    wr_n = 0;
    assert(annibale_gsi_evt_ring_alloc(31, base, 256) == EINVAL);
    assert(annibale_gsi_evt_ring_alloc(3, base, 250) == EINVAL);
    assert(annibale_gsi_evt_ring_alloc(3, base, 256) == 0);
    assert(regs[GSI_REG_EV_CH_CMD / 4] == GSI_CMD(GSI_CMD_ALLOCATE, 3));
    uint32_t c0 = regs[GSI_REG_EV_CNTXT_0(3) / 4];
    assert((c0 & 0x7f) == GSI_EV0_CHTYPE_GPI_EV && (c0 & GSI_EV0_INTYPE_IRQ));
    assert((c0 >> 24) == 16);
    assert(regs[GSI_REG_EV_CNTXT_1(3) / 4] == 256);
    assert(regs[GSI_REG_EV_CNTXT_2(3) / 4] == (uint32_t)base);
    assert(regs[GSI_REG_EV_CNTXT_3(3) / 4] == 0);
    /* Prime doorbell: MSB written before LSB, pointer at the last element. */
    int msb = find_wr(GSI_REG_EV_DOORBELL_1(3)), lsb = find_wr(GSI_REG_EV_DOORBELL_0(3));
    assert(msb >= 0 && lsb >= 0 && msb < lsb);
    assert(wr_val[lsb] == (uint32_t)(base + 256 - 16));
}

static void test_channel(void)
{
    uint64_t base = 0x20000000ULL;
    wr_n = 0;
    assert(annibale_gsi_channel_alloc(36, true, 3, base, 256) == EINVAL);
    assert(annibale_gsi_channel_alloc(11, true, 31, base, 256) == EINVAL);
    assert(annibale_gsi_channel_alloc(IPA_GSI_WAN_TX_CH, true, 3, base, 512) == 0);
    uint32_t c0 = regs[GSI_REG_CH_CNTXT_0(11) / 4];
    assert((c0 & 0x7f) == GSI_CH0_PROT_GPI && (c0 & GSI_CH0_DIR_TO_GSI));
    assert(((c0 >> 8) & 0xf) == IPA_GSI_AP_EE && ((c0 >> 12) & 0xff) == 11);
    assert((c0 >> 24) == 16);
    uint32_t c1 = regs[GSI_REG_CH_CNTXT_1(11) / 4];
    assert((c1 & 0xffffff) == 512 && (c1 >> GSI_CH1_ERINDEX_SHIFT) == 3);
    assert(regs[GSI_REG_CH_QOS(11) / 4] == GSI_QOS_DB_IN_BYTES);
    /* AP receive channel: FROM_GSI direction, bound to the same event ring. */
    assert(annibale_gsi_channel_alloc(IPA_GSI_WAN_RX_CH, false, 3, base + 0x1000, 512) == 0);
    assert(!(regs[GSI_REG_CH_CNTXT_0(1) / 4] & GSI_CH0_DIR_TO_GSI));
}

static void test_doorbell_and_timeout(void)
{
    wr_n = 0;
    annibale_gsi_ch_doorbell(11, 0x100000020ULL);
    assert(wr_n == 2 && wr_off[0] == GSI_REG_CH_DOORBELL_1(11) && wr_val[0] == 1);
    assert(wr_off[1] == GSI_REG_CH_DOORBELL_0(11) && wr_val[1] == 0x20);
    wr_n = 0;
    annibale_gsi_ev_doorbell(3, 0x300000040ULL);
    assert(wr_n == 2 && wr_off[0] == GSI_REG_EV_DOORBELL_1(3) && wr_val[0] == 3);
    assert(wr_off[1] == GSI_REG_EV_DOORBELL_0(3) && wr_val[1] == 0x40);
    /* Without a hardware completion the allocation times out, leaving no context programmed. */
    alloc_complete = false;
    memset(regs, 0, sizeof(regs));
    assert(annibale_gsi_evt_ring_alloc(5, 0x40000000ULL, 256) == EBUSY);
    assert(annibale_gsi_channel_alloc(12, true, 5, 0x40000000ULL, 256) == EBUSY);
    alloc_complete = true;
}

static void test_channel_start(void)
{
    uint64_t base = 0x20000000ULL;
    assert(annibale_gsi_channel_start(36, base) == EINVAL);
    assert(annibale_gsi_channel_alloc(IPA_GSI_WAN_TX_CH, true, 0, base, 512) == 0);
    wr_n = 0;
    assert(annibale_gsi_channel_start(IPA_GSI_WAN_TX_CH, base) == 0);
    assert(regs[GSI_REG_CH_CMD / 4] == GSI_CMD(GSI_CMD_START, IPA_GSI_WAN_TX_CH));
    assert(((regs[GSI_REG_CH_CNTXT_0(IPA_GSI_WAN_TX_CH) / 4] >> GSI_CHSTATE_SHIFT)
        & GSI_CHSTATE_MASK) == GSI_STATE_STARTED);
    /* Start primes the doorbell write pointer to the ring base, MSB before LSB. */
    int msb = find_wr(GSI_REG_CH_DOORBELL_1(IPA_GSI_WAN_TX_CH));
    int lsb = find_wr(GSI_REG_CH_DOORBELL_0(IPA_GSI_WAN_TX_CH));
    assert(msb >= 0 && lsb >= 0 && msb < lsb);
    assert(wr_val[msb] == 0 && wr_val[lsb] == (uint32_t)base);
    /* Without a hardware state change the start times out. */
    alloc_complete = false;
    memset(regs, 0, sizeof(regs));
    assert(annibale_gsi_channel_start(IPA_GSI_WAN_RX_CH, base) == EBUSY);
    alloc_complete = true;
}

int main(void)
{
    test_enable();
    test_evt_ring();
    test_channel();
    test_doorbell_and_timeout();
    test_channel_start();
    printf("PASS: GSI 5.5 AP-EE enable, ring/channel allocation/start, context and doorbell ordering\n");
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
