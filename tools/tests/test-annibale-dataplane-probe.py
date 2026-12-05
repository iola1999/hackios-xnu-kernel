#!/usr/bin/env python3
"""Exercise the read-only IPA/GSI/apps-SMMU dataplane observation probe against simulated register files.

Covers offset computation, chstate/EE/SMR bit parsing, the 0xffffffff stop rule, read-only (no
register write), the dpa_probe=1 diagnostic gate (default off) and SID 0x4a0 match/no-match, with
negative controls. The probe source is compiled verbatim with ml_io_map/dpa_rd32/PE_parse_boot_argn
mocked; the mock read path logs every (window, offset) so the stop rule and gate are observable.
"""
from pathlib import Path
import re
import subprocess
import tempfile

source_dir = Path(__file__).resolve().parents[2] / "xnu/files/bsd/dev/annibale"
probe_src = source_dir / "annibale_dataplane_probe.c"

HARNESS = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#define DPA_PROBE_HOST_TEST 1

#define GSI_BASE  0x10000000ULL
#define SMMU_BASE 0x20000000ULL
#define IPA_BASE  0x30000000ULL
static uint32_t gsi_regs[0x000fc000 / 4];
static uint32_t smmu_regs[0x00100000 / 4];
static uint32_t ipa_regs[0x00004000 / 4];

/* read log: every (base, offset) the probe touches, to observe the stop rule and the gate. */
static uint64_t log_base[4096]; static uint32_t log_off[4096]; static unsigned log_n;
static bool boot_present; static uint32_t boot_val;

uint64_t ml_io_map(uint64_t phys, uint64_t size)
{
    (void)size;
    if (phys == 0x03e04000ULL) return GSI_BASE;
    if (phys == 0x15000000ULL) return SMMU_BASE;
    if (phys == 0x03e00000ULL) return IPA_BASE;
    return 0;
}
uint32_t dpa_rd32(uint64_t base, uint32_t off)
{
    assert(off % 4 == 0);
    assert(log_n < 4096);
    log_base[log_n] = base; log_off[log_n] = off; log_n++;
    if (base == GSI_BASE)  { assert(off < sizeof(gsi_regs));  return gsi_regs[off / 4]; }
    if (base == SMMU_BASE) { assert(off < sizeof(smmu_regs)); return smmu_regs[off / 4]; }
    if (base == IPA_BASE)  { assert(off < sizeof(ipa_regs));  return ipa_regs[off / 4]; }
    assert(0 && "unknown window"); return 0;
}
int PE_parse_boot_argn(const char *name, void *value, int max_len)
{
    (void)max_len;
    assert(strcmp(name, "dpa_probe") == 0);
    if (!boot_present) return 0;
    *(uint32_t *)value = boot_val;
    return 1;
}
#include "annibale_dataplane_probe.c"

static bool read_seen(uint64_t base, uint32_t off)
{
    for (unsigned i = 0; i < log_n; i++) if (log_base[i] == base && log_off[i] == off) return true;
    return false;
}
static void reset(void)
{
    memset(gsi_regs, 0, sizeof(gsi_regs));
    memset(smmu_regs, 0, sizeof(smmu_regs));
    memset(ipa_regs, 0, sizeof(ipa_regs));
    log_n = 0; boot_present = false; boot_val = 0;
}

