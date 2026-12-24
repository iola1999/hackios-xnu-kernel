#!/usr/bin/env python3
"""Exercise external BO ownership with the production CB0 mapper under ASan/UBSan.

Each mode runs in its own process: the guard page after each BO, the search that starts after the
last reservation and wraps around, refusals that refuse one buffer, the failures that close every
BO operation, the ownership checks, and the high window above 4 GiB with its page tables. Each mutation of adreno8_bo.c below has to fail a mode.
Dropped: the unmap that waited for EOP and GPU idle, since AnnibaleGPUMemory.inc's freeBuffer() now
unmaps only after the last submission retired (tools/test-annibale-gpu-lifetime.py checks that).
Dropped: the refill of a released hole from the lowest free page, replaced by the next-fit cursor.
FIRST_FIT compares adreno8_space_find_range with a page-by-page first fit over fragmented space; the
mutations of adreno8_smmu.c's walk past entries in use have to fail it.
"""
from pathlib import Path
import runpy
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
DEV = ROOT / "xnu/files/bsd/dev/adreno8"

FENCES = r'''
/* adreno8_bo.c's clock: each reading BO_CHECK_NS or more after the last unless a case stops it */
static uint64_t bo_clock, bo_clock_step = 1ull << 40;
static uint64_t bo_test_clock(void) { return bo_clock += bo_clock_step; }
static bool commands_verified, context_verified, memory_healthy, hfi_healthy;
static bool adreno8_reset_required;
static int proc_selfpid(void) { return 1; }
void adreno8_context_describe_inflight(void) {}
void adreno8_gpu_hang_dump(void) {}
/* Only the hang-report dumps read BO words; no case reaches them. */
unsigned int ml_phys_read_word(vm_offset_t paddr) { assert(false); return 0; }
static unsigned closed, idle_calls;
bool adreno8_gpu_commands_ready(void) { return commands_verified && memory_healthy; }
bool adreno8_gpu_memory_ready(void) { return adreno8_gpu_space.is_on && memory_healthy; }
bool adreno8_gpu_memory_verify(void) {
    return memory_healthy && adreno8_space_check(&adreno8_gpu_space, 0, 0);
}
bool adreno8_gpu_faulted(void) { return !memory_healthy || adreno8_space_faulted(&adreno8_gpu_space); }
bool adreno8_hwsched_ready(void) { return memory_healthy && hfi_healthy; }
bool adreno8_hfi_poll(void) { return hfi_healthy; }
void adreno8_hwsched_memory_failed(void) { closed++; memory_healthy = false; }
bool adreno8_context_wait_idle(const char *why) {
    assert(why != NULL);
    if (!context_verified || !memory_healthy) return false;
    idle_calls++;
    return true;
}
'''

