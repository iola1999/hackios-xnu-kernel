#!/usr/bin/env python3
"""Exercise the battery power capture sysctls with simulated gauge and DSP samples."""
from pathlib import Path
import os
import subprocess
import tempfile


SOURCE = Path(__file__).resolve().parents[2] / "xnu/files/bsd/dev/annibale"
FIXTURE = r"""
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef __unused
#define __unused __attribute__((unused))
#endif
#define LCK_MTX_DECLARE(a, b) unsigned a
#define SYSCTL_PROC(...)
#define os_atomic_load(p, o) (*(p))
#define os_atomic_store(p, v, o) (*(p) = (v))
#define Z_WAITOK 0
#define kalloc_data(n, f) malloc(n)
#define kfree_data(p, n) free(p)
#define scnprintf snprintf
#define NSEC_PER_MSEC 1000000
#define SYSCTL_OUT(r, p, n) (assert((n) <= sizeof((r)->text)), memcpy((r)->text, p, n), 0)

struct sysctl_oid;
struct sysctl_req { int write, value; char text[16384]; };
static int sysctl_io_number(struct sysctl_req *r, int value, size_t n, int *out, int *changed)
{
    (void)value;
    assert(n == sizeof(int));
    *changed = r->write;
    if (*changed)
        *out = r->value;
    return 0;
}

typedef unsigned long clock_sec_t;
typedef unsigned clock_usec_t;
static uint64_t now;
static uint64_t mach_absolute_time(void) { return now; }
static void absolutetime_to_nanoseconds(uint64_t t, uint64_t *ns) { *ns = t; }
static void clock_get_calendar_microtime(clock_sec_t *s, clock_usec_t *us) { *s = 123456; *us = 789000; }
static void lck_mtx_lock(unsigned *lock) { assert((*lock)++ == 0); }
static void lck_mtx_unlock(unsigned *lock) { assert((*lock)-- == 1); }
enum { MCA_VBUS, MCA_IBUS };
struct mca_answer { int32_t value; uint32_t result; uint64_t at; };
static struct { struct mca_answer mca[2]; } pmic_glink_state;
static unsigned pmic_glink_lock;
struct annibale_battery_state {
    int32_t voltage_uv, current_ua, temperature_hundredths, percent_hundredths, external, status;
};
#include "annibale_battery_power.inc"

static int capture(int value)
{
    struct sysctl_req r = { .write = 1, .value = value };
    return battery_power_capture_sysctl(NULL, NULL, 0, &r);
}

int main(void)
{
    struct annibale_battery_state s = {
        .voltage_uv = 4431000, .current_ua = -110000, .temperature_hundredths = 4215,
        .percent_hundredths = 10000, .external = 1, .status = 4,
    };
    struct sysctl_req r = {0};
    now = 3000000;
    assert(capture(-1) == EINVAL && battery_power_capture == 0);
    assert(capture(1) == 0);
    battery_power_sample(now - 1, 100, &s);
    assert(battery_power.count == 0);
    uint64_t asked = now + 2000000;
    now = asked + 1000000;
    pmic_glink_state.mca[MCA_VBUS] = (struct mca_answer){5000000, 0, now};
    pmic_glink_state.mca[MCA_IBUS] = (struct mca_answer){710000, 0, asked - 1};
    battery_power_sample(asked, 100, &s);
    pmic_glink_state.mca[MCA_IBUS].at = now;
    battery_power_sample(asked, 100, &s);
    assert(capture(0) == 0);
    battery_power_sample(asked, 100, &s);
    assert(battery_power_report_sysctl(NULL, NULL, 0, &r) == 0);
    assert(strstr(r.text, "active=0 rows=2 limit=96\n"));
    assert(strstr(r.text, "\n6 123456789 0 0 4431000 -110000 4215 100 100 1 4\n"));
    assert(strstr(r.text, "\n6 123456789 5000000 710000 4431000 -110000 4215 100 100 1 4\n"));
    assert(capture(1) == 0 && battery_power.count == 0);
    for (unsigned i = 0; i < POWER_SAMPLE_COUNT + 1; i++)
        battery_power_sample(now, 100, &s);
    assert(battery_power.count == POWER_SAMPLE_COUNT && battery_power_capture == 0);
}
"""

with tempfile.TemporaryDirectory(prefix="annibale-power-") as directory:
    base = Path(directory)
    fixture, binary = base / "power.c", base / "power"
    fixture.write_text(FIXTURE)
    subprocess.run([os.environ.get("CC", "clang"), "-std=c11", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=address,undefined", "-I", str(SOURCE), str(fixture), "-o", str(binary)],
                   check=True)
    subprocess.run([str(binary)], check=True)
print("In-memory battery power capture: fresh pairs, invalid samples, stop and capacity passed")
