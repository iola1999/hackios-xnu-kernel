#!/usr/bin/env python3
"""Host ASan+UBSan and arm64 assembler tests for EL0 timebase fast-trap (locore.s + policy header)."""
from pathlib import Path
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
POLICY_H = ROOT / "xnu/files/osfmk/arm64/arm64_timebase_fasttrap_policy.h"
LOCORE_PATCH = ROOT / "xnu26/patches/80-osfmk%arm64%locore.s.patch"


def test_c_policy() -> None:
    harness = f"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "{POLICY_H}"

int main(void) {{
    uint8_t tf[8192];
    memset(tf, 0, sizeof(tf));

    /* Basic trap matching */
    assert(arm64_fasttrap_matches_trap_num(-3, true));
    assert(arm64_fasttrap_matches_trap_num(-4, true));
    assert(!arm64_fasttrap_matches_trap_num(-4, false));
    assert(!arm64_fasttrap_matches_trap_num(-2, true));
    assert(!arm64_fasttrap_matches_trap_num(0, true));

    /* Normal 5:4 and 1:1 classification */
    assert(arm64_fasttrap_classify(ARM64_FASTTRAP_ESR_SVC64_SWI80, -3, true, 0, 0, NULL, 0, 0, 1)
           == ARM64_FASTTRAP_SCALE_5TO4);
    assert(arm64_fasttrap_classify(ARM64_FASTTRAP_ESR_SVC64_SWI80, -4, true, 0, 0, NULL, 0, 0, 0)
           == ARM64_FASTTRAP_SCALE_1TO1);

    /* Non-SVC #0x80 ESR must fall back */
    assert(arm64_fasttrap_classify(0x56000081ULL, -3, true, 0, 0, NULL, 0, 0, 1) == ARM64_FASTTRAP_FALLBACK);
    assert(arm64_fasttrap_classify(0x92000000ULL, -3, true, 0, 0, NULL, 0, 0, 1) == ARM64_FASTTRAP_FALLBACK);

    /* kdebug gates: disabled, typefilter with 0x0103 cleared -> fast; 0x0103 set or emit=ALL or NULL tf -> fallback */
    assert(!arm64_fasttrap_kdebug_traced(0u, 1u, NULL));
    assert(!arm64_fasttrap_kdebug_traced(1u, ARM64_FASTTRAP_KDEMIT_DISABLE, NULL));
    assert(arm64_fasttrap_kdebug_traced(1u, 1u /* KDEMIT_ALL */, tf));
    assert(arm64_fasttrap_kdebug_traced(1u, ARM64_FASTTRAP_KDEMIT_TYPEFILTER, NULL));
    assert(!arm64_fasttrap_kdebug_traced(1u, ARM64_FASTTRAP_KDEMIT_TYPEFILTER, tf));
    tf[ARM64_FASTTRAP_KDBG_SYNC_ARM_BYTE] = (uint8_t)(1u << ARM64_FASTTRAP_KDBG_SYNC_ARM_BIT);
    assert(arm64_fasttrap_kdebug_traced(1u, ARM64_FASTTRAP_KDEMIT_TYPEFILTER, tf));
    assert(arm64_fasttrap_classify(ARM64_FASTTRAP_ESR_SVC64_SWI80, -3, true,
           1u, ARM64_FASTTRAP_KDEMIT_TYPEFILTER, tf, 0, 0, 1) == ARM64_FASTTRAP_FALLBACK);

    /* timebase_validation or pending AST must fall back */
    assert(arm64_fasttrap_classify(ARM64_FASTTRAP_ESR_SVC64_SWI80, -3, true, 0, 0, NULL, 1, 0, 1)
           == ARM64_FASTTRAP_FALLBACK);
    assert(arm64_fasttrap_classify(ARM64_FASTTRAP_ESR_SVC64_SWI80, -3, true, 0, 0, NULL, 0, 1, 1)
           == ARM64_FASTTRAP_FALLBACK);

    /* Bit-for-bit 5/4 shift-add equivalence against (c / 4) * 5 + (c % 4) * 5 / 4 */
    const uint64_t samples[] = {{ 0, 1, 2, 3, 4, 5, 7, 19200000ULL, 0x123456789abcdefULL, (1ULL << 60) - 1 }};
    for (size_t i = 0; i < sizeof(samples) / sizeof(samples[0]); i++) {{
        uint64_t c = samples[i];
        uint64_t ref = (c / 4ULL) * 5ULL + ((c % 4ULL) * 5ULL) / 4ULL;
        assert(arm64_timebase_from_counter_with_base(c, 1, 1000ULL) == ref + 1000ULL);
        assert(arm64_timebase_from_counter_with_base(c, 0, 1000ULL) == c + 1000ULL);
        assert(arm64_conttime_from_counter(c, 1, 1000ULL, 555ULL) == ref + 1555ULL);
    }}

    puts("PASS: EL0 timebase fast-trap C policy tests passed");
    return 0;
}}
"""
    with tempfile.TemporaryDirectory(prefix="test-fasttrap-c-") as td:
        src = Path(td) / "test.c"
        exe = Path(td) / "test"
        src.write_text(harness)
        subprocess.run([
            "clang", "-std=gnu11", "-O1", "-Wall", "-Wextra", "-Werror",
            "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
            str(src), "-o", str(exe),
        ], check=True)
        subprocess.run([str(exe)], check=True)


def extract_added_blocks(patch_txt: str) -> list[str]:
    blocks: list[str] = []
    cur: list[str] | None = None
    depth = 0
    for line in patch_txt.splitlines():
        if not line.startswith("+") or line.startswith("+++"):
            continue
        body = line[1:]
        if cur is None and body.startswith("#if defined(ANNIBALE_ARM64E_USERLAND)"):
            cur = [body]
            depth = 1
        elif cur is not None:
            cur.append(body)
            if body.startswith("#if"):
                depth += 1
            elif body.startswith("#endif"):
                depth -= 1
                if depth == 0:
                    blocks.append("\n".join(cur))
                    cur = None
    return blocks


def test_arm64_asm() -> None:
    patch_txt = LOCORE_PATCH.read_text()
    blocks = extract_added_blocks(patch_txt)
    assert len(blocks) == 2, f"Expected 2 assembly blocks in locore.s patch, got {len(blocks)}"
    no_comments = re.sub(r"/\*.*?\*/|//[^\n]*", "", "\n".join(blocks), flags=re.S)
    assert "CNTVCTSS_EL0" not in no_comments, "Must not execute CNTVCTSS_EL0"
    assert "dmb\t\tishld" in blocks[1], "Missing dmb ishld in mach_continuous_time retry loop"

    asm = f"""
#define __ASSEMBLER__ 1
#define ANNIBALE_ARM64E_USERLAND 1
#define DEVELOPMENT 1
#define EXT(sym) _##sym
#define ACT_CPUDATAP 0x48
#define CPU_PENDING_AST 0x10
#define CPU_BASE_TIMEBASE 0x20
.macro ERET_NO_STRAIGHT_LINE_SPECULATION
    eret
    dsb nsh
    isb
.endmacro
#include "{POLICY_H}"
    .text
    .align 2
el0_synchronous_vector_64_long:
{blocks[0]}
    nop
{blocks[1]}
"""
    with tempfile.TemporaryDirectory(prefix="test-fasttrap-asm-") as td:
        sfile = Path(td) / "fasttrap.S"
        ofile = Path(td) / "fasttrap.o"
        sfile.write_text(asm)
        subprocess.run([
            "clang", "-arch", "arm64", "-c", "-x", "assembler-with-cpp",
            str(sfile), "-o", str(ofile),
        ], check=True)
    print("PASS: EL0 timebase fast-trap arm64 assembly check passed")


if __name__ == "__main__":
    test_c_policy()
    test_arm64_asm()
