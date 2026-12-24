#!/usr/bin/env python3
"""Host ASan+UBSan tests for panic trace, stuck-CPU verdicts, work_interval/persona ABI, and sleep stats."""
from pathlib import Path
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
PANIC_H = ROOT / "xnu/files/osfmk/arm64/annibale_panic_trace.h"
STUCK_H = ROOT / "xnu/files/osfmk/arm64/annibale_stuck_cpu.h"
SLEEP_INC = ROOT / "xnu/files/bsd/dev/annibale/annibale_apss_sleep_stats.inc"
WI_PATCH = ROOT / "xnu26/patches/101-bsd%sys%work_interval.h.patch"
PERSONA_PATCH = ROOT / "xnu26/patches/105-bsd%sys%persona.h.patch"


def main() -> None:
    wi_txt = WI_PATCH.read_text()
    m_wi = re.search(r"\+(struct work_interval_instance_params \{.*?\n\+\};)", wi_txt, re.S)
    assert m_wi, "struct work_interval_instance_params not found in patch 101"
    wi_struct = "\n".join(line[1:] if line.startswith("+") else line for line in m_wi.group(1).splitlines())
    assert "+#define WORK_INTERVAL_OPERATION_START   0x00000006" in wi_txt
    assert "+#define WORK_INTERVAL_OPERATION_UPDATE  0x00000007" in wi_txt
    assert "+#define WORK_INTERVAL_OPERATION_FINISH  0x00000008" in wi_txt

    persona_txt = PERSONA_PATCH.read_text()
    assert "+#define PERSONA_OP_PIDINFO_AUDIT_TOKEN 10" in persona_txt

    sleep_txt = SLEEP_INC.read_text()
    m_sleep = re.search(r"(struct apss_sleep_stats \{.*?\};)", sleep_txt, re.S)
    m_eff = re.search(r"(static uint64_t\napss_sleep_effective_ticks\(.*?\n\})", sleep_txt, re.S)
    assert m_sleep and m_eff, "apss_sleep_effective_ticks not found in annibale_apss_sleep_stats.inc"

    harness = f"""
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "{PANIC_H}"
#include "{STUCK_H}"

{wi_struct}
_Static_assert(sizeof(struct work_interval_instance_params) == 0x38, "work_interval_instance_params must be 0x38 bytes");
_Static_assert(offsetof(struct work_interval_instance_params, wiip_instance_id) == 8, "wiip_instance_id offset");

{m_sleep.group(1)}
{m_eff.group(1)}

int main(void) {{
    /* 1. Panic trace formatting */
    char buf[128];
    const uint64_t slide = 0x10000000ULL;
    const uintptr_t pcs[] = {{
        0xfffffff017000010ULL, /* panic helper */
        0xfffffff017000100ULL, /* caller */
        0xfffffff017000200ULL, /* frame 1 -> 07000200 */
        0xfffffff017000300ULL, /* frame 2 -> 07000300 */
        0xfffffff017000400ULL, /* frame 3 -> 07000400 */
    }};
    size_t n = annibale_panic_trace_format(buf, sizeof(buf), pcs, 5, 0xfffffff017000100ULL, slide);
    assert(n == strlen(buf));
    assert(strcmp(buf, " <- 07000200 07000300 07000400") == 0);

    /* Caller absent: start from index 0, cap at 8 frames */
    uintptr_t many[12];
    for (unsigned i = 0; i < 12; i++) many[i] = (uintptr_t)(0xfffffff010000000ULL + i * 4u);
    n = annibale_panic_trace_format(buf, sizeof(buf), many, 12, 0xdeadbeefULL, slide);
    assert(n == strlen(buf));
    assert(strcmp(buf, " <- 00000000 00000004 00000008 0000000c 00000010 00000014 00000018 0000001c") == 0);

    /* Tight buffer safely truncates without overflow */
    char tiny[22];
    n = annibale_panic_trace_format(tiny, sizeof(tiny), pcs, 5, 0xfffffff017000100ULL, slide);
    assert(n == strlen(tiny) && strcmp(tiny, " <- 07000200 07000300") == 0);

    /* 2. Stuck-CPU verdict & tick math */
    struct annibale_stuck_view v = {{0}};
    assert(annibale_stuck_verdict(&v) == ANNIBALE_STUCK_IN_THREAD);
    v.poked = true; v.poke_irqs = 2;
    assert(annibale_stuck_verdict(&v) == ANNIBALE_STUCK_ANSWERS);
    v.poke_irqs = 0; v.idle_in = 1000; v.idle_out = 900;
    assert(annibale_stuck_verdict(&v) == ANNIBALE_STUCK_IN_IDLE);
    v.idle_out = 1100; v.irq_in = 1200; v.irq_out = 1150;
    assert(annibale_stuck_verdict(&v) == ANNIBALE_STUCK_IN_IRQ);
    v.irq_out = 1250; v.in_irq = true;
    assert(annibale_stuck_verdict(&v) == ANNIBALE_STUCK_IN_IRQ);
    v.in_irq = false;
    assert(annibale_stuck_verdict(&v) == ANNIBALE_STUCK_IN_THREAD);
    assert(strcmp(annibale_stuck_verdict_name(ANNIBALE_STUCK_IN_IDLE), "in-idle") == 0);
    assert(annibale_stuck_ago_us(19200000ULL, 0, 19200000ULL) == -1);
    assert(annibale_stuck_ago_us(100, 200, 19200000ULL) == 0);
    assert(annibale_stuck_ago_us(19200000ULL + 19200ULL, 19200ULL, 19200000ULL) == 1000000LL);

    /* 3. SMEM live-sleep effective tick calculation */
    struct apss_sleep_stats st = {{ .type = 1, .count = 5, .entered = 20000, .exited = 10000, .accumulated = 50000 }};
    assert(apss_sleep_effective_ticks(&st, 35000) == 65000);
    st.exited = 25000;
    assert(apss_sleep_effective_ticks(&st, 35000) == 50000);

    puts("PASS: panic trace, stuck-CPU verdict, work_interval/persona ABI, and sleep stats tests passed");
    return 0;
}}
"""
    with tempfile.TemporaryDirectory(prefix="test-xnu-perf-diag-") as td:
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