CASES = r'''
#include <unistd.h>
enum { NORMAL, BAD_SIZE_0, BAD_SIZE_1, BAD_SIZE_4095, BAD_SIZE_MAX, BAD_SIZE_4G, TABLE_FAIL,
       TWO_LEAVES, PA_ZERO, PA_UNALIGNED, PA_LIMIT, PA_MAX, UNMAP_FOREIGN, RELEASE_FOREIGN, DOUBLE_MAP,
       COMMIT_SYNC, RELEASE_MAPPED, HEALTH, UNMAP_SYNC, CORRUPT_PTE, GMU_TAG, SECURE_TAG,
       REVERSE_MAP, CHECK_WINDOW, GUARD_ALLOC, GUARD_CHANGED, COHERENT, CURSOR, FIRST_FIT, CENSUS, FRAGMENTED_40M,
       HIGH_WINDOW, LINE_CROSS, WIDE_60G, MODES };
static uint32_t fit_seed = 12345;
static uint32_t fit_next(void) { fit_seed = fit_seed * 1103515245u + 12345u; return fit_seed >> 8; }
static vm_offset_t startup_memory;
static uint64_t startup_pte;
static void fresh(void) {
    reset(&adreno8_gpu_space, false);
    adreno8_gpu_space.context = 0; adreno8_gpu_space.name = "gpu";
    memset(&adreno8_gmu_space, 0, sizeof(adreno8_gmu_space));
    adreno8_gmu_space.context = GMU_CONTEXT;
    memset(&adreno8_secure_space, 0, sizeof(adreno8_secure_space));
    adreno8_secure_space.context = SECURE_CONTEXT;
    bo_state = BO_COLD; bo_checked = 0; bo_clock_step = 1ull << 40;
    commands_verified = context_verified = memory_healthy = hfi_healthy = true;
    adreno8_reset_required = true; /* Secure transfer retains pages through the normal boot. */
    closed = idle_calls = 0;
    assert(kmem_alloc(kernel_map, &startup_memory, PAGE_SIZE, 0, 0) == KERN_SUCCESS);
    assert(adreno8_space_new_table(&adreno8_gpu_space, 0, 0));
    /* The kernel's own GPU memory stays in the 32-bit range; no BO may be placed there. */
    assert(adreno8_space_map_region(&adreno8_gpu_space, ADRENO8_GPU_IOVA_START,
        startup_memory, PAGE_SIZE, ADRENO8_MEM_READ | ADRENO8_MEM_EXEC));
    startup_pte = *adreno8_space_entry(&adreno8_gpu_space, ADRENO8_GPU_IOVA_START);
    assert(adreno8_space_entry(&adreno8_gpu_space, ADRENO8_GPU_BO_START) == NULL);
    assert(adreno8_space_on(&adreno8_gpu_space, 0, 0));
}
/* What every guard entry holds: the zeroed guard page, read-only and not executable, tagged external. */
static uint64_t guard_pte(void) {
    uint64_t pte = kvtophys(bo_guard) | adreno8_space_attributes(ADRENO8_MEM_READ) | ADRENO8_PTE_EXTERNAL;
    assert((pte & (1ULL << 7)) && (pte & SMMU_PTE_XN) == SMMU_PTE_XN);
    return pte;
}
/* Bytes cleaned since event `from`, one leaf's entries at most each; whether one held `value` at `entry`. */
static uint64_t cleaned_since(unsigned from, const uint64_t *entry, uint64_t value, bool *seen) {
    uint64_t bytes = 0;
    vm_offset_t at = (vm_offset_t)entry;
    *seen = false;
    for (unsigned i = from; i < clean_count; i++) {
        assert(cleaned[i].size <= 512 * sizeof(uint64_t));
        bytes += cleaned[i].size;
        if (cleaned[i].start <= at && at + 8 <= cleaned[i].start + cleaned[i].snap_len &&
            !memcmp(cleaned[i].snap + (at - cleaned[i].start), &value, 8)) *seen = true;
    }
    return bytes;
}
static uint32_t last_refusal;
static uint64_t bo_reserve(uint64_t size) {
    last_refusal = 0;
    return adreno8_bo_reserve(size, &last_refusal);
}
static void stays_closed(uint64_t address, uint64_t size) {
    unsigned old_writes = writes, old_allocations = allocation_count;
    assert(!adreno8_bo_ready() && closed && adreno8_reset_required);
    assert(!adreno8_bo_map(address, 0x50000000, false));
    assert(!adreno8_bo_commit() && !adreno8_bo_unmap(address, size));
    assert(!adreno8_bo_release(address, size) && !bo_reserve(4096) && last_refusal == ADRENO8_BO_REFUSE_NOT_READY);
    sync_ok = hfi_healthy = memory_healthy = true;
    assert(!adreno8_bo_enable());
    assert(writes == old_writes && allocation_count == old_allocations);
}
int main(int argc, char **argv) {
    unsigned mode = argc > 1 ? (unsigned)atoi(argv[1]) : NORMAL;
    assert(mode < MODES);
    adreno8_gpu_coherent = mode == COHERENT;
    fresh();
    unsigned old_writes = writes, old_allocations = allocation_count;
    assert(!adreno8_bo_ready() && !adreno8_bo_map(ADRENO8_GPU_BO_START, 0x50000000, false));
    context_verified = false;
    assert(!adreno8_bo_enable() && !closed && !idle_calls);
    assert(writes == old_writes && allocation_count == old_allocations);
    context_verified = true;
    if (mode == GUARD_ALLOC) {
        /* without the guard page no BO may be placed */
        alloc_fail_after = 0;
        assert(!adreno8_bo_enable() && closed && !bo_guard);
        alloc_fail_after = -1;
        stays_closed(ADRENO8_GPU_BO_START, 4096); release_all(); return 0;
    }
    unsigned old_clean = clean_count;
    assert(adreno8_bo_enable() && adreno8_bo_ready() && idle_calls == 1);
    /* one zeroed guard page for every BO, cleaned to memory once; a second enable makes no other */
    assert(bo_guard && allocation_count == old_allocations + 1 && clean_count == old_clean + 1);
    assert(cleaned[old_clean].start == bo_guard && cleaned[old_clean].size == PAGE_SIZE);
    for (unsigned i = 0; i < PAGE_SIZE; i++) assert(((const uint8_t *)bo_guard)[i] == 0);
    assert(adreno8_bo_enable() && allocation_count == old_allocations + 1 && idle_calls == 1);
    if (mode == CHECK_WINDOW) {
        /* within BO_CHECK_NS of a check that passed the state answers; after it the check runs again */
        bo_clock_step = 0;
        assert(adreno8_bo_ready());
        hfi_healthy = false;
        assert(adreno8_bo_ready() && !closed);
        bo_clock_step = 1ull << 40;
        assert(!adreno8_bo_ready() && closed);
        stays_closed(ADRENO8_GPU_BO_START, 4096); release_all(); return 0;
    }
    if (mode >= BAD_SIZE_0 && mode <= BAD_SIZE_4G) {
        /* the last size is the whole window, whose span is one page past its end */
        const uint64_t bad_sizes[] = {0, 1, 4095, UINT64_MAX, ADRENO8_GPU_BO_END - ADRENO8_GPU_BO_START};
        unsigned allocations = allocation_count;
        assert(!bo_reserve(bad_sizes[mode - BAD_SIZE_0]));
        assert(allocation_count == allocations && adreno8_bo_ready() && !closed);
        assert(*adreno8_space_entry(&adreno8_gpu_space, ADRENO8_GPU_IOVA_START) == startup_pte);
        assert(adreno8_space_entry(&adreno8_gpu_space, ADRENO8_GPU_BO_START) == NULL);
        /* only this request is refused: the next one gets the first room */
        assert(bo_reserve(4096) == ADRENO8_GPU_BO_START);
        release_all(); return 0;
    }
    if (mode == TABLE_FAIL) {
        /* 5 MB at the start of the window needs the window's level-1 table and three leaves;
         * the first leaf cannot be had */
        unsigned tables = adreno8_gpu_space.table_count;
        alloc_fail_after = 1;
        assert(!bo_reserve(5u << 20) && last_refusal == ADRENO8_BO_REFUSE_NO_TABLE && adreno8_bo_ready() && !closed);
        /* the table made before the failure stays, and no leaf of this buffer was marked */
        assert(adreno8_gpu_space.table_count == tables + 1);
        assert(adreno8_space_entry(&adreno8_gpu_space, ADRENO8_GPU_BO_START) == NULL);
        alloc_fail_after = -1;
        assert(bo_reserve(5u << 20) == ADRENO8_GPU_BO_START);
        assert(adreno8_gpu_space.table_count == tables + 4 && adreno8_bo_ready() && !closed);
        release_all(); return 0;
    }
    if (mode == CURSOR) {
        uint64_t a = bo_reserve(4096), b = bo_reserve(4096);
        assert(a == ADRENO8_GPU_BO_START && b == a + 8192);
        assert(adreno8_bo_release(a, 4096));
        /* the search starts after the last reservation, not in the room just given back */
        uint64_t c = bo_reserve(4096);
        assert(c == b + 8192);
        /* one that ends past BO_WINDOW sends the next search back to the start, where it finds that room */
        assert(bo_reserve(BO_WINDOW) == c + 8192);
        assert(bo_free_from == ADRENO8_GPU_BO_START);
        assert(bo_reserve(4096) == a && adreno8_bo_ready() && !closed);
        release_all(); return 0;
    }
    if (mode == CENSUS) {
        /* a refusal's line: the live buffers, how much of the range is free, in how many runs, the longest */
        const uint64_t mb = 1u << 20, range = ADRENO8_GPU_BO_END - ADRENO8_GPU_BO_START;
        uint64_t a = bo_reserve(mb), b = bo_reserve(mb), c = bo_reserve(mb);
        assert(a && b == a + mb + 4096 && c == b + mb + 4096 && bo_held_count == 3 && bo_held_bytes == 3 * (mb + 4096));
        assert(adreno8_bo_release(b, mb) && bo_held_count == 2 && bo_held_bytes == 2 * (mb + 4096));
        FILE *said = tmpfile();
        int out = dup(1);
        fflush(stdout);
        dup2(fileno(said), 1);
        assert(!bo_reserve(range) && last_refusal == ADRENO8_BO_REFUSE_NO_RANGE);
        adreno8_bo_report_final_no_range(range, 7);
        fflush(stdout);
        dup2(out, 1);
        rewind(said);
        char line[512] = "";
        unsigned long long kb, held, free_mb, longest;
        unsigned buffers, runs, unsaid;
        assert(fgets(line, sizeof(line), said));
        assert(sscanf(line, "adreno8: no GPU addresses for a buffer of %llu KB: %u buffers hold %llu MB, %llu MB free "
            "in %u runs, the longest %llu KB; %u more", &kb, &buffers, &held, &free_mb, &runs, &longest, &unsaid) == 7);
        assert(kb == range >> 10 && buffers == 2 && held == (2 * (mb + 4096)) >> 20 && runs == 2 && unsaid == 0);
        assert(free_mb == (range - 2 * (mb + 4096)) >> 20);
        assert(longest == (ADRENO8_GPU_BO_END - (c + mb + 4096)) >> 10);
        assert(fgets(line, sizeof(line), said));
        const char *summary = strstr(line, "after reclaim NO_RANGE span ");
        unsigned fence;
        assert(summary && sscanf(summary, "after reclaim NO_RANGE span %llu KB reclaim fence %u", &kb, &fence) == 2);
        assert(kb == (range + SMMU_GRANULE) >> 10 && fence == 7);
        fclose(said);
        close(out);
        release_all(); return 0;
    }
    if (mode == FRAGMENTED_40M) {
        /* 32 MB chunks over the first 4 GB of the window with every other one given back: no run
         * inside that region holds 40 MB and its guard page, and a 40 MB request lands past it
         * instead of being refused. Releasing one live separator merges two holes into room. */
        const uint64_t chunk = 32ull << 20, request = 40ull << 20;
        const uint64_t start = ADRENO8_GPU_BO_START, fragmented = start + (4ull << 30);
        uint64_t holes[128], got = 0;
        unsigned count = 0;
        for (uint64_t at = start; at + chunk <= fragmented && count < 128; at += chunk) {
            uint64_t addr = bo_reserve(chunk - SMMU_GRANULE);
            assert(addr == at);
            holes[count++] = addr;
            clean_count = 0;                /* the fixture keeps every cache clean of the run */
        }
        assert(count > BO_WINDOW / chunk);
        assert(holes[BO_WINDOW / chunk] >= ADRENO8_GPU_BO_START + BO_WINDOW);
        /* Keep both boundary separators so the tail cannot extend the last hole. */
        for (unsigned i = 1; i + 1 < count; i += 2)
            assert(adreno8_bo_release(holes[i], chunk - SMMU_GRANULE));
        uint64_t held = bo_held_bytes;
        assert(fragmented - start - held >= request + SMMU_GRANULE);
        assert(!adreno8_space_find_range(&adreno8_gpu_space, start, fragmented, request + SMMU_GRANULE,
            SMMU_GRANULE, &got));
        /* The 32-bit range ended here and answered ADRENO8_BO_REFUSE_NO_RANGE; the window goes on. */
        uint64_t past = bo_reserve(request);
        assert(past == fragmented && held + request + SMMU_GRANULE == bo_held_bytes);
        assert(adreno8_bo_release(past, request) && held == bo_held_bytes);
        unsigned tables = adreno8_gpu_space.table_count;
        /* Release one live separator; the same span now fits inside the fragmented region. */
        assert(adreno8_bo_release(holes[2], chunk - SMMU_GRANULE));
        assert(adreno8_space_find_range(&adreno8_gpu_space, start, fragmented, request + SMMU_GRANULE,
            SMMU_GRANULE, &got) && got == holes[1]);
        assert(tables == adreno8_gpu_space.table_count && adreno8_bo_ready() && !closed);
        release_all(); return 0;
    }
    if (mode == HIGH_WINDOW) {
        /* What Honor of Kings asked for: a 160 MB buffer while about 3 GB is held. Every address
         * is above 4 GB, the tables are one per 2 MB mapped, and a hole is reused as it is. */
        enum { CHUNKS = 12 };
        static uint8_t leaf_seen[ADRENO8_GPU_BO_END >> 21], gib_seen[ADRENO8_GPU_BO_END >> 30];
        const uint64_t chunk = 256ull << 20, big = 160ull << 20;
        uint64_t live[CHUNKS + 1], sizes[CHUNKS + 1];
        unsigned before = adreno8_gpu_space.table_count, leaves = 0, gibs = 0;

        for (unsigned i = 0; i < CHUNKS; i++) {
            live[i] = bo_reserve(chunk);
            sizes[i] = chunk;
            assert(live[i] >= (1ULL << 32) && live[i] < ADRENO8_GPU_BO_END);
            clean_count = 0;
        }
        assert(bo_held_count == CHUNKS && bo_held_bytes == CHUNKS * (chunk + SMMU_GRANULE));
        live[CHUNKS] = bo_reserve(big);
        sizes[CHUNKS] = big;
        assert(live[CHUNKS] >= (1ULL << 32) && live[CHUNKS] + big + SMMU_GRANULE <= ADRENO8_GPU_BO_END);
        assert(bo_held_bytes == CHUNKS * (chunk + SMMU_GRANULE) + big + SMMU_GRANULE);
        for (uint64_t at = 0; at < big; at += SMMU_GRANULE)
            assert(*adreno8_space_entry(&adreno8_gpu_space, live[CHUNKS] + at) == ADRENO8_PTE_EXTERNAL);
        assert(*adreno8_space_entry(&adreno8_gpu_space, live[CHUNKS] + big) == guard_pte());
        /* one level-2 table for every 2 MB the reservations touch and one level-1 for every 1 GB */
        for (unsigned i = 0; i <= CHUNKS; i++) {
            for (uint64_t at = 0; at <= sizes[i]; at += SMMU_GRANULE) {
                uint64_t leaf = (live[i] + at) >> 21;
                leaves += !leaf_seen[leaf];
                gibs += !gib_seen[leaf >> 9];
                leaf_seen[leaf] = gib_seen[leaf >> 9] = 1;
            }
        }
        assert(adreno8_gpu_space.table_count == before + leaves + gibs);
        /* the kernel's own page in the 32-bit range is where it was */
        assert(*adreno8_space_entry(&adreno8_gpu_space, ADRENO8_GPU_IOVA_START) == startup_pte);
        unsigned tables = adreno8_gpu_space.table_count;
        assert(adreno8_bo_release(live[5], chunk));
        assert(*adreno8_space_entry(&adreno8_gpu_space, live[5]) == 0);
        assert(*adreno8_space_entry(&adreno8_gpu_space, live[5] + chunk) == 0);
        assert(bo_held_count == CHUNKS && adreno8_gpu_space.table_count == tables);
        /* the hole is exactly one chunk and its guard page: the next one of that size takes it */
        assert(bo_reserve(chunk) == live[5] && adreno8_gpu_space.table_count == tables);
        assert(*adreno8_space_entry(&adreno8_gpu_space, live[5]) == ADRENO8_PTE_EXTERNAL);
        assert(*adreno8_space_entry(&adreno8_gpu_space, live[5] + chunk) == guard_pte());
        assert(adreno8_bo_ready() && !closed);
        release_all(); return 0;
    }
    if (mode == LINE_CROSS) {
        /* Buffers fill the first block up to 1 MB before the 8 GiB line; the cursor went back to the start
         * of the window. A 2 MB buffer does not fit in the 1 MB left below the line and starts on it
         * instead of across it; a 512 KB one still takes the room below. A span of more than 4 GiB fits
         * no block. */
        const uint64_t line = ADRENO8_GPU_BO_START + (1ULL << 32), mb = 1ULL << 20, gib = 1ULL << 30;
        for (unsigned i = 0; i < 4; i++) {
            uint64_t size = (i < 3 ? gib : gib - mb) - SMMU_GRANULE;
            assert(bo_reserve(size) == ADRENO8_GPU_BO_START + i * gib && bo_free_from == ADRENO8_GPU_BO_START);
            clean_count = 0;
        }
        uint64_t b = bo_reserve(2 * mb);
        assert(b == line && b + 2 * mb + SMMU_GRANULE <= line + (1ULL << 32));
        uint64_t c = bo_reserve(512u << 10);
        assert(c == line - mb && c + (512u << 10) + SMMU_GRANULE <= line);
        clean_count = 0;
        assert(!bo_reserve(1ULL << 32) && last_refusal == ADRENO8_BO_REFUSE_NO_RANGE);
        assert(adreno8_bo_ready() && !closed);
        release_all(); return 0;
    }
    if (mode == WIDE_60G) {
        /* Pin a 4 KiB island every 32 MiB across the old 12 GiB window [4 GiB, 16 GiB) so no
         * 40 MiB contiguous span fits below 16 GiB; verify a 40 MiB BO lands above 16 GiB in the
         * widened 60 GiB window [4 GiB, 64 GiB) and is indexed in O(1) by leaf_slot[]. */
        const uint64_t old_end = 0x400000000ULL, stride = 32ULL << 20, req = 40ULL << 20;
        _Static_assert(ADRENO8_GPU_BO_END == 0x1000000000ULL, "64 GiB BO end (60 GiB window)");
        for (uint64_t at = ADRENO8_GPU_BO_START; at < old_end; at += stride) {
            assert(adreno8_space_prepare_page(&adreno8_gpu_space, at));
            *adreno8_space_entry(&adreno8_gpu_space, at) = ADRENO8_PTE_EXTERNAL;
            clean_count = 0;
        }
        uint64_t got = 0;
        assert(!adreno8_space_find_range(&adreno8_gpu_space, ADRENO8_GPU_BO_START, old_end,
            req + SMMU_GRANULE, SMMU_GRANULE, &got));
        uint64_t big = bo_reserve(req);
        assert(big >= old_end && big + req + SMMU_GRANULE <= ADRENO8_GPU_BO_END);
        assert((big >> 32) == ((big + req + SMMU_GRANULE - 1) >> 32)); /* stays within one 4 GiB block */
        assert(adreno8_gpu_space.leaf_slot[big >> 21] != 0);
        assert(*adreno8_space_entry(&adreno8_gpu_space, big) == ADRENO8_PTE_EXTERNAL);
        assert(*adreno8_space_entry(&adreno8_gpu_space, big + req) == guard_pte());
        assert(adreno8_bo_release(big, req) && adreno8_bo_ready() && !closed);
        for (uint64_t at = ADRENO8_GPU_BO_START; at < old_end; at += stride)
            *adreno8_space_entry(&adreno8_gpu_space, at) = 0;
        release_all(); return 0;
    }
    if (mode == FIRST_FIT) {
        /* 160 reservations with every third given back: the search that passes a run in use in one
         * walk answers what a page-by-page first fit answers, for each size, alignment and start */
        enum { WINDOW = 32u << 20, PAGES = WINDOW / 4096 };
        static uint32_t used[PAGES + 1];
        uint64_t live[160][2];
        const uint64_t base = ADRENO8_GPU_BO_START;
        unsigned count = 0, found = 0, passed_runs = 0;
        while (count < 160) {
            uint64_t size = (uint64_t)(1 + fit_next() % 32) * 4096;
            live[count][1] = size;
            live[count][0] = bo_reserve(size);
            assert(live[count][0] && live[count][0] + size < base + WINDOW / 2);
            count++;
        }
        for (unsigned i = 0; i < count; i += 3) assert(adreno8_bo_release(live[i][0], live[i][1]));
        /* single entries in use inside the holes: a walk that starts a page late passes the room after one */
        uint64_t *lone[64];
        unsigned lones = 0;
        for (unsigned i = 1; i + 1 < PAGES / 2 && lones < 64; i += 2 + fit_next() % 64) {
            uint64_t *e[3];
            for (unsigned j = 0; j < 3; j++)
                e[j] = adreno8_space_entry(&adreno8_gpu_space, base + (i - 1 + j) * 4096);
            if (e[0] && e[1] && e[2] && !*e[0] && !*e[1] && !*e[2]) { *e[1] = ADRENO8_PTE_EXTERNAL; lone[lones++] = e[1]; }
        }
        assert(lones > 8);
        for (unsigned i = 0; i < PAGES; i++) {
            uint64_t *entry = adreno8_space_entry(&adreno8_gpu_space, base + (uint64_t)i * 4096);
            used[i + 1] = used[i] + (entry != NULL && *entry != 0);
        }
        const uint32_t sizes[] = {4096, 8192, 65536, 200704, 1u << 20, 3u << 20};
        const uint32_t aligns[] = {4096, 65536, 2u << 20};
        for (unsigned s = 0; s < 6; s++) for (unsigned a = 0; a < 3; a++) for (unsigned k = 0; k < 8; k++) {
            uint64_t start = base + (k == 0 ? 0 : (fit_next() % (PAGES / 2)) * 4096);
            uint64_t end = k == 7 ? start + sizes[s] + 4096 : base + WINDOW, got = 0, want = 0;
            bool have = false;
            for (uint64_t c = (start + aligns[a] - 1) & ~(uint64_t)(aligns[a] - 1);
                 c + sizes[s] <= end && !have; c += aligns[a]) {
                uint64_t p = (c - base) / 4096;
                if (used[p + sizes[s] / 4096] == used[p]) { want = c; have = true; }
            }
            assert(adreno8_space_find_range(&adreno8_gpu_space, start, end, sizes[s], aligns[a], &got) == have);
            assert(!have || got == want);
            found += have;
            passed_runs += have && want > (start + aligns[a] - 1) / aligns[a] * aligns[a];
        }
        /* some answers lie past a run in use, and some short ranges hold no room at all */
        assert(found > 0 && found < 144 && passed_runs > 0);
        for (unsigned i = 0; i < lones; i++) *lone[i] = 0;
        release_all(); return 0;
    }
    uint64_t size = mode == TWO_LEAVES ? (2u << 20) + 4096 : 3 * 4096;
    uint64_t address = bo_reserve(size);
    assert(address == ADRENO8_GPU_BO_START);
    /* each reservation is followed by its guard page, and the next one starts after that */
    uint64_t next = bo_reserve(4096);
    assert(next == address + size + 4096);
    uint64_t unused;
    assert(adreno8_space_find_range(&adreno8_gpu_space, ADRENO8_GPU_BO_START,
        ADRENO8_GPU_BO_END, 4096, 4096, &unused) && unused == next + 8192);
    for (uint64_t at = 0; at < size; at += 4096)
        assert(*adreno8_space_entry(&adreno8_gpu_space, address + at) == ADRENO8_PTE_EXTERNAL);
    uint64_t *guard = adreno8_space_entry(&adreno8_gpu_space, address + size);
    assert(*guard == guard_pte() && *adreno8_space_entry(&adreno8_gpu_space, next + 4096) == guard_pte());
    assert(adreno8_space_check(&adreno8_gpu_space, 0, 0));
    uint64_t *first = adreno8_space_entry(&adreno8_gpu_space, address);
    if (mode >= PA_ZERO && mode <= PA_MAX) {
        const uint64_t bad_pa[] = {0, 0x50000001, 1ULL << 36, UINT64_MAX};
        assert(!adreno8_bo_map(address, bad_pa[mode - PA_ZERO], false));
        assert(*first == ADRENO8_PTE_EXTERNAL);
        stays_closed(address, size); release_all(); return 0;
    }
    if (mode == UNMAP_FOREIGN || mode == RELEASE_FOREIGN) {
        /* the kernel's own page in the 32-bit range is outside the BO window: refused, not touched */
        bool result = mode == UNMAP_FOREIGN ? adreno8_bo_unmap(ADRENO8_GPU_IOVA_START, PAGE_SIZE) :
            adreno8_bo_release(ADRENO8_GPU_IOVA_START, PAGE_SIZE);
        assert(!result && *adreno8_space_entry(&adreno8_gpu_space, ADRENO8_GPU_IOVA_START) == startup_pte);
        stays_closed(address, size); release_all(); return 0;
    }
    /* (REVERSE_MAP enters the pages in the other order: the commit's range takes both either way) */
    if (mode == REVERSE_MAP) assert(adreno8_bo_map(address + 4096, 0x60000000, true));
    assert(adreno8_bo_map(address, 0x50000000, false));
    if (mode != REVERSE_MAP) assert(adreno8_bo_map(address + 4096, 0x60000000, true));
    /* gpu_coherent=1: user pages cacheable and inner-shareable */
    uint64_t coherent = mode == COHERENT ? 1ULL << 2 | 3ULL << 8 : 0;
    assert((*first & ~PTE_ADDRESS) == (ADRENO8_PTE_EXTERNAL | adreno8_space_attributes(7) | coherent));
    assert((*adreno8_space_entry(&adreno8_gpu_space, address + 4096) & ~PTE_ADDRESS) ==
        (ADRENO8_PTE_EXTERNAL | adreno8_space_attributes(5) | coherent));
    uint64_t mapped = *first;
    if (mode == DOUBLE_MAP) {
        assert(!adreno8_bo_map(address, 0x70000000, false) && *first == mapped);
        stays_closed(address, size); release_all(); return 0;
    }
    if (mode == COMMIT_SYNC) {
        sync_ok = false;
        assert(!adreno8_bo_commit() && *first == mapped && adreno8_gpu_space.is_on);
        stays_closed(address, size); release_all(); return 0;
    }
    unsigned before_commit = clean_count;
    bool seen, guard_seen;
    tlbiva_count = tlb_all_count = 0;
    assert(adreno8_bo_commit());
    /* every page the commit changed leaves the TLB, at its own address above 4 GiB (G43) */
    for (uint64_t at = address; at < next + 8192; at += 4096) assert(tlb_invalidated(at));
    assert(tlb_all_count == (mode == TWO_LEAVES) && (tlb_all_count || tlbiva_count == (next + 8192 - address) / 4096));
    /* the commit cleans the entries from the first page entered to the last guard page, not the tables */
    assert(cleaned_since(before_commit, first, mapped, &seen) == (next + 8192 - address) / 4096 * sizeof(uint64_t));
    /* (TWO_LEAVES's first event is too long for the fixture's snapshot) */
    assert(seen || mode == TWO_LEAVES);
    cleaned_since(before_commit, guard, guard_pte(), &guard_seen);
    assert(guard_seen);
    assert(adreno8_space_check(&adreno8_gpu_space, 0, 0));
    if (mode == RELEASE_MAPPED) {
        assert(!adreno8_bo_release(address, size) && *first == mapped);
        stays_closed(address, size); release_all(); return 0;
    }
    if (mode == HEALTH) {
        hfi_healthy = false;
        assert(!adreno8_bo_ready() && *first == mapped);
        stays_closed(address, size); release_all(); return 0;
    }
    if (mode == UNMAP_SYNC) {
        sync_ok = false;
        assert(!adreno8_bo_unmap(address, size) && *first == ADRENO8_PTE_EXTERNAL);
        assert(adreno8_gpu_space.is_on);
        stays_closed(address, size); release_all(); return 0;
    }
    if (mode == CORRUPT_PTE) {
        *adreno8_space_entry(&adreno8_gpu_space, address + 8192) |= 4;
        assert(!adreno8_space_check(&adreno8_gpu_space, 0, 0));
        assert(!adreno8_bo_unmap(address, size) && *first == mapped);
        stays_closed(address, size); release_all(); return 0;
    }
    if (mode == GMU_TAG || mode == SECURE_TAG) {
        struct adreno8_gpu_space *other = mode == GMU_TAG ? &adreno8_gmu_space : &adreno8_secure_space;
        map_one(other);
        uint64_t *entry = adreno8_space_entry(other, 0x60001000);
        uint64_t tagged = *entry | ADRENO8_PTE_EXTERNAL;
        *entry = tagged;
        assert(!adreno8_space_verify(other, false));
        *entry = ADRENO8_PTE_EXTERNAL;
        assert(!adreno8_space_verify(other, false));
        other->context = 0;
        assert(!adreno8_space_verify(other, false));
        *entry = tagged;
        assert(!adreno8_space_verify(other, false));
    }
    old_writes = writes; old_clean = clean_count;
    /* no wait for the GPU here: the caller unmaps once every submission that could read the BO retired */
    tlbiva_count = tlb_all_count = 0;
    assert(adreno8_bo_unmap(address, size) && idle_calls == 1);
    for (uint64_t at = 0; at < size; at += 4096) assert(tlb_invalidated(address + at));
    assert(*first == ADRENO8_PTE_EXTERNAL && writes > old_writes && clean_count > old_clean);
    assert(cleaned_since(old_clean, first, ADRENO8_PTE_EXTERNAL, &seen) == size / 4096 * sizeof(uint64_t) &&
        (seen || mode == TWO_LEAVES));
    assert(*guard == guard_pte());
    if (mode == GUARD_CHANGED) {
        *guard = 0;
        assert(!adreno8_bo_release(address, size) && *first == ADRENO8_PTE_EXTERNAL);
        stays_closed(address, size); release_all(); return 0;
    }
    assert(adreno8_bo_release(address, size) && *first == 0 && *guard == 0);
    /* the next search starts after the last reservation, not in the room just given back */
    assert(bo_reserve(4096) == next + 8192);
    assert(*adreno8_space_entry(&adreno8_gpu_space, ADRENO8_GPU_IOVA_START) == startup_pte);
    assert(*adreno8_space_entry(&adreno8_gpu_space, next) == ADRENO8_PTE_EXTERNAL);
    assert(adreno8_bo_ready() && !closed);
    release_all();
    puts("external BO: guard pages, next-fit cursor, permissions, partial map, TLB and retention: PASS");
}
'''
MODES = CASES[CASES.index("enum {"):CASES.index("MODES };")].count(",")

