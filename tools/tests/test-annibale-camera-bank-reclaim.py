#!/usr/bin/env python3
"""Host ASan+UBSan tests for the camera context-bank reclaim ownership guard (P13 §8 condition 2).

The camera records its chosen bank before programming/verifying CBAR. The loader reclaim must only
access a context bank once CBAR has assigned an S1 VMID. This extracts the production cam_smmu_bank_free
and the actual bank-reclaim block from annibale_camera_return_quiesce(), and checks the guard against a
simulated SMMU register file, including the negative control of a recorded-but-unconfigured bank.
"""
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
DRIVER = ROOT / "xnu/files/bsd/dev/annibale"

HARNESS = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef uintptr_t vm_offset_t;
#define CAM_SMMU_GR1_CBAR(n)   (0x000u + 4u * (n))
#define CAM_SMMU_GR1_CBA2R(n)  (0x800u + 4u * (n))
#define CAM_SMMU_CBAR_S1       0x1f300u
#define CAM_SMMU_SCTLR         0x000u
#define CAM_SMMU_TLBIASID      0x610u
#define CAM_SMMU_TLBSYNC       0x7f0u
#define CAM_SMMU_TLBSTATUS     0x7f4u

static uint32_t regs[0x3000 / 4];
static vm_offset_t cam_smmu_base;
static uint32_t cam_smmu_page_size, cam_smmu_cb_offset;
static uint8_t cam_smmu_bank;
static bool cam_smmu_sync_failed;
static unsigned sctlr_writes, tlbia_writes;

static uint32_t reg_rd(vm_offset_t base, uint32_t off)
{
    assert(base == cam_smmu_base && off % 4 == 0 && off < sizeof(regs));
    return regs[off / 4];
}
static void reg_wr(vm_offset_t base, uint32_t off, uint32_t val)
{
    assert(base == cam_smmu_base && off % 4 == 0 && off < sizeof(regs));
    if (off == cam_smmu_cb_offset + CAM_SMMU_SCTLR) { sctlr_writes++; }
    if (off == cam_smmu_cb_offset + CAM_SMMU_TLBIASID) { tlbia_writes++; }
    regs[off / 4] = val;
}
static bool cam_return_poll(vm_offset_t base, uint32_t off, uint32_t mask, uint32_t expected, uint32_t us)
{
    (void)base; (void)us;
    return (reg_rd(cam_smmu_base, off) & mask) == expected;
}

__BANK_FREE__

static bool reclaim_bank(void)
{
__BANK_BLOCK__
    return true;
}

static void setup(uint8_t bank, uint32_t cbar, uint32_t cba2r)
{
    memset(regs, 0, sizeof(regs));
    cam_smmu_base = 0x10000;
    cam_smmu_page_size = 0x1000;
    cam_smmu_bank = bank;
    cam_smmu_cb_offset = 0x2000;
    cam_smmu_sync_failed = false;
    sctlr_writes = 0; tlbia_writes = 0;
    if (bank != 0xffu) {
        regs[(cam_smmu_page_size + CAM_SMMU_GR1_CBAR(bank)) / 4] = cbar;
        regs[(cam_smmu_page_size + CAM_SMMU_GR1_CBA2R(bank)) / 4] = cba2r;
    }
    regs[(cam_smmu_cb_offset + CAM_SMMU_SCTLR) / 4] = 1u;   /* SCTLR.M set before reclaim */
    regs[(cam_smmu_cb_offset + CAM_SMMU_TLBSTATUS) / 4] = 0u;
}

int main(void)
{
    /* Configured bank (CBAR assigned S1 VMID, CBA2R VA64): guard passes, reclaim disables SCTLR + TLB. */
    setup(3, CAM_SMMU_CBAR_S1, 1u);
    assert(cam_smmu_bank_free(3) == false);
    assert(reclaim_bank() == true);
    assert(sctlr_writes == 1 && tlbia_writes == 1);
    assert(regs[(cam_smmu_cb_offset + CAM_SMMU_SCTLR) / 4] == 0u);
    assert(regs[(cam_smmu_cb_offset + CAM_SMMU_TLBIASID) / 4] == 3u);

    /* NEGATIVE CONTROL: bank recorded but CBAR/CBA2R still 0 (config interrupted before permission
     * confirmed). The guard must skip the context bank entirely: no SCTLR/TLB access. */
    setup(3, 0u, 0u);
    assert(cam_smmu_bank_free(3) == true);
    assert(reclaim_bank() == true);
    assert(sctlr_writes == 0 && tlbia_writes == 0);
    assert(regs[(cam_smmu_cb_offset + CAM_SMMU_SCTLR) / 4] == 1u);   /* untouched */

    /* CBAR assigned but CBA2R not yet written: VMID present, context accessible, reclaim proceeds. */
    setup(5, CAM_SMMU_CBAR_S1, 0u);
    assert(cam_smmu_bank_free(5) == false);
    assert(reclaim_bank() == true);
    assert(sctlr_writes == 1);

    /* No bank recorded (0xff): nothing to reclaim. */
    setup(0xffu, 0u, 0u);
    assert(reclaim_bank() == true);
    assert(sctlr_writes == 0);

    /* SMMU not mapped (base 0): nothing to reclaim. */
    setup(3, CAM_SMMU_CBAR_S1, 1u);
    cam_smmu_base = 0;
    assert(reclaim_bank() == true);
    assert(sctlr_writes == 0);

    printf("PASS: camera context-bank reclaim ownership guard (configured access, unconfigured-bank negative control)\n");
    return 0;
}
'''


def extract_bank_free(src: str) -> str:
    start = src.index("static bool\ncam_smmu_bank_free(uint32_t bank)")
    end = src.index("\nstatic bool\ncam_smmu_bank_valid(", start)
    return src[start:end]


def extract_bank_block(src: str) -> str:
    start = src.index("\tif (cam_smmu_bank != 0xffu && cam_smmu_base != 0")
    end = src.index("\n\tcam_return_lens_park();", start)
    return src[start:end]


def main() -> None:
    smmu = (DRIVER / "annibale_camera_smmu.inc").read_text()
    camera = (DRIVER / "annibale_camera.c").read_text()
    code = HARNESS.replace("__BANK_FREE__", extract_bank_free(smmu)).replace("__BANK_BLOCK__", extract_bank_block(camera))
    with tempfile.TemporaryDirectory(prefix="camera-bank-reclaim-") as d:
        src = Path(d) / "test.c"
        exe = Path(d) / "test"
        src.write_text(code)
        subprocess.run([
            "clang", "-std=c11", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
            "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
            str(src), "-o", str(exe),
        ], check=True)
        subprocess.run([str(exe)], check=True)


if __name__ == "__main__":
    main()
