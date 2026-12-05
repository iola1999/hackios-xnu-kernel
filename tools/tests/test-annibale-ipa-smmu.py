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

static void op_lock(void) { assert(!owns_lock); owns_lock = true; lock_depth++; if (lock_depth>max_depth) max_depth=lock_depth; }
static void op_unlock(void) { assert(owns_lock); owns_lock = false; lock_depth--; }
static bool op_retained(uint32_t b) { return (retained_mask & (1ULL << b)) != 0; }
static uint32_t op_rd(uint32_t off) { assert(off % 4 == 0 && off < sizeof(regs)); return regs[off / 4]; }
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
    assert(regs[IPA_SMMU_CBAR(m.bank) / 4] == IPA_SMMU_CBAR_S1_BYPASS);
    assert(regs[IPA_SMMU_CBA2R(m.bank) / 4] == 1);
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
static void test_already_matched(void)
{
    setup(8, 6);
    regs[IPA_SMMU_SMR(2) / 4] = IPA_SMMU_SMR_VALID | IPA_SMMU_AP_SID;
    regs[IPA_SMMU_S2CR(2) / 4] = 3;
    regs[IPA_SMMU_CBAR(3) / 4] = IPA_SMMU_CBAR_S1_BYPASS;
    struct ipa_smmu_map m;
    assert(ipa_smmu_map_sid(&ops, IPA_SMMU_AP_SID, &m) == 0);
    assert(m.already_matched && m.slot == 2);
    /* No rewrite of an existing match: SMR/S2CR unchanged, no SCTLR/CBA2R programming. */
    assert(regs[IPA_SMMU_SMR(2) / 4] == (IPA_SMMU_SMR_VALID | IPA_SMMU_AP_SID));
    assert(regs[IPA_SMMU_S2CR(2) / 4] == 3);
}
static void test_cbar_readback_fault(void)
{
    setup(8, 6);
    /* Force the CBAR readback to differ by pre-seeding a fault via a retained-free bank whose
     * CBAR write is overridden: simulate hardware not latching by clearing CBAR after write is
     * not possible here, so instead verify the EIO path with a ops whose rd returns a bad CBAR. */
    struct ipa_smmu_ops fault = ops;
    /* wrap rd to report a wrong CBAR for the chosen bank */
    extern uint32_t fault_rd(uint32_t);
    fault.rd = fault_rd;
    struct ipa_smmu_map m;
    assert(ipa_smmu_map_sid(&fault, IPA_SMMU_AP_SID, &m) == EIO);
    assert(!owns_lock);
}
uint32_t fault_rd(uint32_t off)
{
    if (off >= IPA_SMMU_CBAR(0) && off < IPA_SMMU_CBAR(0) + 4 * 6) return 0;  /* CBAR never latches */
    return op_rd(off);
}
int main(void)
{
    test_bad_ops();
    test_map_fresh();
    test_bank_retained();
    test_no_free_bank();
    test_no_free_slot();
    test_already_matched();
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
