#!/usr/bin/env python3
"""Replay acknowledged GICv3 INTIDs through the production IRQ handler."""
from pathlib import Path
import re
import subprocess
import tempfile

SRC = Path(__file__).resolve().parents[2] / "xnu/files/osfmk/arm64/gic_v3_irq.c"

HARNESS = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#ifndef __unused
#define __unused __attribute__((unused))
#endif
#define TRUE true
#define ISB_SY 0
#define __builtin_arm_isb(...) ((void)0)
#define __builtin_arm_rsr64(reg) (strcmp((reg), "MPIDR_EL1") == 0 ? test_mpidr : read_iar())
#define __builtin_arm_wsr64(reg, value) write_eoir(value)
#define os_atomic_inc(ptr, order) (++*(ptr))
#define MAX_CPUS 8

typedef struct { uint32_t cpu_phys_id; } cpu_data_t;
static cpu_data_t route_cpus[MAX_CPUS];
static uintptr_t gicr_cpu_base[MAX_CPUS];
static int route_max_cpu = 5;
static uint64_t test_mpidr = 0x80010100ull;

static int ml_get_max_cpu_number(void) { return route_max_cpu; }
static cpu_data_t *cpu_datap(int cpu) { return (cpu >= 0 && cpu <= route_max_cpu) ? &route_cpus[cpu] : NULL; }

static uint64_t gic_active_iar[1], gic_unhandled_count, gic_unhandled_lpis[1];
static uint32_t gic_last_unhandled, masked, owned_lpi;
static uint64_t pending[3], eoir[3];
static unsigned reads, completions, timers, lpi_calls;
static struct { int cpu_decrementer; } cpu_data;
#define getCpuDatap() (&cpu_data)

static uint64_t read_iar(void)
{
    assert(reads < sizeof(pending) / sizeof(*pending));
    return pending[reads++];
}

static void write_eoir(uint64_t value)
{
    assert(completions < sizeof(eoir) / sizeof(*eoir));
    assert(gic_active_iar[0] == (value | GIC_IAR_TAKEN));
    eoir[completions++] = value;
}

static int cpu_number(void) { return 0; }
static void gic_prof_sample(int cpu) { assert(cpu == 0); }
static void rtclock_intr(bool intr) { assert(intr); timers++; }
static void gic_mask(uint32_t intid) { assert(intid < 1020); masked = intid; }
static bool gic_lpi_handle(uint32_t intid, int cpu)
{
    assert(intid >= 8192 && cpu == 0 && gic_active_iar[0] == (intid | GIC_IAR_TAKEN));
    lpi_calls++;
    return intid == owned_lpi;
}
static bool gic_spi_handle(uint32_t intid, int cpu)
{
    assert(intid < 1020 && cpu == 0);
    return false;
}
static void gic_count_signal(int cpu) { assert(cpu == 0); }
static void cpu_signal_handler(void) {}
static void psci_smp_stop_here(void) {}
"""

CASES = r"""
int main(void)
{
    pending[0] = 8192;
    pending[1] = 27;
    pending[2] = 1023;
    gic_irq_handler(0, 0, 0, 0);
    assert(reads == 1 && completions == 1 && eoir[0] == 8192 && lpi_calls == 1);
    assert(gic_active_iar[0] == 0 && gic_unhandled_lpis[0] == 1);
    assert(masked == 0 && gic_unhandled_count == 0);

    gic_irq_handler(0, 0, 0, 0);
    assert(reads == 3 && completions == 2 && eoir[1] == 27 && timers == 1);
    assert(gic_active_iar[0] == 0);

    for (unsigned id = 1020; id <= 1023; id++) {
        reads = completions = 0;
        pending[0] = id;
        gic_irq_handler(0, 0, 0, 0);
        assert(reads == 1 && completions == 0 && gic_active_iar[0] == 0);
    }

    reads = completions = 0;
    pending[0] = 172;
    pending[1] = 1023;
    gic_irq_handler(0, 0, 0, 0);
    assert(reads == 2 && completions == 1 && eoir[0] == 172);
    assert(masked == 172 && gic_unhandled_count == 1 && gic_last_unhandled == 172);
    assert(gic_unhandled_lpis[0] == 1 && gic_active_iar[0] == 0);

    /* An LPI with a handler is ended like any other interrupt, and the next one is taken in the same pass. */
    reads = completions = lpi_calls = 0;
    owned_lpi = 8227;
    pending[0] = 8227;
    pending[1] = 27;
    pending[2] = 1023;
    gic_irq_handler(0, 0, 0, 0);
    assert(reads == 3 && completions == 2 && eoir[0] == 8227 && eoir[1] == 27 && lpi_calls == 1);
    assert(timers == 2 && gic_unhandled_lpis[0] == 1 && gic_active_iar[0] == 0);

    /* SPI routing prefers an online cluster-0 core even when called from a cluster-1 fast core. */
    route_cpus[0].cpu_phys_id = 0x10000u; gicr_cpu_base[0] = 0x1000;
    route_cpus[1].cpu_phys_id = 0x10100u; gicr_cpu_base[1] = 0x2000;
    route_cpus[2].cpu_phys_id = 0x00500u; gicr_cpu_base[2] = 0;      /* cluster-0 but not online yet */
    route_cpus[3].cpu_phys_id = 0x00400u; gicr_cpu_base[3] = 0x3000; /* online cluster-0 core */
    route_max_cpu = 3;
    test_mpidr = 0x80010100ull;
    assert(gic_spi_default_route() == 0x00400ull);
    /* K90 layout: CPU 0 is cluster-0 0x500 and is chosen immediately. */
    route_cpus[0].cpu_phys_id = 0x00500u; gicr_cpu_base[0] = 0x1000;
    assert(gic_spi_default_route() == 0x00500ull);
    /* Fast-cores-only topology falls back to caller MPIDR affinity. */
    route_cpus[0].cpu_phys_id = 0x10000u;
    route_cpus[3].cpu_phys_id = 0x10200u;
    assert(gic_spi_default_route() == 0x010100ull);
}
"""

source = SRC.read_text()
macros = "\n".join(re.findall(r"^#define GIC_(?:SGI_\w+|INTID_\w+|IAR_TAKEN)\s+[^\n]+", source, re.M))


def function(signature):
    return source[source.index(signature):].split("\n}\n", 1)[0] + "\n}\n"


with tempfile.TemporaryDirectory() as directory:
    fixture = Path(directory) / "irq.c"
    binary = fixture.with_suffix("")
    fixture.write_text(macros + "\n" + HARNESS + function("static uint64_t\ngic_spi_default_route(") +
                       function("static void\ngic_irq_handler(") + CASES)
    subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-fsanitize=undefined",
                    str(fixture), "-o", str(binary)], check=True)
    subprocess.run([str(binary)], check=True)
print("GICv3 IRQ dispatch passed")
