#!/usr/bin/env python3
"""Exercise the IPA AP SID 0x4a0 apps SMMU stage-1 bypass mapping against a simulated register file."""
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
#include "annibale_ipa_smmu.inc"

static uint32_t regs[IPA_SMMU_SIZE / 4];
static bool owns_lock; static unsigned lock_depth, max_depth;
static uint64_t retained_mask;

static bool concurrent_route;
static void op_lock(void)
{
    assert(!owns_lock);
    if (concurrent_route) {
        /* A different owner has just released the mutex after installing this route. */
        regs[IPA_SMMU_S2CR(0) / 4] = 5;
        regs[IPA_SMMU_SMR(0) / 4] = IPA_SMMU_SMR_VALID | 0x111;
        regs[IPA_SMMU_CBAR(0x1000, 5) / 4] = IPA_SMMU_CBAR_S1_BYPASS;
    }
    owns_lock = true;
    lock_depth++;
    if (lock_depth > max_depth) max_depth = lock_depth;
}
static void op_unlock(void) { assert(owns_lock); owns_lock = false; lock_depth--; }
static bool op_retained(uint32_t b) { return (retained_mask & (1ULL << b)) != 0; }
static uint32_t op_rd(uint32_t off) { assert(owns_lock && off % 4 == 0 && off < sizeof(regs)); return regs[off / 4]; }
static void op_wr(uint32_t off, uint32_t v)
{
    assert(owns_lock && off % 4 == 0 && off < sizeof(regs));   /* route writes only under the mutex */
    regs[off / 4] = v;
}
static const struct ipa_smmu_ops ops = { op_lock, op_unlock, op_retained, op_rd, op_wr };

static void setup(uint32_t count, uint32_t banks)
{
    memset(regs, 0, sizeof(regs));
    retained_mask = 0; lock_depth = 0; max_depth = 0; owns_lock = false;
    concurrent_route = false;
    regs[IPA_SMMU_IDR0 / 4] = count;
    /* pages = 1 << (((idr1>>28)&7)+1); use exponent 0 -> pages 2, 4KiB pages (bit31 clear). */
    regs[IPA_SMMU_IDR1 / 4] = banks;
}

