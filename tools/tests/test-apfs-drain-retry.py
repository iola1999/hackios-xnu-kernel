#!/usr/bin/env python3
"""Run the production APFS drain and data completion callbacks on virtual time."""
import os
from pathlib import Path
import runpy
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
FIXTURE = runpy.run_path(str(HERE / "test-apfs-flush-errors.py"))

HARNESS = r"""
#define MIN(a,b) ((a) < (b) ? (a) : (b))
#define NSEC_PER_MSEC 1000000
#define LCK_SLEEP_DEFAULT 0
#define THREAD_UNINT 0
typedef void *event_t;
typedef struct buffer *buf_t;
typedef void (*filter_fn)(buf_t, void *);
struct buffer {
    struct apfs_mount *mount;
    uint64_t blkno, count;
    filter_fn filter;
    void *arg;
    void *private;
};
#define APFS_VP_MOUNT(vp) (vp)
static struct apfs_mount *buf_vnode(buf_t bp) { return bp->mount; }
static uint64_t buf_blkno(buf_t bp) { return bp->blkno; }
static uint64_t buf_count(buf_t bp) { return bp->count; }
static void *buf_fsprivate(buf_t bp) { return bp->private; }
static void buf_setfsprivate(buf_t bp, void *v) { bp->private = v; }
static void buf_setfilter(buf_t bp, filter_fn filter, void *arg, filter_fn *old, void **old_arg) {
    if (old) *old = bp->filter;
    if (old_arg) *old_arg = bp->arg;
    bp->filter = filter;
    bp->arg = arg;
}
static struct apfs_mount *active;
static struct buffer first, second;
static bool spin, exclusive;
static unsigned releases, acquires, wakes, callbacks, sleeps;
static unsigned ro_calls;
static int sequence;
static int checked_commit(struct apfs_wtx *w) {
    assert(exclusive && !spin && active->am_w->wm_waiting == 0);
    assert(active->am_w->wm_nmap == 0 && active->am_w->wm_io == 0 && callbacks == 2);
    return apfs_wtx_commit(w);
}
#define apfs_wtx_commit checked_commit
static uint64_t mach_absolute_time(void) { return mock_now; }
static void clock_interval_to_deadline(uint32_t ms, uint32_t unit, uint64_t *deadline) {
    assert(unit == NSEC_PER_MSEC);
    *deadline = mock_now + ms; /* one virtual tick per ms */
}
static void lck_spin_lock(lck_spin_t *s) { assert(s == &active->am_w->wm_spin && !spin); spin = true; }
static void lck_spin_unlock(lck_spin_t *s) { assert(s == &active->am_w->wm_spin && spin); spin = false; }
static void apfs_unlock_exclusive(struct apfs_mount *am) {
    assert(am == active && exclusive && !spin);
    exclusive = false;
    releases++;
}
static void apfs_lock_exclusive(struct apfs_mount *am) {
    assert(am == active && !exclusive && !spin);
    exclusive = true;
    acquires++;
}
static void wakeup(caddr_t e) {
    assert(spin && (e == (caddr_t)&active->am_w->wm_io || e == (caddr_t)&active->am_w->wm_nmap));
    wakes++;
}
static void vfs_setflags(mount_t mp, int flags) {
    assert(mp == active->am_mp && flags == MNT_RDONLY);
    ro_calls++;
}
void apfs_wio_start(struct apfs_mount *am, buf_t bp);
static int lck_spin_sleep_deadline(lck_spin_t *s, int f, event_t e, int interrupt, uint64_t until) {
    assert(spin && s == &active->am_w->wm_spin && e == &active->am_w->wm_io);
    assert(f == LCK_SLEEP_DEFAULT && interrupt == THREAD_UNINT && until > mock_now);
    assert(active->am_w->wm_waiting == 1);
    sleeps++;
    spin = false;
    if (sequence == 1 && !exclusive) {
        ++mock_now;
        apfs_wio_start(active, &second);
        assert(active->am_w->wm_nmap == 0 && active->am_w->wm_io == 2);
        sequence = 2;
    } else if (sequence == 2) {
        assert(exclusive);
        mock_now += 2;
        second.filter(&second, second.arg);
        assert(active->am_w->wm_io == 1);
        first.filter(&first, first.arg);
        assert(active->am_w->wm_io == 0);
        sequence = 3;
    } else {
        mock_now = until;
    }
    spin = true;
    return 0;
}
static void device_completion(buf_t bp, void *arg) {
    assert(!spin && bp->private == NULL);
    assert(arg == (bp == &first ? (void *)&first : (void *)&second));
    callbacks++;
}
"""

