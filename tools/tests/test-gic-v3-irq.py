#!/usr/bin/env python3
"""Replay acknowledged GICv3 INTIDs, and lines that never go quiet, through the production IRQ handler."""
from pathlib import Path
import re
import subprocess
import tempfile

SRC = Path(__file__).resolve().parents[2] / "xnu/files/osfmk/arm64/gic_v3_irq.c"

HARNESS = r"""
#include <assert.h>
#include <stdbool.h>
#include <setjmp.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#ifndef __unused
#define __unused __attribute__((unused))
#endif
#define TRUE true
#define ISB_SY 0
#define __builtin_arm_isb(...) ((void)0)
#define __builtin_arm_rsr64(reg) read_register(reg)
#define __builtin_arm_wsr64(reg, value) write_eoir(value)
#define os_atomic_inc(ptr, order) (++*(ptr))
#define os_atomic_dec(ptr, order) (--*(ptr))
#define os_atomic_load(ptr, order) (*(ptr))
#define os_atomic_store(ptr, value, order) ((void)(*(ptr) = (value)))
#define MAX_CPUS 8

typedef struct { uint32_t cpu_phys_id; } cpu_data_t;
static cpu_data_t route_cpus[MAX_CPUS];
static uintptr_t gicr_cpu_base[MAX_CPUS];
static int route_max_cpu = 5;
static uint64_t test_mpidr = 0x80010100ull;

static int ml_get_max_cpu_number(void) { return route_max_cpu; }
static cpu_data_t *cpu_datap(int cpu) { return (cpu >= 0 && cpu <= route_max_cpu) ? &route_cpus[cpu] : NULL; }

static uint64_t gic_active_iar[MAX_CPUS], gic_unhandled_count, gic_unhandled_lpis[MAX_CPUS];
static uint32_t gic_last_unhandled, gic_storms, gic_pass_most[MAX_CPUS], masked, owned_lpi;
static uint64_t pending[3], eoir[3];
static unsigned reads, completions, timers, lpi_calls;
static struct { int cpu_decrementer; } cpu_data;
#define getCpuDatap() (&cpu_data)

/* The controller of the storm cases: level lines held high, one interrupt every `step` ticks of CNTVCT_EL0. */
#define FREQUENCY 19200000ull
static bool controller;
static uint64_t now, step = 1;
static bool line_high[1020], line_enabled[1020];
static uint32_t lines[2];                   /* the ones a case uses; 0: none */
static uint32_t in_call, call_most;         /* how many arrive before the handler reads 1023; the hypervisor's case is 1 */
static uint32_t stuck;                      /* an interrupt that has no mask: the timer, or an LPI */

static uint64_t next_interrupt(void)
{
    now += step;
    if (call_most != 0 && in_call == call_most) {
        return 1023;
    }
    in_call++;
    if (stuck != 0) {
        return stuck;
    }
    for (unsigned i = 0; i < 2; i++) {
        if (line_high[lines[i]] && line_enabled[lines[i]]) {
            return lines[i];
        }
    }
    return 1023;
}

static uint64_t read_iar(void)
{
    if (controller) {
        return next_interrupt();
    }
    assert(reads < sizeof(pending) / sizeof(*pending));
    return pending[reads++];
}

static uint64_t read_register(const char *name)
{
    if (strcmp(name, "MPIDR_EL1") == 0) {
        return test_mpidr;
    }
    if (strcmp(name, "CNTVCT_EL0") == 0) {
        return now;
    }
    if (strcmp(name, "CNTFRQ_EL0") == 0) {
        return FREQUENCY;
    }
    assert(strcmp(name, "ICC_IAR1_EL1") == 0);
    return read_iar();
}

static void write_eoir(uint64_t value)
{
    if (controller) {
        assert(gic_active_iar[0] == (value | GIC_IAR_TAKEN));
        return;
    }
    assert(completions < sizeof(eoir) / sizeof(*eoir));
    assert(gic_active_iar[0] == (value | GIC_IAR_TAKEN));
    eoir[completions++] = value;
}

static int cpu_number(void) { return 0; }
static void gic_prof_sample(int cpu) { assert(cpu == 0); }
static void rtclock_intr(bool intr) { assert(intr); timers++; }
static void gic_mask(uint32_t intid) { assert(intid < 1020); masked = intid; line_enabled[intid] = false; }
static bool mask_works = true;
static void gic_v3_spi_mask(uint32_t intid) { masked = intid; line_enabled[intid] = !mask_works; }
static char logged[4096];
static void loader_log_line(const char *line) { strlcat(logged, line, sizeof(logged)); }
static char panicked[256];
static jmp_buf panic_return;
__attribute__((noreturn, format(printf, 1, 2)))
static void panic(const char *format, ...)
{
    va_list args;

    va_start(args, format);
    vsnprintf(panicked, sizeof(panicked), format, args);
    va_end(args);
    longjmp(panic_return, 1);
}
static bool gic_lpi_handle(uint32_t intid, int cpu)
{
    assert(intid >= 8192 && cpu == 0 && gic_active_iar[0] == (intid | GIC_IAR_TAKEN));
    lpi_calls++;
    return intid == owned_lpi;
}
static void gic_count_signal(int cpu) { assert(cpu == 0); }
static void cpu_signal_handler(void) {}
static void psci_smp_stop_here(void) {}
"""