static void test_bad_ops(void)
{
    struct ipa_smmu_map m;
    assert(ipa_smmu_map_sid(NULL, IPA_SMMU_AP_SID, &m) == EINVAL);
    struct ipa_smmu_ops bad = ops; bad.wr = NULL;
    assert(ipa_smmu_map_sid(&bad, IPA_SMMU_AP_SID, &m) == EINVAL);
    assert(ipa_smmu_map_sid(&ops, IPA_SMMU_AP_SID, NULL) == EINVAL);
}
static void test_map_fresh(void)
{
    setup(8, 6);
    struct ipa_smmu_map m;
    assert(ipa_smmu_map_sid(&ops, IPA_SMMU_AP_SID, &m) == 0);
    assert(!owns_lock && max_depth == 1);              /* one critical section, released */
    assert(m.bank == 5 && m.slot == 0 && !m.already_matched);  /* highest free bank, first free slot */
    assert(regs[IPA_SMMU_SMR(m.slot) / 4] == (IPA_SMMU_SMR_VALID | IPA_SMMU_AP_SID));
    assert(regs[IPA_SMMU_S2CR(m.slot) / 4] == m.bank);
    assert(regs[IPA_SMMU_CBAR(0x1000, m.bank) / 4] == IPA_SMMU_CBAR_S1_BYPASS);
    assert(regs[IPA_SMMU_CBA2R(0x1000, m.bank) / 4] == 1);
    uint32_t cb = (2 + m.bank) * 0x1000;
    assert(regs[cb / 4] == 0);                          /* SCTLR = 0 */
}
static void test_bank_retained(void)
{
    setup(8, 6);
    retained_mask = (1ULL << 5) | (1ULL << 4);          /* camera retains banks 5 and 4 */
    struct ipa_smmu_map m;
    assert(ipa_smmu_map_sid(&ops, IPA_SMMU_AP_SID, &m) == 0);
    assert(m.bank == 3);                                /* skips retained, picks 3 */
}
static void test_new_owner_keeps_route(void)
{
    setup(8, 6);
    concurrent_route = true;
    struct ipa_smmu_map m;
    assert(ipa_smmu_map_sid(&ops, IPA_SMMU_AP_SID, &m) == 0);
    assert(m.slot == 1 && m.bank == 4);
    assert(regs[IPA_SMMU_SMR(0) / 4] == (IPA_SMMU_SMR_VALID | 0x111));
    assert(regs[IPA_SMMU_S2CR(0) / 4] == 5);
}
static void test_no_free_bank(void)
{
    setup(8, 4);
    retained_mask = (1ULL << 3) | (1ULL << 2);          /* banks 3,2 retained; loop stops at 2 */
    struct ipa_smmu_map m;
    assert(ipa_smmu_map_sid(&ops, IPA_SMMU_AP_SID, &m) == EBUSY);
    assert(!owns_lock);
}
static void test_no_free_slot(void)
{
    setup(2, 6);
    regs[IPA_SMMU_SMR(0) / 4] = IPA_SMMU_SMR_VALID | 0x111;
    regs[IPA_SMMU_SMR(1) / 4] = IPA_SMMU_SMR_VALID | 0x222;
    struct ipa_smmu_map m;
    assert(ipa_smmu_map_sid(&ops, IPA_SMMU_AP_SID, &m) == EBUSY);
}
static void test_gr1_and_unreferenced_banks(void)
{
    setup(8, 6);
    regs[IPA_SMMU_IDR1 / 4] |= 1u << 31;              /* GR1 starts at 64 KiB */
    regs[0x10014 / 4] = 0x10000u;                    /* bank 5 has a CBAR without an SMR */
    regs[0x10810 / 4] = 1;                           /* bank 4 has only a CBA2R */
    struct ipa_smmu_map m;
    assert(ipa_smmu_map_sid(&ops, IPA_SMMU_AP_SID, &m) == 0);
    assert(m.bank == 3);
    assert(regs[0x1000c / 4] == 0x10000u && regs[0x1080c / 4] == 1);
    assert(regs[0x100c / 4] == 0 && regs[0x180c / 4] == 0);
    assert(regs[0x10014 / 4] == 0x10000u && regs[0x10810 / 4] == 1);
}
static void test_already_matched(void)
{
    setup(8, 6);
    regs[IPA_SMMU_SMR(2) / 4] = IPA_SMMU_SMR_VALID | IPA_SMMU_AP_SID;
    regs[IPA_SMMU_S2CR(2) / 4] = 3;
    regs[IPA_SMMU_CBAR(0x1000, 3) / 4] = IPA_SMMU_CBAR_S1_BYPASS | 9;  /* Assigned VMID */
    regs[IPA_SMMU_CBA2R(0x1000, 3) / 4] = 1;
    struct ipa_smmu_map m;
    assert(ipa_smmu_map_sid(&ops, IPA_SMMU_AP_SID, &m) == 0);
    assert(m.already_matched && m.slot == 2);
    /* No rewrite of an existing match: SMR/S2CR unchanged, no SCTLR/CBA2R programming. */
    assert(regs[IPA_SMMU_SMR(2) / 4] == (IPA_SMMU_SMR_VALID | IPA_SMMU_AP_SID));
    assert(regs[IPA_SMMU_S2CR(2) / 4] == 3);
}
static void test_conflicting_route(void)
{
    setup(8, 6);
    regs[IPA_SMMU_SMR(2) / 4] = IPA_SMMU_SMR_VALID | IPA_SMMU_AP_SID;
    regs[IPA_SMMU_S2CR(2) / 4] = (2u << 16) | 3;     /* S2CR faults instead of translating */
    regs[IPA_SMMU_CBAR(0x1000, 3) / 4] = IPA_SMMU_CBAR_S1_BYPASS;
    regs[IPA_SMMU_CBA2R(0x1000, 3) / 4] = 1;
    struct ipa_smmu_map m;
    assert(ipa_smmu_map_sid(&ops, IPA_SMMU_AP_SID, &m) == EBUSY);
    assert(!owns_lock && regs[IPA_SMMU_SMR(0) / 4] == 0);
    assert(regs[IPA_SMMU_SMR(2) / 4] == (IPA_SMMU_SMR_VALID | IPA_SMMU_AP_SID));
    assert(regs[IPA_SMMU_S2CR(2) / 4] == ((2u << 16) | 3));
}
static void fault_wr(uint32_t off, uint32_t val)
{
    op_wr(off, off == 0x1014u ? 0 : val);              /* CBAR write does not latch */
}
static void test_cbar_readback_fault(void)
{
    setup(8, 6);
    struct ipa_smmu_ops fault = ops;
    fault.wr = fault_wr;
    struct ipa_smmu_map m;
    assert(ipa_smmu_map_sid(&fault, IPA_SMMU_AP_SID, &m) == EIO);
    assert(!owns_lock && regs[IPA_SMMU_S2CR(0) / 4] == 0 && regs[IPA_SMMU_SMR(0) / 4] == 0);
}
int main(void)
{
    test_bad_ops();
    test_map_fresh();
    test_bank_retained();
    test_new_owner_keeps_route();
    test_no_free_bank();
    test_no_free_slot();
    test_gr1_and_unreferenced_banks();
    test_already_matched();
    test_conflicting_route();
    test_cbar_readback_fault();
    printf("PASS: IPA AP SID 0x4a0 SMMU S1 bypass slot/bank selection, retained-bank avoidance and readback\n");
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
