#!/usr/bin/env python3
"""Host ASan+UBSan tests for ARM64 microarchitecture patches (SSBS, Inner Shareable, ISAR0 crypto)."""
from pathlib import Path
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
PATCHES = ROOT / "xnu26/patches"


def main() -> None:
    p_proc = (PATCHES / "43-osfmk%arm64%proc_reg.h.patch").read_text()
    p_status = (PATCHES / "99-osfmk%arm64%status.c.patch").read_text()
    p_comm = (PATCHES / "100-osfmk%arm%commpage%commpage.c.patch").read_text()

    # Verify patch contents directly before running compiled behavioral checks.
    assert "+#define SH_OUTER_MEMORY 0x3" in p_proc
    assert "TCR_SH0_INNER" in p_proc and "TCR_SH1_INNER" in p_proc
    assert "user64_default_cpsr()" in p_status and "PSR64_SSBS_64" in p_status
    assert "ID_AA64ISAR0_EL1_AES_PMULL_EN" in p_comm and "kHasARMv8Crypto" in p_comm

    # Extract user64_default_cpsr and commpage #else block from patches.
    m_cpsr = re.search(r"\+static inline uint32_t\n\+user64_default_cpsr\(void\)\n\+\{\n(.*?)\n\+\}", p_status, re.S)
    assert m_cpsr, "user64_default_cpsr not found in status.c patch"
    cpsr_body = "\n".join(line[1:] for line in m_cpsr.group(1).splitlines())

    m_isar = re.search(r"\+#else\n(.*?)\n #endif /\* __ARM_V8_CRYPTO_EXTENSIONS__ \*/", p_comm, re.S)
    assert m_isar, "ISAR0 #else block not found in commpage.c patch"
    isar_body = "\n".join(line[1:] for line in m_isar.group(1).splitlines())

    harness = f"""
#include <assert.h>
#include <stdint.h>
#include <stdio.h>

#define PSR64_USER64_DEFAULT 0x00000000u
#define PSR64_SSBS_64        (1u << 12)
static int gARM_FEAT_SSBS;

static inline uint32_t
user64_default_cpsr(void)
{{
{cpsr_body}
}}

#define ID_AA64ISAR0_EL1_AES_OFFSET    4
#define ID_AA64ISAR0_EL1_AES_MASK      (0xfull << ID_AA64ISAR0_EL1_AES_OFFSET)
#define ID_AA64ISAR0_EL1_AES_EN        (1ull << ID_AA64ISAR0_EL1_AES_OFFSET)
#define ID_AA64ISAR0_EL1_AES_PMULL_EN  (2ull << ID_AA64ISAR0_EL1_AES_OFFSET)
#define ID_AA64ISAR0_EL1_SHA1_OFFSET   8
#define ID_AA64ISAR0_EL1_SHA1_MASK     (0xfull << ID_AA64ISAR0_EL1_SHA1_OFFSET)
#define ID_AA64ISAR0_EL1_SHA1_EN       (1ull << ID_AA64ISAR0_EL1_SHA1_OFFSET)
#define ID_AA64ISAR0_EL1_SHA2_OFFSET   12
#define ID_AA64ISAR0_EL1_SHA2_MASK     (0xfull << ID_AA64ISAR0_EL1_SHA2_OFFSET)
#define ID_AA64ISAR0_EL1_SHA2_EN       (1ull << ID_AA64ISAR0_EL1_SHA2_OFFSET)
#define kHasARMv8Crypto                (1ull << 20)

static int gARM_FEAT_AES, gARM_FEAT_PMULL, gARM_FEAT_SHA1, gARM_FEAT_SHA256;

static uint64_t decode_isar0(uint64_t isar0) {{
    uint64_t bits = 0;
    gARM_FEAT_AES = gARM_FEAT_PMULL = gARM_FEAT_SHA1 = gARM_FEAT_SHA256 = 0;
{isar_body}
    return bits;
}}

int main(void) {{
    gARM_FEAT_SSBS = 0;
    assert(user64_default_cpsr() == PSR64_USER64_DEFAULT);
    gARM_FEAT_SSBS = 1;
    assert(user64_default_cpsr() == (PSR64_USER64_DEFAULT | PSR64_SSBS_64));

    /* All absent */
    assert(decode_isar0(0) == 0);
    assert(!gARM_FEAT_AES && !gARM_FEAT_PMULL && !gARM_FEAT_SHA1 && !gARM_FEAT_SHA256);

    /* AES without PMULL: kHasARMv8Crypto must stay clear */
    assert(decode_isar0(ID_AA64ISAR0_EL1_AES_EN | ID_AA64ISAR0_EL1_SHA1_EN | ID_AA64ISAR0_EL1_SHA2_EN) == 0);
    assert(gARM_FEAT_AES && !gARM_FEAT_PMULL && gARM_FEAT_SHA1 && gARM_FEAT_SHA256);

    /* Oryon SM8750: AES+PMULL (2), SHA1 (1), SHA2-512 (2) -> all 4 set + kHasARMv8Crypto */
    uint64_t oryon = ID_AA64ISAR0_EL1_AES_PMULL_EN | ID_AA64ISAR0_EL1_SHA1_EN | (2ull << ID_AA64ISAR0_EL1_SHA2_OFFSET);
    assert(decode_isar0(oryon) == kHasARMv8Crypto);
    assert(gARM_FEAT_AES && gARM_FEAT_PMULL && gARM_FEAT_SHA1 && gARM_FEAT_SHA256);

    puts("PASS: ARM64 microarch (SSBS, Inner Shareable, ISAR0 crypto) tests passed");
    return 0;
}}
"""
    with tempfile.TemporaryDirectory(prefix="test-arm64-microarch-") as td:
        src = Path(td) / "test.c"
        exe = Path(td) / "test"
        src.write_text(harness)
        subprocess.run([
            "clang", "-std=gnu11", "-O1", "-Wall", "-Wextra", "-Werror",
            "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
            str(src), "-o", str(exe),
        ], check=True)
        subprocess.run([str(exe)], check=True)


if __name__ == "__main__":
    main()
