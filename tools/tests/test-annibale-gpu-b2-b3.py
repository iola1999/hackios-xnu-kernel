#!/usr/bin/env python3
"""Host ASan+UBSan tests for B2 (multi-slot deferred BO release + IOSurface RAW ordering)
and B3 (10 s hang timeout, selective recovery replay, 3-strike PID disable with compositor exemption,
and HFI 150 isolated slot reclaim)."""
from pathlib import Path
import runpy
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
DEV = ROOT / "xnu/files/bsd/dev/adreno8"
IOKIT = ROOT / "xnu/files/iokit/Kernel"

B2_CASES = r'''
static unsigned b2_waits;
static bool b2_surface_hook(uint32_t f) { return f != ((2u << 27) | 12u) || b2_waits++ >= 2; }
static bool b2_both_pending(uint32_t f) { return f != ((2u << 27) | 10u) && f != ((3u << 27) | 20u); }
static bool b2_slot3_only(uint32_t f) { return f != ((3u << 27) | 20u); }

static void test_multislot_deferred_release() {
    reset(); a830 = true; adreno8_gpu8_preempt = true;
    auto c = client(); c.fPid = 310;
    c.fQueues[0] = {1u, 1u, 2};
    c.fQueues[1] = {2u, 1u, 3};
    auto *b = allocate(c, PAGE_SIZE); auto *m = b->memory;
    slot_last[2] = (2u << 27) | 10u;
    slot_last[3] = (3u << 27) | 20u;
    done_hook = b2_both_pending;
    c.freeBuffer(b);
    assert(c.fLeftCount == 1 && !m->freed && unmap_calls == 0);
    assert(c.fLeft[0].fences[0] == ((2u << 27) | 10u));
    assert(c.fLeft[0].fences[1] == ((3u << 27) | 20u));
    assert(c.fLeft[0].fences[2] == 0);
    /* Slot 2 retires, slot 3 still running: reap clears fences[0] but retains BO until slot 3 finishes. */
    done_hook = b2_slot3_only;
    c.reap();
    assert(c.fLeftCount == 1 && !m->freed && unmap_calls == 0);
    assert(c.fLeft[0].fences[0] == 0 && c.fLeft[0].fences[1] == ((3u << 27) | 20u));
    /* Slot 3 retires: reap unmaps and releases BO. */
    done_hook = nullptr; fence_done = true;
    c.reap();
    assert(c.fLeftCount == 0 && m->freed && unmap_calls == 1);
    c.clientClose(); c.free();
}

static void test_surface_cross_slot_raw_and_flags() {
    reset(); a830 = true; adreno8_gpu8_preempt = true;
    auto c = client(); c.fPid = 10;
    c.fQueues[0] = {1u, 0u, 0}; /* compositor slot 0 */
    c.fQueues[1] = {2u, 1u, 2}; /* app slot 2 */
    auto *root = new IOBufferMemoryDescriptor(2 * PAGE_SIZE);
    MiniIOSurface s{}; s.memory = root; s.kbase = root->bytes; s.kpixels = root->bytes + PAGE_SIZE;
    s.info.allocSize = PAGE_SIZE; surface_lookup = &s;
    annibale_surface sreq{}; struct gpu_io_stat io{};
    assert(c.surfaceBuffer(&sreq, &io) == kIOReturnSuccess);

    /* App on slot 2 wrote surface; compositor on slot 0 reads with MSM_SUBMIT_BO_READ. */
    s.drawn = (2u << 27) | 12u;
    msm_gem_submit_bo sbo{MSM_SUBMIT_BO_READ, sreq.handle, 0};
    msm_gem_submit_cmd scmd{MSM_SUBMIT_CMD_BUF, 0, 0, 4, 0, 0, 0};
    msm_gem_submit sub{}; sub.flags = MSM_PIPE_3D0; sub.nr_bos = 1; sub.nr_cmds = 1; sub.queueid = 1u;
    sub.bos = reinterpret_cast<uint64_t>(&sbo); sub.cmds = reinterpret_cast<uint64_t>(&scmd);
    submit_answer = 5u; b2_waits = 0; done_hook = b2_surface_hook;
    assert(c.submit(&sub, &io) == kIOReturnSuccess);
    assert(b2_waits >= 3);                   /* waited for slot 2 writer before slot 0 submit */
    assert(s.drawn == ((2u << 27) | 12u));   /* READ-only did not overwrite last writer fence */

    /* Same-slot submission does NOT wait on its own slot's drawn fence. */
    sub.queueid = 2u; submit_answer = (2u << 27) | 13u; b2_waits = 0;
    assert(c.submit(&sub, &io) == kIOReturnSuccess);
    assert(b2_waits == 0);

    /* MSM_SUBMIT_NO_IMPLICIT skips cross-slot surface wait. */
    sub.queueid = 1u; sub.flags = MSM_PIPE_3D0 | MSM_SUBMIT_NO_IMPLICIT;
    submit_answer = 6u; b2_waits = 0;
    assert(c.submit(&sub, &io) == kIOReturnSuccess);
    assert(b2_waits == 0);

    /* WRITE flag (and legacy flags==0) updates surface->drawn and surface->drawnSince. */
    done_hook = nullptr; fence_done = true; sub.flags = MSM_PIPE_3D0; now = 500000;
    retired_now = 6u; slot_last[0] = 6u;
    sbo.flags = MSM_SUBMIT_BO_READ | MSM_SUBMIT_BO_WRITE; submit_answer = 7u;
    assert(c.submit(&sub, &io) == kIOReturnSuccess && s.drawn == 7u && s.drawnSince == 500000);
    /* While slot 0 is still busy (retired 6 < last 7), drawnSince stays at burst start 500000. */
    slot_last[0] = 7u; now = 550000; sbo.flags = 0; submit_answer = 8u;
    assert(c.submit(&sub, &io) == kIOReturnSuccess && s.drawn == 8u && s.drawnSince == 500000);
    /* Once slot 0 drains (retired == last == 8), the next burst starts at 600000. */
    slot_last[0] = 8u; retired_now = 8u; now = 600000; submit_answer = 9u;
    assert(c.submit(&sub, &io) == kIOReturnSuccess && s.drawn == 9u && s.drawnSince == 600000);

    s.drawn = 0; c.clientClose(); MiniIOSurfaceDrop(&s); assert(root->freed); c.free();
}

static void test_disabled_pid_and_sibling_close() {
    reset(); a830 = true; adreno8_gpu8_preempt = true;
    auto c = client(); auto sib = client();
    c.fPid = 310; sib.fPid = 310;
    IOLockLock(gGPULock); c.enlist(true); sib.enlist(true); IOLockUnlock(gGPULock);
    auto *b = allocate(c, PAGE_SIZE);
    msm_gem_submit_bo sbo{0, 1u, 0}; msm_gem_submit_cmd scmd{MSM_SUBMIT_CMD_BUF, 0, 0, 4, 0, 0, 0};
    msm_gem_submit sub{}; sub.flags = MSM_PIPE_3D0; sub.nr_bos = 1; sub.nr_cmds = 1;
    sub.bos = reinterpret_cast<uint64_t>(&sbo); sub.cmds = reinterpret_cast<uint64_t>(&scmd);
    struct gpu_io_stat io{};

    disabled_pid = 310;
    assert(c.submit(&sub, &io) == kIOReturnNotPermitted && submit_calls == 0);
    sib.clientClose(); sib.free();
    assert(forget_pid_calls == 0 && disabled_pid == 310);
    c.clientClose(); c.free();
    assert(forget_pid_calls == 1 && last_forgot_pid == 310 && disabled_pid == 0);
    (void)b;
}

int main() {
    test_multislot_deferred_release();
    test_surface_cross_slot_raw_and_flags();
    test_disabled_pid_and_sibling_close();
    puts("B2 multi-slot deferred BO release, IOSurface RAW ordering & PID disable: PASS");
}
'''

