#!/usr/bin/env python3
"""Run the torch service with a fake PMIC and scripted temperature and request changes."""
from pathlib import Path
import argparse
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
DRIVER = "xnu/files/bsd/dev/annibale/annibale_torch.c"


def function(source, name):
    start = source.index("\n", source.index("\n" + name + "(") + 1)
    end = source.index("\n}", start) + len("\n}")
    signature = source.rindex("\nstatic ", 0, start)
    return source[signature:end] + "\n"


MOCK = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <setjmp.h>
#include <string.h>
#ifndef __unused
#define __unused __attribute__((unused))
#endif
#define say(...) ((void)0)
typedef void *event_t;
#define THREAD_INTERRUPTIBLE 1
#define THREAD_AWAKENED 0
#define THREAD_CONTINUE_NULL NULL
typedef int wait_result_t;
#define NSEC_PER_SEC 1000000000ULL
#define makedev(a,b) (0)
#define devfs_make_node(...) ((void *)1)
#define cdevsw_add(...) 1
#define show_state(x) ((void)0)
#define thread_terminate(t) abort()
#define nanoseconds_to_absolutetime(ns,lim) (*(lim)=(ns))
static unsigned ticks, enables, writes;
static bool wrong_state;
static int temp, scenario, locked, waiting;
static jmp_buf end_of_run;
static bool lit, broken, timer_cleared, cut;
static uint8_t timer_original;
static uint32_t wanted, shown, milliamps=125, max_secs=30;
static int torch_hv_lck;
static bool fault;
static void lck_mtx_lock(int *lock) { assert(!locked); locked = 1; }
static void lck_mtx_unlock(int *lock) { assert(locked); locked = 0; }
static void thread_wakeup(event_t event) { waiting = 0; }
static void assert_wait(event_t event, int mode) { waiting = 1; }
#define current_thread() NULL
#define clear_wait(t,r) do { waiting = 0; step(); } while (0)
static uint64_t mach_absolute_time(void) { return (uint64_t)ticks * 100000000; }
static bool bring_up_locked(void) { return true; }
static bool may_light(void) { return true; }
static bool flash_get(int reg, uint8_t *data, int length) {
    memset(data, 0, length);
    return true;
}
static bool flash_put(int reg, uint8_t value) {
    assert(locked);
    writes++;
    if (reg == FLASH_EN_LED_CTRL && (value & 1)) enables++;
    return true;
}
static const char *spmi_read16(int reg, uint8_t *data, int length) {
    if (scenario == 3 && temp > 45) return "busy";
    memset(data, 0, length);
    if (reg == FLASH_INT_RT_STS) *data = fault;
    return NULL;
}
static const char *spmi_write16(int reg, uint8_t value) { assert(locked); return NULL; }
static int annibale_battery_temperature(void) { return temp; }
static void step(void);
static void wait_ms(int ms) { step(); }
static void thread_block(void *cont) { assert(waiting); waiting = 0; step(); }
"""

# The service is stepped at wait boundaries. A wakeup always releases the
# mutex before issuing the next request, just as an independent writer does.
CASES = r"""
static void step(void) {
    assert(!locked);
    ++ticks;
    if (scenario == 0) {
        wrong_state |= lit || shown != 0 || writes != 0;
    } else if (ticks == 1) {
        wrong_state |= !lit || shown != 500 || enables != 1;
        temp = scenario == 2 ? 40 : 46;
        fault = scenario == 2;
    } else if (ticks == 2 || ticks == 3) {
        wrong_state |= lit || shown != 0 || enables != 1;
        temp = 40;
        fault = false;
        if (ticks == 2) {
            request_level(750);  /* Same on request after cooling. */
        } else {
            request_level(0);
            request_level(500);
        }
    } else {
        wrong_state |= !lit || shown != 500 || enables != 2;
    }
    if (ticks == 5) longjmp(end_of_run, 1);
}

int main(int argc, char **argv) {
    scenario = atoi(argv[1]);
    temp = scenario == 0 ? 46 : 45;
    request_level(500);
    if (!setjmp(end_of_run)) serve_thread(NULL, 0);
    printf("case %d: enables=%u, writes=%u, final=%u, expected states=%s\n",
        scenario, enables, writes, shown, wrong_state ? "no" : "yes");
    return wrong_state;
}

"""


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--revision", help="git revision to compare with the working tree")
    args = parser.parse_args()
    source = (subprocess.check_output(["git", "-C", str(ROOT), "show", f"{args.revision}:{DRIVER}"], text=True)
              if args.revision else (ROOT / DRIVER).read_text())
    defines = "\n".join(re.findall(r"^#define (?:FLASH_|IRES_MA|TORCH_MAX_MA)[^\n]+", source, re.M))
    pieces = [function(source, name) for name in ("itarget_code", "battery_too_hot", "light_locked",
              "retarget_locked", "dark_locked", "watch_locked", "request_level", "serve_thread")
              if "\n" + name + "(" in source]
    if "\nrequest_level(" not in source:
        pieces.insert(0, "static void request_level(uint32_t n) { wanted=n; thread_wakeup((event_t)&wanted); }")
    with tempfile.TemporaryDirectory() as tmp:
        src = Path(tmp) / "test.c"
        exe = src.with_suffix("")
        src.write_text(defines + "\n" + MOCK + "".join(pieces) + CASES)
        subprocess.run(["cc", "-std=c11", src, "-o", exe], check=True)
        outcomes = [subprocess.run([exe, str(n)], timeout=5).returncode for n in range(4)]
        return any(outcomes)


if __name__ == "__main__":
    raise SystemExit(main())