CASES = r"""
static uint32_t handled;
static uint64_t quiet_after;                /* the handler lowers its line at this count; 0: never */

static void
driver(void *context, uint32_t intid)
{
    assert(context == &handled);
    if (++handled == quiet_after) {
        line_high[intid] = false;
    }
}

static struct gic_spi *
attach(unsigned slot, uint32_t intid)
{
    gic_spi[slot] = (struct gic_spi){ .intid = intid, .handler = driver, .context = &handled, .last_cpu = -1 };
    lines[lines[0] != 0] = intid;
    line_enabled[intid] = line_high[intid] = true;
    return &gic_spi[slot];
}

static void
start(uint64_t ticks, uint32_t most)
{
    memset(gic_spi, 0, sizeof(gic_spi));
    memset(line_high, 0, sizeof(line_high));
    memset(line_enabled, 0, sizeof(line_enabled));
    memset(lines, 0, sizeof(lines));
    controller = mask_works = true;
    step = ticks;
    call_most = most;
    handled = gic_storms = gic_pass_most[0] = masked = stuck = 0;
    quiet_after = 0;
    logged[0] = panicked[0] = 0;
}

static void
call(void)
{
    in_call = 0;
    gic_irq_handler(0, 0, 0, 0);
}

/* The last interrupt was not ended with a mark left behind, or the next kernel on this core hears nothing. */
static void
call_panics(void)
{
    if (setjmp(panic_return) == 0) {
        call();
        assert(!"no panic");
    }
    assert(gic_active_iar[0] == 0);
}

static void
storms(void)
{
    const uint64_t window = FREQUENCY * GIC_STORM_WINDOW_MS / 1000;
    struct gic_spi *spi, *other;

    /* A line nobody lowers, 1 us an interrupt: masked at the limit, logged with its number, and the call ends. */
    start(FREQUENCY / 1000000, 0);
    spi = attach(3, 297);
    call();
    assert(handled == GIC_STORM_SPI && masked == 297 && !line_enabled[297] && spi->storms == 1 && gic_storms == 1);
    assert(spi->count == GIC_STORM_SPI && spi->window_most == GIC_STORM_SPI && spi->in_window == 0 && spi->busy == 0);
    assert(gic_pass_most[0] == GIC_STORM_SPI && strstr(logged, "INTID 297 ") != NULL);
    /* its driver unmasks it, and it storms again: masked again, and the log stops growing at some point */
    for (unsigned i = 0; i < 2 * GIC_STORM_LOGGED; i++) {
        line_enabled[297] = true;
        call();
    }
    assert(spi->storms == 1 + 2 * GIC_STORM_LOGGED);
    unsigned said = 0;
    for (const char *at = logged; (at = strchr(at, '\n')) != NULL; at++) {
        said++;
    }
    assert(said == GIC_STORM_LOGGED);

    /* Under a hypervisor each may take a call of its own. */
    start(FREQUENCY / 1000000, 1);
    spi = attach(0, 336);
    for (unsigned i = 0; i < GIC_STORM_SPI; i++) {
        assert(line_enabled[336]);
        call();
    }
    assert(!line_enabled[336] && spi->storms == 1 && gic_pass_most[0] == 1);

    /* Two at once: one after the other, and the second is not blamed for the first. */
    start(FREQUENCY / 1000000, 0);
    spi = attach(0, 261);
    other = attach(1, 493);
    call();
    assert(spi->storms == 1 && other->storms == 1 && gic_storms == 2 && handled == 2 * GIC_STORM_SPI);

    /* A burst just below the limit, then quiet. */
    start(FREQUENCY / 1000000, 0);
    spi = attach(0, 297);
    quiet_after = GIC_STORM_SPI - 1;
    call();
    assert(line_enabled[297] && spi->storms == 0 && logged[0] == 0 && spi->window_most == GIC_STORM_SPI - 1);

    /* Busy for ten seconds at a rate below the limit's: never masked. */
    start(window / GIC_STORM_SPI + 1, 1);
    spi = attach(0, 297);
    for (uint64_t end = now + 10 * FREQUENCY; now < end;) {
        call();
        assert(line_enabled[297]);
        now -= step;                        /* (the read of 1023) */
    }
    assert(spi->storms == 0 && spi->window_most > GIC_STORM_SPI / 2);

    /* What has no mask, or whose mask does nothing, or comes too slowly for the window: a panic with its number. */
    start(1, 0);
    stuck = GIC_INTID_VTIMER;
    call_panics();
    assert(strstr(panicked, "INTID 27;") != NULL);
    start(1, 0);
    owned_lpi = stuck = 8227;
    call_panics();
    assert(strstr(panicked, "INTID 8227;") != NULL);
    start(FREQUENCY / 1000000, 0);
    spi = attach(0, 297);
    mask_works = false;
    call_panics();
    assert(strstr(panicked, "INTID 297;") != NULL && spi->storms == GIC_STORM_PASS / GIC_STORM_SPI);
    start(FREQUENCY / 50000, 0);
    spi = attach(0, 464);
    call_panics();
    assert(strstr(panicked, "INTID 464;") != NULL && spi->storms == 0);
    controller = false;
}

int main(void)
{
    storms();
    gic_pass_most[0] = 0;
    reads = completions = lpi_calls = timers = 0;
    owned_lpi = masked = 0;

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
macros = "\n".join(re.findall(r"^#define GIC_(?:SGI_\w+|INTID_\w+|IAR_TAKEN|SPI_MOST|STORM_\w+)\s+[^\n]+", source, re.M))
spi_table = source[source.index("struct gic_spi {"):source.index("static decl_simple_lock_data(, gic_spi_lock);")]


def function(signature):
    return source[source.index(signature):].split("\n}\n", 1)[0] + "\n}\n"


with tempfile.TemporaryDirectory() as directory:
    fixture = Path(directory) / "irq.c"
    binary = fixture.with_suffix("")
    fixture.write_text(macros + "\n" + HARNESS + spi_table + function("static void\ngic_spi_storm(") +
                       function("static bool\ngic_spi_handle(") + function("static uint64_t\ngic_spi_default_route(") +
                       function("static void\ngic_irq_handler(") + CASES)
    subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-fsanitize=undefined",
                    str(fixture), "-o", str(binary)], check=True)
    subprocess.run([str(binary)], check=True, timeout=60)
print("GICv3 IRQ dispatch and storm protection passed")
