#!/usr/bin/env python3
"""Check the station worker's retry decisions at ordinary request boundaries."""
from pathlib import Path
import subprocess
import tempfile


source = (Path(__file__).resolve().parents[2] /
          "xnu/files/bsd/dev/annibale/annibale_sta.c").read_text()
start = source.index("static bool\nsta_wait_for_join_retry(")
wait = source[start:source.index("static void\nsta_runs(", start)]
start = source.index("error = ops->join(&join);")
attempts = source[start:source.index("\n\t\t\tlck_mtx_lock(&sta_lock);", start)]

fixture = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

typedef const void *event_t;
enum { NSEC_PER_MSEC = 1000000, LCK_SLEEP_DEFAULT = 0, THREAD_UNINT = 0 };
struct annibale_sta_ops { int (*join)(int *); };
static const struct annibale_sta_ops *sta_ops;
static int sta_lock;
static bool asked_leave, asked_power;
static unsigned calls, wakes, succeed_at;
static uint64_t now;
enum action { timeout, leave, power, detach, unrelated };
static enum action on_wake;

static void lck_mtx_lock(int *lock) { assert(!*lock); *lock = 1; }
static void lck_mtx_unlock(int *lock) { assert(*lock); *lock = 0; }
static uint64_t mach_absolute_time(void) { assert(sta_lock); return now; }
static void clock_interval_to_deadline(unsigned ms, unsigned scale, uint64_t *end) {
    assert(ms == 350 && scale == NSEC_PER_MSEC);
    *end = now + ms;
}
static void lck_mtx_sleep_deadline(int *lock, int mode, event_t event, int how, uint64_t end) {
    assert(*lock && !mode && !how && event == &sta_ops && end > now);
    wakes++;
    switch (on_wake) {
    case leave: asked_leave = true; break;
    case power: asked_power = true; break;
    case detach: sta_ops = NULL; break;
    case unrelated: now++; on_wake = timeout; break;
    case timeout: now = end; break;
    }
}
static int associate(int *join) {
    assert(!sta_lock && *join == 1);
    return ++calls == succeed_at ? 0 : 1;
}
""" + wait + """
static void run(enum action action, unsigned success, bool pending,
                unsigned want_calls, unsigned want_wakes, uint64_t want_time) {
    const struct annibale_sta_ops station = { associate };
    const struct annibale_sta_ops *ops = sta_ops = &station;
    int join = 1, error;
    asked_leave = pending;
    asked_power = false;
    now = calls = wakes = 0;
    succeed_at = success;
    on_wake = action;
""" + attempts + """
    assert(!sta_lock && calls == want_calls && wakes == want_wakes && now == want_time);
}
int main(void) {
    run(timeout, 1, false, 1, 0, 0);
    run(timeout, 2, false, 2, 1, 350);
    run(timeout, 0, false, 3, 2, 700);
    run(timeout, 0, true, 1, 0, 0);
    run(leave, 0, false, 1, 1, 0);
    run(power, 0, false, 1, 1, 0);
    run(detach, 0, false, 1, 1, 0);
    run(unrelated, 2, false, 2, 2, 350);
}
"""

with tempfile.TemporaryDirectory() as directory:
    binary = Path(directory) / "join_retry"
    binary.with_suffix(".c").write_text(fixture)
    subprocess.run(["clang", "-std=c11", "-Wall", "-Wextra", "-Werror",
                    str(binary.with_suffix(".c")), "-o", str(binary)], check=True)
    subprocess.run([str(binary)], check=True)
print("station join: 8 retry and cancellation cases passed")