TEST = r"""
int main(void) {
    struct apfs_wtx wtx = { .open = true };
    struct apfs_wmount wm = {.wm_wtx=&wtx, .wm_bs=4096, .wm_devblock=4096, .wm_base=8192,
        .wm_nmap=1, .wm_data_dirty=true};
    struct apfs_mount am = {.am_w=&wm, .am_vol={.name="fixture"}};
    active = &am;
    wm.wm_map[0].addr = 10; wm.wm_map[0].end = 12; wm.wm_map[0].left = 2;
    wm.wm_map[0].id = 42; wm.wm_map[0].off = 4096;
    first = (struct buffer){&am, 12, 4096, device_completion, &first, NULL};
    second = (struct buffer){&am, 13, 4096, device_completion, &second, NULL};
    assert(first.mount == second.mount);
    apfs_wio_start(&am, &first);
    assert(wm.wm_io == 1 && wm.wm_map[0].left == 1);
    exclusive = true;
    uint64_t started = mock_now;
    assert(apfs_wcommit_locked(&am, APFS_WHY_OTHER) == ETIMEDOUT);
    assert(mock_now - started == APFS_WDRAIN_MS && wm.wm_drain_free_ticks == APFS_WDRAIN_MS - APFS_WDRAIN_HELD_MS);
    assert(exclusive && !spin && wm.wm_waiting == 0 && releases == 1 && acquires == 1 && sleeps == 2);
    assert(wm.wm_nmap == 1 && wm.wm_map[0].addr == 10 && wm.wm_map[0].end == 12 && wm.wm_map[0].left == 1);
    assert(wm.wm_map[0].id == 42 && wm.wm_map[0].off == 4096);
    assert(wm.wm_io == 1 && wm.wm_data_dirty && wtx.open && wm.wm_errors == 1 && wm.wm_slow_drains == 1);
    assert(mock_tx_commit_calls == 0 && callbacks == 0 && ro_calls == 0);

    sequence = 1;  /* allow the missing submission after the next lock release */
    assert(apfs_wcommit_locked(&am, APFS_WHY_OTHER) == 0);
    assert(sequence == 3 && callbacks == 2 && releases == 2 && acquires == 2);
    assert(exclusive && !spin && wm.wm_waiting == 0 && wm.wm_nmap == 0 && wm.wm_io == 0);
    assert(!wm.wm_data_dirty && !wtx.open && mock_tx_commit_calls == 1 && wm.wm_commits == 1);
    assert(wakes == 3 && ro_calls == 0);
    assert(apfs_wcommit_locked(&am, APFS_WHY_OTHER) == 0 && mock_tx_commit_calls == 1);
    puts("APFS drain: timeout preserved partial map and in-flight write; late completion drained both before a single commit");
}
"""


def between(text, first, last):
    start = text.index(first)
    return text[start:text.index(last, start)]


def main():
    production = FIXTURE["VFSOPS_WRITE"].read_text()
    stubs = FIXTURE["STUBS"]
    stubs = between(stubs, "#include <assert.h>", "static lck_mtx_t apfs_pool_lock;") + "\n" + between(
        stubs, "static int mock_commit_err", "static void apfs_wtx_detach")
    stubs = stubs.replace("static uint64_t mach_absolute_time(void) { return mock_now += 5; }", "")
    stubs += "\n" + between(FIXTURE["STUBS"], "static bool apfs_wtx_dirty", "static int mock_commit_err")
    layout = between(FIXTURE["APFS_H"].read_text(), "enum apfs_wwhy {", "};") + "};\n"
    layout += between(production, "#define APFS_WMAP_MAX", "/* The writable data volume")
    functions = between(production, "bool\napfs_wdata_dirty(", "/* A file's dirty pages")
    with tempfile.TemporaryDirectory() as tmp:
        source = Path(tmp) / "test.c"
        binary = source.with_suffix("")
        source.write_text(stubs + layout + HARNESS + functions + TEST)
        subprocess.run([os.environ.get("CC", "cc"), "-std=gnu11", "-fsanitize=address,undefined",
                        "-Wall", "-Wextra", "-Werror", "-Wno-unused-variable", "-Wno-format",
                        str(source), "-o", str(binary)], check=True)
        subprocess.run([str(binary)], check=True)


if __name__ == "__main__":
    main()