MUTATIONS = (
    ("size 0 accepted", "if (!size || !bo_range(ADRENO8_GPU_BO_START, span) ||",
     "if (!bo_range(ADRENO8_GPU_BO_START, span) ||"),
    ("no guard page", "\t*adreno8_space_entry(&adreno8_gpu_space, address + size) = bo_guard_pte;\n", ""),
    ("guard page outside the commit",
     "if (address + size < bo_mapped_low) bo_mapped_low = address + size;\n"
     "\tif (address + span > bo_mapped_high) bo_mapped_high = address + span;",
     "if (address < bo_mapped_low) bo_mapped_low = address;\n"
     "\tif (address + size > bo_mapped_high) bo_mapped_high = address + size;"),
    ("release keeps the guard", "\t*guard = 0;\n", ""),
    ("search from the lowest page", "uint64_t address, from = bo_free_from;",
     "uint64_t address, from = ADRENO8_GPU_BO_START;"),
    ("cursor never wraps", "address + span < ADRENO8_GPU_BO_START + BO_WINDOW ?", "true ?"),
    ("BOs placed in the 32-bit range", "static uint64_t bo_free_from = ADRENO8_GPU_BO_START;",
     "static uint64_t bo_free_from = ADRENO8_GPU_IOVA_START;"),
    ("missing table closes submissions", 'printf("adreno8: no page table for GPU address',
     'adreno8_bo_stop();\n\t\t\tprintf("adreno8: no page table for GPU address'),
    ("unmap of a page it does not own", 'if (!entry || !bo_owned(*entry)) return bo_fail("unmap ownership");',
     'if (!entry) return bo_fail("unmap ownership");'),
    ("map without the external tag", "*entry = phys | adreno8_bo_attributes(prot) | ADRENO8_PTE_EXTERNAL;",
     "*entry = phys | adreno8_bo_attributes(prot);"),
    ("tables for the first leaf only", "at = ((address + at) | ((1ULL << 21) - 1)) + 1 - address", "at = span"),
    ("a run goes on past an entry in use", "\t\t\t\trun = 0;\n\t\t\t\tcontinue;", "\t\t\t\tcontinue;"),
    ("a leaf without a table counted in use", "free_bytes += 512u * SMMU_GRANULE;", "free_bytes += 0;"),
    ("a release keeps its bytes", "bo_held_bytes -= size + SMMU_GRANULE;", "bo_held_bytes -= size;"),
    ("a span crosses a 4 GiB line", "\t\tuint64_t end = (at | (BO_BLOCK - 1)) + 1;\n",
     "\t\tuint64_t end = ADRENO8_GPU_BO_END;\n"),
)
# adreno8_smmu.c's search and invalidation, which the fixture compiles from the production source
SMMU_MUTATIONS = (
    ("invalidation at the low half of the address", "uint64_t start = va & ~(uint64_t)SMMU_GRANULE_MASK;",
     "uint64_t start = va & ~SMMU_GRANULE_MASK;"),
    ("last page not invalidated", "for (uint64_t addr = start; addr < end; addr += SMMU_GRANULE) {",
     "for (uint64_t addr = start; addr + SMMU_GRANULE < end; addr += SMMU_GRANULE) {"),
    ("a level-2 table is not remembered",
     "\tif (level == 2 && index < sizeof(space->leaf_slot) / sizeof(space->leaf_slot[0])) {\n"
     "\t\tspace->leaf_slot[index] = (uint16_t)space->table_count;\n\t}\n", ""),
    ("the walk past a run skips a free page", "adreno8_space_next_free(space, candidate + at + SMMU_GRANULE, end)",
     "adreno8_space_next_free(space, candidate + at + 2 * SMMU_GRANULE, end)"),
    ("the walk past a run ignores free entries", "if (pte[(va >> 12) & 0x1ff] == 0) {\n\t\t\t\treturn va;",
     "if (pte[(va >> 12) & 0x1ff] == 0 && (va & 8191) == 0) {\n\t\t\t\treturn va;"),
)