static void test_offsets(void)
{
    assert(DPA_GSI_CH_CNTXT_0(0) == 0x14000 && DPA_GSI_CH_CNTXT_0(11) == 0x14580);
    assert(DPA_GSI_CH_CNTXT_0(1) == 0x14080 && DPA_GSI_CH_CNTXT_0(35) == 0x15180);
    assert(DPA_GSI_EV_CNTXT_0(0) == 0x1c000 && DPA_GSI_EV_CNTXT_0(9) == 0x1c480);
    assert(DPA_GSI_EV_CNTXT_0(0xb) == 0x1c580 && DPA_GSI_EV_CNTXT_0(30) == 0x1cf00);
    assert(DPA_GSI_EV_CNTXT_1(9) == 0x1c484 && DPA_GSI_EV_CNTXT_3(9) == 0x1c48c);
    assert(DPA_SMMU_SMR(0) == 0x800 && DPA_SMMU_SMR(5) == 0x814);
    assert(DPA_SMMU_S2CR(5) == 0xc14 && DPA_SMMU_CBAR(3) == 0x100c && DPA_SMMU_CBA2R(3) == 0x180c);
    assert(DPA_GSI_TYPE_IRQ == 0x25080 && DPA_GSI_INTSET == 0x25220);
    assert(DPA_GSI_IEOB_IRQ == 0x120b0 && DPA_GSI_IEOB_MSK == 0x120b8 && DPA_GSI_IEOB_IRQ_k == 0x250a8);
}
static void test_bit_parse(void)
{
    /* chstate bits23:20, EE bits11:8. state=2 (STARTED), ee=0 -> 0x00200000. */
    assert(dpa_chstate(0x00200000) == 2 && dpa_ch_ee(0x00200000) == 0);
    assert(dpa_chstate(0x00100300) == 1 && dpa_ch_ee(0x00100300) == 3);
    assert(dpa_chstate(0x00000000) == 0);
    /* negative control: a wrong shift (e.g. 16) would misread these. */
    assert(dpa_chstate(0x00f00000) == 0xf && dpa_ch_ee(0x00000f00) == 0xf);
    /* SMR match: VALID|SID exact; mask match; invalid never matches. */
    assert(dpa_smr_match(0x80000000u | 0x4a0, 0x4a0));            /* exact */
    assert(dpa_smr_match(0x80000000u | (0x7fffu << 16) | 0x4a0, 0x4a0)); /* full mask */
    assert(!dpa_smr_match(0x80000000u | 0x4a1, 0x4a0));           /* different SID, no mask */
    assert(!dpa_smr_match(0x000004a0, 0x4a0));                    /* VALID clear */
    assert(dpa_smr_match(0x80000000u | (0x1u << 16) | 0x4a0, 0x4a1)); /* mask bit0 covers 0x4a0/0x4a1 */
}
static void test_gate_default_off(void)
{
    reset();
    boot_present = false;
    assert(!dpa_probe_enabled());
    if (dpa_probe_enabled()) dpa_probe_collect();   /* handler logic: disabled -> no collection */
    assert(log_n == 0);                              /* no hardware touched */
    boot_present = true; boot_val = 0;
    assert(!dpa_probe_enabled());                    /* present but !=1 stays off */
    boot_present = true; boot_val = 1;
    assert(dpa_probe_enabled());
}
static void test_collect_readonly(void)
{
    reset();
    boot_present = true; boot_val = 1;
    gsi_regs[DPA_GSI_CFG / 4] = 0x1;                 /* powered, enable */
    smmu_regs[DPA_SMMU_IDR0 / 4] = 8;                /* 8 SMRs */
    smmu_regs[DPA_SMMU_IDR1 / 4] = 6;                /* 6 banks */
    ipa_regs[0] = 0x12345678;
    uint32_t g[0x000fc000 / 4], s[0x00100000 / 4], p[0x00004000 / 4];
    memcpy(g, gsi_regs, sizeof(g)); memcpy(s, smmu_regs, sizeof(s)); memcpy(p, ipa_regs, sizeof(p));
    assert(dpa_probe_collect() == 0);
    /* read-only: every register file byte-identical after collection. */
    assert(memcmp(g, gsi_regs, sizeof(g)) == 0);
    assert(memcmp(s, smmu_regs, sizeof(s)) == 0);
    assert(memcmp(p, ipa_regs, sizeof(p)) == 0);
    assert(read_seen(GSI_BASE, DPA_GSI_CFG) && read_seen(GSI_BASE, DPA_GSI_CH_CNTXT_0(11)));
    assert(read_seen(GSI_BASE, DPA_GSI_EV_CNTXT_0(9)) && read_seen(GSI_BASE, DPA_GSI_EV_CNTXT_3(9)));
    assert(read_seen(SMMU_BASE, DPA_SMMU_IDR0) && read_seen(SMMU_BASE, DPA_SMMU_SMR(7)));
    assert(read_seen(IPA_BASE, 0));
}
static void test_sid_match(void)
{
    reset(); boot_present = true; boot_val = 1;
    smmu_regs[DPA_SMMU_IDR0 / 4] = 8; smmu_regs[DPA_SMMU_IDR1 / 4] = 6;
    smmu_regs[DPA_SMMU_SMR(3) / 4] = 0x80000000u | 0x4a0;   /* AP SID at slot 3 */
    smmu_regs[DPA_SMMU_S2CR(3) / 4] = 4;                    /* bank 4 */
    smmu_regs[DPA_SMMU_CBAR(4) / 4] = DPA_SMMU_CBAR_S1_BYPASS;
    assert(dpa_probe_collect() == 0);
    assert(read_seen(SMMU_BASE, DPA_SMMU_S2CR(3)) && read_seen(SMMU_BASE, DPA_SMMU_CBAR(4)));
    assert(read_seen(SMMU_BASE, DPA_SMMU_CBA2R(4)));
    /* negative control: no matching SMR -> S2CR/CBAR of a non-match slot are not read for SID. */
    reset(); boot_present = true; boot_val = 1;
    smmu_regs[DPA_SMMU_IDR0 / 4] = 8; smmu_regs[DPA_SMMU_IDR1 / 4] = 6;
    smmu_regs[DPA_SMMU_SMR(3) / 4] = 0x80000000u | 0x1401;  /* PCIe SID, not 0x4a0 */
    assert(dpa_probe_collect() == 0);
    assert(!read_seen(SMMU_BASE, DPA_SMMU_CBAR(4)));        /* no SID match -> no bank read */
}
static void test_stop_gsi_unpowered(void)
{
    reset(); boot_present = true; boot_val = 1;
    memset(gsi_regs, 0xff, sizeof(gsi_regs));        /* GSI window unpowered: all 0xffffffff */
    smmu_regs[DPA_SMMU_IDR0 / 4] = 8; smmu_regs[DPA_SMMU_IDR1 / 4] = 6;
    assert(dpa_probe_collect() == 0);
    assert(read_seen(GSI_BASE, DPA_GSI_CFG));         /* first read happens */
    assert(!read_seen(GSI_BASE, DPA_GSI_SW_VERSION)); /* stop: no further GSI reads */
    assert(!read_seen(GSI_BASE, DPA_GSI_CH_CNTXT_0(0)));
    assert(read_seen(SMMU_BASE, DPA_SMMU_IDR0));      /* other windows still collected */
}
static void test_stop_mid_loop(void)
{
    reset(); boot_present = true; boot_val = 1;
    gsi_regs[DPA_GSI_CFG / 4] = 0x1;
    gsi_regs[DPA_GSI_CH_CNTXT_0(5) / 4] = 0xffffffff; /* fault appears at channel 5 */
    assert(dpa_probe_collect() == 0);
    assert(read_seen(GSI_BASE, DPA_GSI_CH_CNTXT_0(5)));
    assert(!read_seen(GSI_BASE, DPA_GSI_CH_CNTXT_0(6)));  /* stops at the faulting channel */
    assert(!read_seen(GSI_BASE, DPA_GSI_EV_CNTXT_0(0)));
}
static void test_stop_smmu_unpowered(void)
{
    reset(); boot_present = true; boot_val = 1;
    memset(smmu_regs, 0xff, sizeof(smmu_regs));
    gsi_regs[DPA_GSI_CFG / 4] = 0x1;
    assert(dpa_probe_collect() == 0);
    assert(read_seen(SMMU_BASE, DPA_SMMU_IDR0));
    assert(!read_seen(SMMU_BASE, DPA_SMMU_SMR(0)));   /* stop before SMR scan */
}
int main(void)
{
    test_offsets();
    test_bit_parse();
    test_gate_default_off();
    test_collect_readonly();
    test_sid_match();
    test_stop_gsi_unpowered();
    test_stop_mid_loop();
    test_stop_smmu_unpowered();
    printf("PASS: dataplane probe offsets, bit parse, read-only, gate default-off, SID match and 0xffffffff stop\n");
    return 0;
}
'''

# Static read-only negative control: the probe must contain no register store and no write helper.
text = probe_src.read_text()
assert not re.search(r"\*\s*\(\s*volatile[^)]*\)\s*=", text), "probe contains a volatile register store"
assert "dpa_wr" not in text and "->wr" not in text, "probe references a write helper"
assert text.count("ml_io_map(") >= 3, "probe maps the three windows"

with tempfile.TemporaryDirectory() as tmp:
    source = Path(tmp) / "test.c"
    exe = source.with_suffix("")
    source.write_text(HARNESS)
    subprocess.run(["clang", "-std=c17", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                    "-I", str(source_dir), str(source), "-o", str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
