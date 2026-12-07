#!/usr/bin/env python3
"""IPA ops-registration integration: glue wires the apps_smmu candidate, mapping runs under the
route mutex and skips camera-retained banks, ops==NULL gates EIO, and the preflight keeps
smmu_sid_owned false so bring-up stops at IPA_STOP_SMMU_SID before any SMMU write."""
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
DRIVER = ROOT / "xnu/files/bsd/dev/annibale"
DATA = DRIVER / "annibale_ipa_data.inc"


def extract(src: str, sig: str) -> str:
    i = src.index(sig)
    assert src[i - 1] == "\n", sig   # name at line start; return type on the previous line
    rt = src.rfind("\n", 0, i - 1) + 1   # include the return-type line
    j = src.index("{", i)
    depth = 0
    k = j
    while k < len(src):
        if src[k] == "{":
            depth += 1
        elif src[k] == "}":
            depth -= 1
            if depth == 0:
                return src[rt:k + 1]
        k += 1
    raise AssertionError("unbalanced " + sig)


HARNESS = r'''
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
typedef uintptr_t vm_offset_t;
typedef uint32_t vm_size_t;
#include "annibale_ipa_smmu.inc"
#include "annibale_ipa_bringup.inc"

static uint32_t regs[IPA_SMMU_SIZE / 4];
static bool owns_lock; static unsigned lock_count, lock_depth, max_depth;
static uint64_t retained_mask;
static bool map_ok;

/* Mocks for the apps_smmu candidate's exported functions (real definitions live in
 * annibale_apps_smmu.c / annibale_camera_smmu.inc; here we track the route mutex). */
void annibale_apps_smmu_lock(void)
{
    assert(!owns_lock); owns_lock = true; lock_depth++; lock_count++;
    if (lock_depth > max_depth) max_depth = lock_depth;
}
void annibale_apps_smmu_unlock(void) { assert(owns_lock); owns_lock = false; lock_depth--; }
bool annibale_camera_smmu_bank_retained(uint32_t b) { return (retained_mask & (1ULL << b)) != 0; }
vm_offset_t ml_io_map(vm_offset_t phys, vm_size_t size)
{
    (void)phys; (void)size; return map_ok ? (vm_offset_t)regs : 0;
}
/* IP0 CMD_DB present, BCM 5, unit 19200 kHz -> 120000/19200 = 6 (valid quantization). */
static const uint8_t ip0_aux[8] = { 0x00, 0x4B, 0, 0, 0, 0, 0, 0 };
uint32_t annibale_cmd_db_lookup(const char *key, const uint8_t **aux, uint32_t *len)
{
    (void)key; if (aux) *aux = ip0_aux; if (len) *len = 8; return 0x50000u;
}

static const struct ipa_smmu_ops *ipa_smmu_ops;
static vm_offset_t ipa_smmu_vbase;
__SET_OPS__
__RD__
__WR__
__REGISTER__
__SMMU_MAP__
__PREFLIGHT__

static void reset(void)
{
    memset(regs, 0, sizeof(regs));
    owns_lock = false; lock_count = 0; lock_depth = 0; max_depth = 0; retained_mask = 0;
    ipa_smmu_ops = NULL; ipa_smmu_vbase = 0; map_ok = true;
    regs[IPA_SMMU_IDR0 / 4] = 8;   /* SMR count */
    regs[IPA_SMMU_IDR1 / 4] = 6;   /* banks; pages exponent 0 -> 2 pages, 4KiB (bit31 clear) */
}

/* NEGATIVE CONTROL: without registration ops stay NULL and the map op gates EIO. */
static void test_ops_null_eio(void)
{
    reset();
    assert(ipa_smmu_ops == NULL);
    assert(ipa_data_smmu_map() == EIO);
    assert(lock_count == 0);
}

/* The glue wires the candidate's real lock/unlock/bank_retained and its own rd/wr. */
static void test_register_wires_candidate(void)
{
    reset();
    annibale_ipa_smmu_register();
    assert(ipa_smmu_ops != NULL);
    assert(ipa_smmu_ops->lock == annibale_apps_smmu_lock);
    assert(ipa_smmu_ops->unlock == annibale_apps_smmu_unlock);
    assert(ipa_smmu_ops->bank_retained == annibale_camera_smmu_bank_retained);
    assert(ipa_smmu_ops->rd == ipa_smmu_rd);
    assert(ipa_smmu_ops->wr == ipa_smmu_wr);
    assert(ipa_smmu_vbase == (vm_offset_t)regs);
    assert(lock_count == 0);   /* registration maps the window but takes no route lock */
}

/* After registration the AP SID maps under the candidate mutex and skips retained banks. */
static void test_map_under_lock_skip_retained(void)
{
    reset();
    retained_mask = (1ULL << 5) | (1ULL << 4);   /* camera retains banks 5 and 4 */
    annibale_ipa_smmu_register();
    assert(ipa_data_smmu_map() == 0);
    assert(lock_count == 1 && max_depth == 1 && !owns_lock);   /* one critical section, released */
    assert(regs[IPA_SMMU_CBAR(0x1000, 3) / 4] == IPA_SMMU_CBAR_S1_BYPASS);   /* highest free non-retained */
    assert(regs[IPA_SMMU_SMR(0) / 4] == (IPA_SMMU_SMR_VALID | IPA_SMMU_AP_SID));
    assert(regs[IPA_SMMU_S2CR(0) / 4] == 3);
    assert(regs[IPA_SMMU_CBAR(0x1000, 5) / 4] == 0 && regs[IPA_SMMU_CBAR(0x1000, 4) / 4] == 0);
}

/* NEGATIVE CONTROL: ml_io_map failure leaves ops NULL, map op gates EIO. */
static void test_map_failure_ops_null(void)
{
    reset();
    map_ok = false;
    annibale_ipa_smmu_register();
    assert(ipa_smmu_ops == NULL && ipa_smmu_vbase == 0);
    assert(ipa_data_smmu_map() == EIO);
}

/* Gate discipline: ops registered, yet preflight holds smmu_sid_owned/gsi_ee_confirmed false and
 * bring-up stops at IPA_STOP_SMMU_SID before the SMMU stage — no register write, no lock taken. */
static void test_preflight_gate_holds(void)
{
    reset();
    annibale_ipa_smmu_register();
    struct ipa_bringup_preflight p;
    ipa_data_preflight(&p);
    assert(p.ip0_present && p.ip0_bcm && p.ip0_quantize_ok);
    assert(p.smmu_sid_owned == false);
    assert(p.gsi_ee_confirmed == false);
    struct ipa_bringup b; memset(&b, 0, sizeof(b));
    assert(ipa_bringup_preflight(&b, &p) == EIO);
    assert(b.stop == IPA_STOP_SMMU_SID);
    assert(regs[IPA_SMMU_SMR(0) / 4] == 0 && regs[IPA_SMMU_CBAR(0x1000, 3) / 4] == 0);
    assert(lock_count == 0);   /* the map op never ran */
}

static unsigned icc_calls, smmu_calls, pas_calls, gsi_calls, dpm_calls, ep_calls;
static int mock_icc(void) { icc_calls++; return 0; }
static int mock_smmu(void) { smmu_calls++; return 0; }
static int mock_pas(void) { pas_calls++; return 0; }
static int mock_gsi(void) { gsi_calls++; return 0; }
static int mock_dpm(void) { dpm_calls++; return 0; }
static int mock_ep(void) { ep_calls++; return 0; }
static const struct ipa_bringup_ops mock_ops = { mock_icc, mock_smmu, mock_pas, mock_gsi, mock_dpm, mock_ep };

/* Full sequencer from IDLE: ops registered, yet preflight fails and no stage op runs. */
static void test_bringup_stops_before_smmu(void)
{
    reset();
    annibale_ipa_smmu_register();
    struct ipa_bringup_preflight p; ipa_data_preflight(&p);
    struct ipa_bringup b; memset(&b, 0, sizeof(b));
    icc_calls = smmu_calls = pas_calls = gsi_calls = dpm_calls = ep_calls = 0;
    assert(ipa_bringup_step(&b, &mock_ops, &p) == EIO);
    assert(b.stage == IPA_BRINGUP_FAILED && b.stop == IPA_STOP_SMMU_SID);
    assert(icc_calls == 0 && smmu_calls == 0 && pas_calls == 0 && gsi_calls == 0 && dpm_calls == 0 && ep_calls == 0);
    assert(lock_count == 0);
}

int main(void)
{
    test_ops_null_eio();
    test_register_wires_candidate();
    test_map_under_lock_skip_retained();
    test_map_failure_ops_null();
    test_preflight_gate_holds();
    test_bringup_stops_before_smmu();
    printf("PASS: IPA ops registration wires apps_smmu candidate, locked retained-bank mapping, EIO gate, preflight holds smmu_sid_owned false\n");
    return 0;
}
'''


def main() -> None:
    s = DATA.read_text()
    code = (HARNESS
            .replace("__SET_OPS__", extract(s, "annibale_ipa_smmu_set_ops(const struct ipa_smmu_ops *ops)"))
            .replace("__RD__", extract(s, "ipa_smmu_rd(uint32_t off)"))
            .replace("__WR__", extract(s, "ipa_smmu_wr(uint32_t off, uint32_t val)"))
            .replace("__REGISTER__", extract(s, "annibale_ipa_smmu_register(void)"))
            .replace("__SMMU_MAP__", extract(s, "ipa_data_smmu_map(void)"))
            .replace("__PREFLIGHT__", extract(s, "ipa_data_preflight(struct ipa_bringup_preflight *p)")))
    with tempfile.TemporaryDirectory(prefix="ipa-smmu-ops-") as d:
        src = Path(d) / "test.c"
        exe = Path(d) / "test"
        src.write_text(code)
        subprocess.run(["clang", "-std=c17", "-Wall", "-Wextra", "-Werror",
                        "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                        "-I", str(DRIVER), str(src), "-o", str(exe)], check=True)
        subprocess.run([str(exe)], check=True)


if __name__ == "__main__":
    main()
