#!/usr/bin/env python3
"""Host ASan+UBSan tests for clutch interactivity ageout fixes and UI critical floor."""
from pathlib import Path
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
HEADER = ROOT / "xnu/files/osfmk/kern/sched_clutch_interactivity.h"
PATCH = ROOT / "xnu26/patches/106-osfmk%kern%sched_clutch.c.patch"


def main() -> None:
    patch_txt = PATCH.read_text()
    # Extract only '+' and ' ' lines of the sched_clutch_ui_critical_interactivity_floor hunk.
    start = patch_txt.index("+static inline uint8_t\n+sched_clutch_ui_critical_interactivity_floor(")
    end = patch_txt.index("\n \n /*", start)
    floor_lines = [
        line[1:]
        for line in patch_txt[start:end].splitlines()
        if line.startswith(("+", " "))
    ]
    floor_fn = "\n".join(floor_lines)

    harness = f"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#include "{HEADER}"

#define THREAD_GROUP_FLAGS_CRITICAL (1u << 2)
typedef enum {{
    TH_BUCKET_FIXPRI = 0,
    TH_BUCKET_SHARE_FG = 1,
    TH_BUCKET_SHARE_IN = 2,
    TH_BUCKET_SHARE_DF = 3,
    TH_BUCKET_SHARE_UT = 4,
    TH_BUCKET_SHARE_BG = 5,
}} sched_bucket_t;
static uint8_t sched_clutch_bucket_group_interactive_pri = 10;

{floor_fn}

int main(void) {{
    const uint8_t pri = 10;
    const uint64_t min_window = 1000000ULL;

    /* 1. Regression: blocked == 0 must not divide by zero or collapse to (0, 0). */
    uint64_t used = 5000000ULL, blocked = 0;
    sched_clutch_cpu_pending_adjust(&used, &blocked, 1, pri, 0, min_window);
    assert(used + blocked == 5000000ULL);
    assert(sched_clutch_score_from_pair(used, blocked, pri, 0) == 1);

    /* Step by 1 point across the entire [0, 2*pri] score range. */
    for (uint8_t step = 2; step <= 2 * pri; step++) {{
        sched_clutch_cpu_pending_adjust(&used, &blocked, 1, pri, 0, min_window);
        assert(sched_clutch_score_from_pair(used, blocked, pri, 0) == step);
    }}
    assert(used == 0 && blocked == 5000000ULL);

    /* 2. Zero-history pair uses min_window and advances from previous score. */
    used = 0; blocked = 0;
    sched_clutch_cpu_pending_adjust(&used, &blocked, 3, pri, 4, min_window);
    assert(used + blocked == min_window);
    assert(sched_clutch_score_from_pair(used, blocked, pri, 4) == 7);

    /* 3. Saturation: 256+ pending intervals must not wrap uint8_t to 0. */
    assert(sched_clutch_pending_intervals(256ULL * 1000ULL, 1000ULL) == UINT8_MAX);
    assert(sched_clutch_pending_intervals(1000000ULL * 1000ULL, 1000ULL) == UINT8_MAX);
    assert(sched_clutch_pending_intervals(999ULL, 1000ULL) == 0);
    assert(sched_clutch_pending_intervals(1000ULL, 0ULL) == 0);

    /* 4. Large uint64 values must not overflow score computation. */
    uint64_t big_u = UINT64_MAX - 100ULL, big_b = UINT64_MAX - 100ULL;
    assert(sched_clutch_score_from_pair(big_u, big_b, pri, 0) == pri);
    sched_clutch_cpu_pending_adjust(&big_u, &big_b, 5, pri, 0, min_window);
    assert(sched_clutch_score_from_pair(big_u, big_b, pri, 0) == pri + 5);

    /* 5. UI critical interactivity floor: FG/IN -> 2*pri, DF -> pri, UT/BG unchanged. */
    assert(sched_clutch_ui_critical_interactivity_floor(THREAD_GROUP_FLAGS_CRITICAL, TH_BUCKET_SHARE_FG, 0) == 20);
    assert(sched_clutch_ui_critical_interactivity_floor(THREAD_GROUP_FLAGS_CRITICAL, TH_BUCKET_SHARE_IN, 5) == 20);
    assert(sched_clutch_ui_critical_interactivity_floor(THREAD_GROUP_FLAGS_CRITICAL, TH_BUCKET_SHARE_DF, 2) == 10);
    assert(sched_clutch_ui_critical_interactivity_floor(THREAD_GROUP_FLAGS_CRITICAL, TH_BUCKET_SHARE_DF, 15) == 15);
    assert(sched_clutch_ui_critical_interactivity_floor(THREAD_GROUP_FLAGS_CRITICAL, TH_BUCKET_SHARE_UT, 0) == 0);
    assert(sched_clutch_ui_critical_interactivity_floor(THREAD_GROUP_FLAGS_CRITICAL, TH_BUCKET_SHARE_BG, 0) == 0);
    assert(sched_clutch_ui_critical_interactivity_floor(0, TH_BUCKET_SHARE_FG, 3) == 3);

    puts("PASS: sched_clutch interactivity ageout and UI critical floor tests passed");
    return 0;
}}
"""
    with tempfile.TemporaryDirectory(prefix="test-sched-clutch-") as td:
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
