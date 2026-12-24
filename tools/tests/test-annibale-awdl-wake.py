#!/usr/bin/env python3
"""Check annibale_sta_awdl_wake(): output on awdl0 starts a discovery dwell only while AWDL is requested.

awdl_start() calls the wake for every packet queued on awdl0. With no service registered
(AnnibaleAWDLRequested() false) the wake must neither take sta_lock nor ask for a dwell; with services it asks for
one 2437 MHz dwell as before, and a pending station request still wins. AnnibaleAWDLRequested() takes net_tx_lock,
which must not nest with sta_lock.
"""
from pathlib import Path
import subprocess
import tempfile

source = (Path(__file__).resolve().parents[2] / "xnu/files/bsd/dev/annibale/annibale_sta.c").read_text()
start = source.index("void\nannibale_sta_awdl_wake(void)\n")
wake = source[start:source.index("\n}\n", start) + 3]

fixture = r"""
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>

typedef const void *event_t;
struct annibale_sta_ops { int (*awdl_listen)(unsigned); };
static int listen(unsigned frequency) { (void)frequency; return 0; }
static const struct annibale_sta_ops station = { listen };
static const struct annibale_sta_ops *sta_ops = &station;
static int sta_lock, net_tx_lock;
static unsigned sta_locks, wakeups, asked_awdl;
static bool sta_on = true, requested, asked_power, asked_join, asked_leave;
static int pending_loss;

static void lck_mtx_lock(int *lock) { assert(!*lock && !net_tx_lock); *lock = 1; sta_locks++; }
static void lck_mtx_unlock(int *lock) { assert(*lock); *lock = 0; }
static void thread_wakeup(event_t event) { assert(event == &sta_ops && sta_lock); wakeups++; }
static bool AnnibaleAWDLRequested(void) {
    assert(!sta_lock);
    net_tx_lock = 1;
    bool active = requested;
    net_tx_lock = 0;
    return active;
}
""" + wake + r"""
int main(void) {
    /* no service registered: nothing is asked for and the station lock is not touched */
    for (int i = 0; i < 100; i++) annibale_sta_awdl_wake();
    assert(!asked_awdl && !wakeups && !sta_locks);
    /* services registered: one dwell on the first social channel, coalesced */
    requested = true;
    annibale_sta_awdl_wake();
    annibale_sta_awdl_wake();
    assert(asked_awdl == 2437 && wakeups == 1);
    /* a join waiting keeps priority */
    asked_awdl = 0;
    asked_join = true;
    annibale_sta_awdl_wake();
    assert(!asked_awdl && wakeups == 1);
    /* radio off */
    asked_join = false;
    sta_on = false;
    annibale_sta_awdl_wake();
    assert(!asked_awdl && wakeups == 1 && !sta_lock && !net_tx_lock);
    return 0;
}
"""

with tempfile.TemporaryDirectory(prefix="awdl-wake-") as directory:
    c, exe = Path(directory) / "wake.c", Path(directory) / "wake"
    c.write_text(fixture)
    subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined", str(c), "-o",
                    str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
print("AWDL wake: no dwell without services, one coalesced dwell with them, lock order: PASS")
