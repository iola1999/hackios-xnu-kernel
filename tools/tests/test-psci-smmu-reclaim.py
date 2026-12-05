#!/usr/bin/env python3
"""Host ASan+UBSan tests for psci_smp_others_stopped(): the stop-timeout gate for lockless SMMU reclaim.

Condition 1 (P13 §8): psci_smp_stop_others() leaves a core running on stop-timeout; the loader's
lockless apps-SMMU reclaim must confirm the others stopped before touching the SMMU. This exercises
the production query against a simulated CPU stage / PSCI affinity state, including the negative
control where a core is left running.
"""
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
PSCI_C = ROOT / "xnu/files/osfmk/arm64/psci_smp.c"

HARNESS = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define MAX_CPUS 8
#define PSCI_SMP_CPU_OFF      4
#define PSCI_AFFINITY_INFO    0xC4000004u
#define PSCI_AFFINITY_OFF     1
#define acquire __ATOMIC_ACQUIRE
#define os_atomic_load(p, mo) __atomic_load_n((p), (mo))

typedef struct { uint32_t cpu_phys_id; } cpu_data_t;
static cpu_data_t g_cpus[MAX_CPUS];
static int g_cur_cpu = 0;
static int g_max_cpu = 3;
static uint32_t psci_smp_started;
static uint32_t psci_smp_cpu_stage[MAX_CPUS];
static int64_t g_affinity[MAX_CPUS];      /* PSCI_AFFINITY_INFO result per cpu */
static unsigned g_affinity_calls;

static cpu_data_t *cpu_datap(int cpu) { return (cpu >= 0 && cpu <= g_max_cpu) ? &g_cpus[cpu] : NULL; }
static int cpu_number(void) { return g_cur_cpu; }
static int ml_get_max_cpu_number(void) { return g_max_cpu; }
static int64_t psci_call(uint64_t fn, uint64_t a1, uint64_t a2, uint64_t a3)
{
    (void)a2; (void)a3;
    assert(fn == PSCI_AFFINITY_INFO);
    g_affinity_calls++;
    for (int c = 0; c <= g_max_cpu; c++) {
        if (g_cpus[c].cpu_phys_id == a1) {
            return g_affinity[c];
        }
    }
    return -1;
}

__QUERY__

static void reset(void)
{
    memset(g_cpus, 0, sizeof(g_cpus));
    memset(psci_smp_cpu_stage, 0, sizeof(psci_smp_cpu_stage));
    for (int c = 0; c < MAX_CPUS; c++) { g_affinity[c] = PSCI_AFFINITY_OFF; }
    g_cpus[0].cpu_phys_id = 0x100; g_cpus[1].cpu_phys_id = 0x101;
    g_cpus[2].cpu_phys_id = 0x200; g_cpus[3].cpu_phys_id = 0x201;
    g_cur_cpu = 0; g_max_cpu = 3; g_affinity_calls = 0;
    psci_smp_started = 0;
}

int main(void)
{
    /* Single core: nothing else was started, reclaim is safe. */
    reset();
    psci_smp_started = 0;
    assert(psci_smp_others_stopped() == true);
    assert(g_affinity_calls == 0);

    /* All started others reached stage OFF: safe, affinity not even queried. */
    reset();
    psci_smp_started = (1u << 1) | (1u << 2) | (1u << 3);
    psci_smp_cpu_stage[1] = PSCI_SMP_CPU_OFF;
    psci_smp_cpu_stage[2] = PSCI_SMP_CPU_OFF;
    psci_smp_cpu_stage[3] = PSCI_SMP_CPU_OFF;
    assert(psci_smp_others_stopped() == true);

    /* Stage not OFF but firmware reports affinity OFF: still confirmed gone. */
    reset();
    psci_smp_started = (1u << 1);
    psci_smp_cpu_stage[1] = 3;                 /* RUNNING stage, but affinity OFF */
    g_affinity[1] = PSCI_AFFINITY_OFF;
    assert(psci_smp_others_stopped() == true);

    /* NEGATIVE CONTROL: a core left running (stage != OFF and affinity != OFF) blocks reclaim. */
    reset();
    psci_smp_started = (1u << 1) | (1u << 2);
    psci_smp_cpu_stage[1] = PSCI_SMP_CPU_OFF;
    psci_smp_cpu_stage[2] = 3;                 /* stuck running */
    g_affinity[2] = 0;                         /* affinity ON */
    assert(psci_smp_others_stopped() == false);

    /* NEGATIVE CONTROL: affinity cannot be determined (<0) and stage != OFF -> treated as running. */
    reset();
    psci_smp_started = (1u << 1);
    psci_smp_cpu_stage[1] = 3;
    g_affinity[1] = -1;
    assert(psci_smp_others_stopped() == false);

    /* The boot cpu (me) and non-started cpus are skipped even if their state looks running. */
    reset();
    psci_smp_started = (1u << 1);
    psci_smp_cpu_stage[0] = 3; g_affinity[0] = 0;   /* me, boot cpu: ignored */
    psci_smp_cpu_stage[3] = 3; g_affinity[3] = 0;   /* not started: ignored */
    psci_smp_cpu_stage[1] = PSCI_SMP_CPU_OFF;
    assert(psci_smp_others_stopped() == true);

    /* All running -> false; flipping the last running core to OFF turns it true. */
    reset();
    psci_smp_started = (1u << 1) | (1u << 2);
    psci_smp_cpu_stage[1] = 3; g_affinity[1] = 0;
    psci_smp_cpu_stage[2] = 3; g_affinity[2] = 0;
    assert(psci_smp_others_stopped() == false);
    psci_smp_cpu_stage[2] = PSCI_SMP_CPU_OFF;
    assert(psci_smp_others_stopped() == false);   /* cpu1 still running */
    psci_smp_cpu_stage[1] = PSCI_SMP_CPU_OFF;
    assert(psci_smp_others_stopped() == true);

    printf("PASS: psci_smp_others_stopped stop-timeout gate (single-core, stage/affinity OFF, left-running negative controls)\n");
    return 0;
}
'''


def extract_query(src: str) -> str:
    start = src.index("bool\npsci_smp_others_stopped(void)")
    end = src.index("\n/*\n * Where a processor learns that the system is ending", start)
    return src[start:end]


def main() -> None:
    code = HARNESS.replace("__QUERY__", extract_query(PSCI_C.read_text()))
    with tempfile.TemporaryDirectory(prefix="psci-smmu-reclaim-") as d:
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