B3_HARNESS = r'''
#include <assert.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uintptr_t vm_offset_t;
typedef size_t vm_size_t;

#define _DEV_ADRENO8_PRIVATE_H
#include "adreno8_wire_private.h"
#include "adreno8_bo_private.h"
#include "adreno8_memory_private.h"
#include "adreno8_hwsched_private.h"
#include "adreno8_context_private.h"

struct adreno8_block { const char *name; uint32_t phys, size; vm_offset_t base; };
struct adreno8_space_table { vm_offset_t table; uint64_t phys; uint32_t index; unsigned level; };
struct adreno8_gpu_space {
    const char *name; uint32_t context;
    struct adreno8_space_table tables[4]; unsigned table_count;
    uint16_t leaf_slot[2048]; unsigned secure_tables; bool is_on;
};

#define GMU_HOST2GMU_SET 0
#define NSEC_PER_SEC     1000000000ull
static struct adreno8_block adreno8_gmu;
struct adreno8_gpu_space adreno8_gpu_space;
static bool adreno8_gpu8_preempt = true, adreno8_reset_required;
static uint32_t adreno8_inflight = 4;
static uint64_t g_now_ns;
static int g_self_pid = 10;
static bool g_gpu_ready = true, g_hwsched_ready = true, g_mem_ready = true, g_faulted = false, g_hfi_ok = true;
static uint32_t g_gmu_regs[8];
static unsigned g_hfi_unreg_count, g_hfi_reg_count, g_doorbells;
static uint32_t g_last_unreg_ctx;

static int adreno8_say(const char *fmt, ...) { (void)fmt; return 0; }
#define printf adreno8_say
static void adreno8_settle(void) {}
static uint64_t mach_absolute_time(void) { return g_now_ns; }
static void absolutetime_to_nanoseconds(uint64_t v, uint64_t *out) { *out = v; }
static void adreno8_sleep_us(uint32_t us) { g_now_ns += (uint64_t)us * 1000ull; }
static int proc_selfpid(void) { return g_self_pid; }
static void proc_name(int pid, char *buf, int size) {
    snprintf(buf, (size_t)size, "%s", pid == 10 ? "backboardd" : "badapp");
}
static uint32_t adreno8_rd(vm_offset_t addr) { return *(const uint32_t *)addr; }
static void adreno8_wr(vm_offset_t addr, uint32_t val) {
    if (addr == adreno8_gmu.base + GMU_HOST2GMU_SET) { g_doorbells++; return; }
    *(uint32_t *)addr = val;
}
static bool adreno8_unit_wake(void) { return true; }
bool adreno8_gpu_commands_ready(void) { return g_gpu_ready; }
bool adreno8_hwsched_ready(void) { return g_hwsched_ready; }
bool adreno8_gpu_memory_ready(void) { return g_mem_ready; }
bool adreno8_gpu_faulted(void) { return g_faulted; }
bool adreno8_gpu_wait_idle(const char *w) { (void)w; return true; }
void adreno8_gpu_hang_dump(void) {}
void adreno8_hwsched_memory_failed(void) {}
bool adreno8_hfi_poll(void) { return g_hfi_ok; }
bool adreno8_hfi_send(uint32_t id, const uint32_t *payload, uint32_t words, const char *what) {
    (void)words; (void)what;
    if (id == 128) g_hfi_reg_count++;
    if (id == 129) { g_hfi_unreg_count++; g_last_unreg_ctx = payload[0]; }
    return g_hfi_ok;
}
static struct adreno8_memory g_mem_pool[64];
static unsigned g_mem_used;
static struct adreno8_memory *alloc_mem(const char *name, uint32_t size, uint32_t base_addr, bool gmu) {
    assert(g_mem_used < 64);
    struct adreno8_memory *m = &g_mem_pool[g_mem_used++];
    void *p = calloc(1, size);
    assert(p != NULL);
    m->name = name; m->memory = (vm_offset_t)p; m->size = size;
    if (gmu) m->gmu_address = base_addr + g_mem_used * 0x10000u;
    else m->gpu_address = base_addr + g_mem_used * 0x10000u;
    return m;
}
struct adreno8_memory *adreno8_gmu_alloc(const char *n, uint32_t sz, uint32_t al, uint32_t p) {
    (void)al; (void)p; return alloc_mem(n, sz, 0x60000000u, true);
}
struct adreno8_memory *adreno8_gpu_alloc(const char *n, uint32_t sz, uint32_t al, uint32_t p) {
    (void)al; (void)p; return alloc_mem(n, sz, 0x20000000u, false);
}
bool adreno8_memory_publish(const struct adreno8_memory *m, uint32_t o, uint32_t s) { (void)m;(void)o;(void)s; return true; }
bool adreno8_memory_acquire(const struct adreno8_memory *m, uint32_t o, uint32_t s) { (void)m;(void)o;(void)s; return true; }
static uint64_t kvtophys(vm_offset_t v) { return (uint64_t)v; }
static vm_offset_t ml_io_map_wcomb(uint64_t pa, vm_size_t sz) { (void)sz; return (vm_offset_t)pa; }

#include "adreno8_context.c"
#undef printf

static void parse_queue_ts(struct adreno8_context_slot *s, uint32_t *out_ts, uint64_t *out_ib0, unsigned *out_n) {
    uint32_t rd = *(uint32_t *)(s->queue_view + 20);
    uint32_t wr = *(uint32_t *)(s->queue_view + 24);
    uint32_t *ring = (uint32_t *)(s->queue_view + CONTEXT_HEADER_WORDS * 4);
    unsigned n = 0;
    while (rd != wr) {
        uint32_t hdr = ring[rd];
        uint32_t len = (hdr >> 8) & 0xffu;
        uint32_t aligned = (len + 3u) & ~3u;
        uint32_t ts = ring[(rd + 3) % CONTEXT_QUEUE_WORDS];
        uint64_t ib = (uint64_t)ring[(rd + 8) % CONTEXT_QUEUE_WORDS] |
                      ((uint64_t)ring[(rd + 9) % CONTEXT_QUEUE_WORDS] << 32);
        out_ts[n] = ts; out_ib0[n] = ib; n++;
        rd = (rd + aligned) % CONTEXT_QUEUE_WORDS;
    }
    *out_n = n;
}

int main(void) {
    _Static_assert(CONTEXT_STALL_NS == 10000000000ULL, "10-second single-job hang timeout");
    adreno8_gmu.base = (vm_offset_t)g_gmu_regs;
    adreno8_gpu_space.is_on = true;
    adreno8_gpu_space.table_count = 1;
    adreno8_gpu_space.tables[0].phys = 0x80000000ULL;

    assert(adreno8_context_prepare());
    int32_t s0 = adreno8_context_acquire(0, true, 10);   /* compositor */
    int32_t s2 = adreno8_context_acquire(1, false, 310); /* app */
    assert(s0 == 0 && s2 == 2);

    /* Submit 2 jobs on slot 0 (compositor, not yet started: SOP=0, EOP=0)
     * and 3 jobs on slot 2 (app pid 310, GPU stuck in ts 1: SOP=1, EOP=0). */
    g_self_pid = 10;
    uint64_t ib_c1 = 0x100001000ULL, ib_c2 = 0x100002000ULL; uint32_t w = 4;
    uint32_t fc1 = adreno8_context_submit_slot((uint32_t)s0, &ib_c1, &w, 1);
    uint32_t fc2 = adreno8_context_submit_slot((uint32_t)s0, &ib_c2, &w, 1);
    assert(fc1 != 0 && fc2 != 0);

    g_self_pid = 310;
    uint64_t ib_a1 = 0x100011000ULL, ib_a2 = 0x100012000ULL, ib_a3 = 0x100013000ULL;
    uint32_t fa1 = adreno8_context_submit_slot((uint32_t)s2, &ib_a1, &w, 1);
    uint32_t fa2 = adreno8_context_submit_slot((uint32_t)s2, &ib_a2, &w, 1);
    uint32_t fa3 = adreno8_context_submit_slot((uint32_t)s2, &ib_a3, &w, 1);
    assert(fa1 != 0 && fa2 != 0 && fa3 != 0);

    /* Simulate GPU stood in slot 2 ts 1 (SOP=1, EOP=0) and global fault (context_fail). */
    *(uint32_t *)(context_slots[2].timestamp_view + CONTEXT_SOP) = 1;
    *(uint32_t *)(context_slots[2].timestamp_view + CONTEXT_EOP) = 0;
    *(uint32_t *)(context_slots[0].timestamp_view + CONTEXT_SOP) = 0;
    *(uint32_t *)(context_slots[0].timestamp_view + CONTEXT_EOP) = 0;
    context_fail("simulated global fault");
    assert(context_failed && context_slots[0].state == CONTEXT_FAILED && context_slots[2].state == CONTEXT_FAILED);

    /* Recovery: gives up ONLY slot 2 ts 1; replays slot 2 ts 2..3 and slot 0 ts 1..2. */
    g_now_ns = 10 * NSEC_PER_SEC;
    adreno8_context_reset_for_recovery();
    assert(adreno8_context_rebind_for_recovery());
    /* Slot 2 ts 1 is marked done (given up); ts 2..3 still pending and replayed in queue. */
    assert(adreno8_context_done(fa1) && !adreno8_context_done(fa2) && !adreno8_context_done(fa3));
    assert(!adreno8_context_done(fc1) && !adreno8_context_done(fc2));
    uint32_t ts_buf[8]; uint64_t ib_buf[8]; unsigned n = 0;
    parse_queue_ts(&context_slots[0], ts_buf, ib_buf, &n);
    assert(n == 2 && ts_buf[0] == 1 && ib_buf[0] == ib_c1 && ts_buf[1] == 2 && ib_buf[1] == ib_c2);
    parse_queue_ts(&context_slots[2], ts_buf, ib_buf, &n);
    assert(n == 2 && ts_buf[0] == 2 && ib_buf[0] == ib_a2 && ts_buf[1] == 3 && ib_buf[1] == ib_a3);
    /* Pid 310 has 1 strike (not disabled yet); compositor pid 10 has 0 strikes. */
    assert(!adreno8_context_pid_disabled(310) && !adreno8_context_pid_disabled(10));

    /* 2nd and 3rd strikes on pid 310 within 60 s disable pid 310. */
    g_now_ns = 25 * NSEC_PER_SEC;
    assert(adreno8_context_record_fault(context_slots[2].id, 2, 0x8));
    assert(!adreno8_context_pid_disabled(310));
    /* Releasing an HFI-150 isolated slot unregisters it without hanging and frees the slot. */
    unsigned unreg_before = g_hfi_unreg_count;
    adreno8_context_release((uint32_t)s2);
    assert(g_hfi_unreg_count == unreg_before + 1 && g_last_unreg_ctx == context_slots[2].id);
    assert(context_slots[2].state == CONTEXT_PREPARED && !context_slots[2].in_use);
    /* Re-acquire slot 2 for 3rd strike within 60 s -> disabled! */
    s2 = adreno8_context_acquire(1, false, 310);
    assert(s2 == 2);
    g_now_ns = 40 * NSEC_PER_SEC;
    assert(adreno8_context_record_fault(context_slots[2].id, 3, 0x8));
    assert(adreno8_context_pid_disabled(310));
    adreno8_context_release((uint32_t)s2);
    adreno8_context_forget_pid(310);
    assert(!adreno8_context_pid_disabled(310));

    /* Strikes spread beyond 60 s do NOT disable; 3 within 60 s do. */
    g_now_ns = 100 * NSEC_PER_SEC; context_strike(311, "hang1");
    g_now_ns = 120 * NSEC_PER_SEC; context_strike(311, "hang2");
    g_now_ns = 165 * NSEC_PER_SEC; context_strike(311, "hang3"); /* 65 s after hang1 */
    assert(!adreno8_context_pid_disabled(311));
    g_now_ns = 175 * NSEC_PER_SEC; context_strike(311, "hang4"); /* 55 s after hang2 */
    assert(adreno8_context_pid_disabled(311));

    /* Compositor (backboardd, pid 10) is exempt even after 5 hangs in 5 s. */
    for (unsigned k = 0; k < 5; k++) {
        g_now_ns = (200 + k) * NSEC_PER_SEC;
        context_strike(10, "compositor hang");
    }
    assert(!adreno8_context_pid_disabled(10));

    /* 10 s CONTEXT_STALL_NS timeout on reclaimed slot isolates it and strikes pid 312. */
    int32_t s3 = adreno8_context_acquire(1, false, 312);
    assert(s3 == 2); /* reclaimed HFI-150 slot is reused */
    g_self_pid = 312;
    uint64_t ib_t = 0x100020000ULL;
    uint32_t ft = adreno8_context_submit_slot((uint32_t)s3, &ib_t, &w, 1);
    assert(ft != 0);
    uint64_t t0 = g_now_ns;
    assert(!context_wait_slot((uint32_t)s3, ft & CONTEXT_FENCE_TS_MASK));
    assert(g_now_ns - t0 >= 10 * NSEC_PER_SEC && g_now_ns - t0 < 11 * NSEC_PER_SEC);
    assert(context_slots[s3].state == CONTEXT_FAILED && context_slots[0].state == CONTEXT_REGISTERED);

    puts("B3 10s hang timeout, selective recovery replay, 3-strike PID disable & compositor exempt: PASS");
    return 0;
}
'''


