#!/usr/bin/env python3
from pathlib import Path
import subprocess
import tempfile


ROOT = Path(__file__).resolve().parents[2]
source = (ROOT / "xnu/files/bsd/dev/annibale/annibale_sta.c").read_text()


def section(start, end):
    offset = source.index(start)
    return source[offset:source.index(end, offset)]


test = r'''
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>

typedef const void *event_t;
struct annibale_sta_scan { int tag; };
struct annibale_sta_ops {
    int (*scan)(const struct annibale_sta_scan *);
    void (*heard)(void (*)(void), void *);
};
enum { ANNIBALE_STA_SCAN_DONE };
static const struct annibale_sta_ops *sta_ops;
static bool sta_on = true;
static int sta_lock;
static unsigned heard_count, wakeups, completions;
static int completed_tags[9];

static void lck_mtx_lock(int *lock) { assert(*lock == 0); *lock = 1; }
static void lck_mtx_unlock(int *lock) { assert(*lock == 1); *lock = 0; }
static void thread_wakeup(event_t ev) { assert(ev == &sta_ops && sta_lock == 0); wakeups++; }
static int scan_stub(const struct annibale_sta_scan *scan) { return scan->tag; }
static void heard_one(void) { }
static void heard_stub(void (*callback)(void), void *context) { assert(callback == heard_one && context == NULL); }
static void annibale_apple80211_event(int event, int status) {
    assert(event == ANNIBALE_STA_SCAN_DONE && completions < 9);
    completed_tags[completions++] = status;
}
''' + section("#define ASKED_SCANS_MOST", "static struct annibale_sta_join asked_join_what") + \
    section("int\nannibale_sta_ask_scan(", "int\nannibale_sta_ask_join_standing(") + r'''
static void run_next_scan(void) {
    const struct annibale_sta_ops *ops = sta_ops;
    struct annibale_sta_scan scan;
    int error;

    assert(asked_scans_count != 0);
    lck_mtx_lock(&sta_lock);
''' + section("\t\t\tscan = asked_scans[asked_scans_head];", "\n\t\t}") + r'''
    lck_mtx_unlock(&sta_lock);
''' + section("\t\t\terror = ops->scan(&scan);", "\n\t\t}") + r'''
}

int main(void) {
    const struct annibale_sta_ops ops = { scan_stub, heard_stub };
    sta_ops = &ops;
    for (int tag = 1; tag <= ASKED_SCANS_MOST; tag++) {
        const struct annibale_sta_scan request = { tag };
        assert(annibale_sta_ask_scan(&request) == 0);
    }
    const struct annibale_sta_scan extra = { ASKED_SCANS_MOST + 1 };
    int result = annibale_sta_ask_scan(&extra);
    run_next_scan();
    fprintf(stderr, "Full queue response %d, first scan completion %d\n", result, completed_tags[0]);
    assert(completed_tags[0] == 1);
    assert(result == EBUSY && wakeups == ASKED_SCANS_MOST);
    assert(annibale_sta_ask_scan(&extra) == 0);
    while (asked_scans_count != 0) {
        run_next_scan();
    }
    assert(completions == ASKED_SCANS_MOST + 1);
    for (unsigned index = 0; index < completions; index++) {
        assert(completed_tags[index] == (int)index + 1);
    }
    return 0;
}
'''

with tempfile.TemporaryDirectory() as directory:
    path = Path(directory) / "scan_queue"
    path.with_suffix(".c").write_text(test)
    subprocess.run(["clang", "-Wall", "-Wextra", "-Werror", str(path.with_suffix(".c")), "-o", str(path)], check=True)
    subprocess.run([str(path)], check=True)