def build(target, page_size, label):
    binary = target / f"check-{label}-{page_size}"
    compiled = subprocess.run(["cc", "-std=c11", f"-DPAGE_SIZE={page_size}",
        "-fsanitize=address,undefined", "-fno-omit-frame-pointer", str(target / "check.c"), "-o", str(binary)],
        capture_output=True, text=True)
    if compiled.returncode:
        raise RuntimeError(compiled.stderr)
    return binary


def main():
    fixture = runpy.run_path(str(ROOT / "tools/tests/test-adreno8-smmu.py"))
    stub = fixture["stub"].replace("assert(size == 4096);", "assert(size != 0);")
    stub = stub.replace("void adreno8_bo_describe_fault(uint64_t fault) {}", "", 1)
    setup = fixture["tests"].split("int main(void) {")[0]
    production = (DEV / "adreno8_bo.c").read_text()
    with tempfile.TemporaryDirectory(prefix="adreno8-bo-") as directory:
        target = Path(directory)
        (target / "adreno8_private.h").write_text(stub)
        for name in ("adreno8_smmu_private.h", "adreno8_memory_private.h", "adreno8_context_private.h",
                "adreno8_hwsched_private.h", "adreno8_bo_private.h"):
            (target / name).write_text((DEV / name).read_text())
        (target / "adreno8_smmu.c").write_text(fixture["driver"])
        (target / "adreno8_bo.c").write_text(production)
        source = ('#include "adreno8_smmu.c"\n' + FENCES + '\n#define mach_absolute_time bo_test_clock\n'
            '#include "adreno8_bo.c"\n#undef mach_absolute_time\n#undef printf\n' + setup + CASES)
        (target / "check.c").write_text(source)
        for page_size in (4096, 16384):
            binary = build(target, page_size, "production")
            for mode in range(MODES):
                result = subprocess.run([str(binary), str(mode)], capture_output=True, text=True)
                if result.returncode:
                    raise RuntimeError(f"PAGE_SIZE={page_size}, mode={mode}:\n" + result.stdout + result.stderr)
            print(f"External BO: {MODES} ownership/lifecycle scenarios, PAGE_SIZE={page_size}: PASS")
        for label, before, after in MUTATIONS:
            assert production.count(before) == 1, label
            (target / "adreno8_bo.c").write_text(production.replace(before, after, 1))
            binary = build(target, 16384, "mutant")
            failed = [mode for mode in range(MODES)
                      if subprocess.run([str(binary), str(mode)], capture_output=True).returncode]
            assert failed, "mutation survived: " + label
        (target / "adreno8_bo.c").write_text(production)
        for label, before, after in SMMU_MUTATIONS:
            assert fixture["driver"].count(before) == 1, label
            (target / "adreno8_smmu.c").write_text(fixture["driver"].replace(before, after, 1))
            binary = build(target, 16384, "mutant")
            failed = [mode for mode in range(MODES)
                      if subprocess.run([str(binary), str(mode)], capture_output=True).returncode]
            assert failed, "mutation survived: " + label
        print(f"External BO mutations rejected: {len(MUTATIONS) + len(SMMU_MUTATIONS)}")


if __name__ == "__main__":
    main()