def main():
    life = runpy.run_path(str(ROOT / "tools/tests/test-annibale-gpu-lifetime.py"))
    source = ((IOKIT / "AnnibaleGPU.cpp").read_text()
              .replace('#include "AnnibaleGPUSubmit.inc"', (IOKIT / "AnnibaleGPUSubmit.inc").read_text())
              .replace('#include "AnnibaleGPUWait.inc"', (IOKIT / "AnnibaleGPUWait.inc").read_text()))
    memory = (IOKIT / "AnnibaleGPUMemory.inc").read_text()
    unit_src = life["unit"](source, memory)
    # Replace lifetime's CASES main() with B2_CASES
    head = unit_src[:unit_src.index("static void healthy()")]
    with tempfile.TemporaryDirectory(prefix="annibale-gpu-b2-b3-") as td:
        d = Path(td)
        cpp = d / "b2.cpp"
        bin_b2 = d / "b2"
        cpp.write_text(head + B2_CASES)
        subprocess.run([
            "clang++", "-std=c++17", "-Wall", "-Wextra", "-Wno-unused-function",
            "-Wno-unused-parameter", "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
            "-DHOST_PAGE_SIZE=16384", str(cpp), "-o", str(bin_b2),
        ], check=True)
        res = subprocess.run([str(bin_b2)], capture_output=True, text=True, check=True)
        print(res.stdout.strip())

        (d / "adreno8_private.h").write_text("")
        for hdr in ("adreno8_wire_private.h", "adreno8_bo_private.h", "adreno8_memory_private.h",
                    "adreno8_hwsched_private.h", "adreno8_gpu_private.h",
                    "adreno8_context_private.h", "adreno8_context.c"):
            (d / hdr).write_text((DEV / hdr).read_text())
        cfile = d / "b3.c"
        bin_b3 = d / "b3"
        cfile.write_text(B3_HARNESS)
        subprocess.run([
            "clang", "-std=c11", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function",
            "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
            f"-I{d}", str(cfile), "-o", str(bin_b3),
        ], check=True)
        res = subprocess.run([str(bin_b3)], capture_output=True, text=True)
        if res.returncode != 0:
            raise RuntimeError(res.stdout + res.stderr)
        print(res.stdout.strip())


if __name__ == "__main__":
    main()
