#!/usr/bin/env python3
"""Host tests for adreno8_governor.h and its adreno8_hfi.c DCVS integration."""
from pathlib import Path
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
DEV = ROOT / "xnu/files/bsd/dev/adreno8"
HFI = (DEV / "adreno8_hfi.c").read_text()
CX = (DEV / "adreno8_cx.c").read_text()
COMMON = (DEV / "adreno8.c").read_text()

BOOT_DATA = re.search(
    r"static const struct adreno8_gpu_level adreno8_boot_speeds\[\] = \{.*?\n};",
    CX,
    re.S,
).group()
SPEED_FUNCTIONS = HFI[HFI.index('#include "adreno8_governor.h"'):HFI.index("/* ---- step 16:")]
RECOVERY_FN = re.search(
    r"void\nadreno8_hfi_reset_for_recovery\(void\)\n\{.*?\n\}",
    HFI,
    re.S,
).group()

UNIT_SOURCE = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include "adreno8_governor.h"

static const uint32_t k90_hz[15] = {
    0,
    160000000, 222000000, 342000000, 389000000, 443000000,
    525000000, 607000000, 660000000, 734000000, 832000000,
    900000000, 967000000, 1050000000, 1100000000,
};

#define NS_MS(x) ((uint64_t)(x) * 1000000ull)
#define REFRESH_120_NS 8333333ull
#define MARGIN_NS 500000ull

static void test_cycle_invariance(void) {
    /* Constant 30M cycles per 100 ms window (300 MHz effective work) -> 400 MHz at 750 permille -> speed 5 (443 MHz). */
    const uint32_t speeds[] = {3, 4, 5, 6, 9, 14};
    uint32_t ref_speed = 0;
    for (unsigned i = 0; i < sizeof(speeds) / sizeof(speeds[0]); i++) {
        struct adreno8_governor_state g;
        adreno8_governor_reset(&g);
        uint32_t khz = k90_hz[speeds[i]] / 1000u;
        uint64_t busy_ns = 30000000000000ull / khz; /* 30M cycles in ns */
        adreno8_governor_window_busy(&g, NS_MS(100), khz, busy_ns, NS_MS(100));
        uint32_t ask = adreno8_governor_khz(&g);
        uint32_t picked = adreno8_governor_speed_for_khz(k90_hz, 1, 14, ask);
        assert(ask >= 395000u && ask <= 405000u);
        if (ref_speed == 0) {
            ref_speed = picked;
        }
        assert(picked == ref_speed && picked == 5u);
    }

    /* BusyFull (>= 900 permille) doubles current kHz; overflow-clamped at UINT32_MAX. */
    struct adreno8_governor_state g;
    adreno8_governor_reset(&g);
    adreno8_governor_window(&g, NS_MS(100), 443000u, ADRENO8_GOV_BUSY_FULL);
    assert(adreno8_governor_khz(&g) == 886000u);
    adreno8_governor_reset(&g);
    adreno8_governor_window(&g, NS_MS(100), UINT32_MAX - 10u, ADRENO8_GOV_BUSY_FULL);
    assert(adreno8_governor_khz(&g) == UINT32_MAX);
}

static void test_frame_120hz_9ms_reachable_and_drop(void) {
    /* 4.2M-cycle frame takes 9.5 ms at 443 MHz (misses 120 Hz), but 6.36 ms at 660 MHz (hits 120 Hz). */
    struct adreno8_governor_state g;
    adreno8_governor_reset(&g);
    uint64_t t = NS_MS(100);
    uint64_t since = t + 500000ull;
    uint64_t due = t + REFRESH_120_NS - MARGIN_NS;
    uint64_t done = since + 9500000ull; /* 9.5 ms at 443 MHz */

    adreno8_governor_frame(&g, 443000u, 1100000u, since, done, due, REFRESH_120_NS);
    adreno8_governor_window(&g, t + NS_MS(100), 443000u, 570u);
    uint32_t ask = adreno8_governor_khz(&g);
    uint32_t picked = adreno8_governor_speed_for_khz(k90_hz, 1, 14, ask);
    /* Must lift to speed 8 (660 MHz), NOT lock at max speed 14 (1100 MHz). */
    assert(picked == 8u && picked < 14u);

    /* Once running at 660 MHz, the same 4.2M-cycle frame finishes in 6.38 ms <= due and stays at speed 8. */
    uint64_t since2 = t + NS_MS(100) + 500000ull;
    uint64_t due2 = t + NS_MS(100) + REFRESH_120_NS - MARGIN_NS;
    adreno8_governor_frame(&g, 660000u, 1100000u, since2, since2 + 6380000ull, due2, REFRESH_120_NS);
    assert(g.late == 0u);
    t += NS_MS(100);
    adreno8_governor_window(&g, t + NS_MS(100), 660000u, 380u);
    assert(adreno8_governor_speed_for_khz(k90_hz, 1, 14, adreno8_governor_khz(&g)) == 8u);

    /* After ADRENO8_GOV_WINDOWS light windows (no heavy frames), speed drops back to floor (160 MHz). */
    for (uint32_t w = 0; w < ADRENO8_GOV_WINDOWS; w++) {
        t += NS_MS(100);
        adreno8_governor_window(&g, t + NS_MS(100), 660000u, 50u);
    }
    assert(adreno8_governor_speed_for_khz(k90_hz, 1, 14, adreno8_governor_khz(&g)) == 1u);
}

static void test_frame_120hz_unreachable_targets_60hz(void) {
    /* 9.5M-cycle frame takes 8.64 ms even at 1100 MHz: unreachable at 120 Hz, so budget 60 Hz (~667 MHz -> speed 9). */
    struct adreno8_governor_state g;
    adreno8_governor_reset(&g);
    uint64_t t = NS_MS(100);
    uint64_t since = t + 500000ull;
    uint64_t due = t + REFRESH_120_NS - MARGIN_NS;
    uint64_t done = since + 8640000ull; /* 9.504M cycles at 1100 MHz */

    adreno8_governor_frame(&g, 1100000u, 1100000u, since, done, due, REFRESH_120_NS);
    adreno8_governor_window(&g, t + NS_MS(100), 1100000u, 520u);
    uint32_t ask = adreno8_governor_khz(&g);
    uint32_t picked = adreno8_governor_speed_for_khz(k90_hz, 1, 14, ask);
    assert(ask < 800000u && picked <= 10u && picked < 14u);
}

static void test_consecutive_late_no_self_excitation(void) {
    /* Fixed 7.5 ms non-GPU stall + light 1.5M-cycle GPU work: frames stay >9 ms even at higher clocks. */
    struct adreno8_governor_state g;
    adreno8_governor_reset(&g);
    uint32_t speed = 6u; /* 525 MHz */
    uint64_t now = NS_MS(100);
    uint32_t high_windows = 0, total_windows = 0;

    for (unsigned w = 0; w < 20; w++) {
        uint32_t khz = k90_hz[speed] / 1000u;
        uint64_t gpu_ns = 1500000000000ull / khz;
        uint64_t dur_ns = 7500000ull + gpu_ns; /* > 8.8 ms even at 1100 MHz */
        /* 6 frames at 60 Hz actual presentation inside each 100 ms window. */
        for (unsigned f = 0; f < 6; f++) {
            uint64_t f_start = now + f * (2 * REFRESH_120_NS);
            uint64_t since = f_start + 500000ull;
            uint64_t due = f_start + REFRESH_120_NS - MARGIN_NS;
            adreno8_governor_frame(&g, khz, 1100000u, since, since + dur_ns, due, REFRESH_120_NS);
        }
        now += NS_MS(100);
        uint32_t busy_pm = (uint32_t)((6ull * gpu_ns * 1000ull) / NS_MS(100));
        adreno8_governor_window(&g, now, khz, busy_pm);
        speed = adreno8_governor_speed_for_khz(k90_hz, 1, 14, adreno8_governor_khz(&g));
        if (speed >= 11u) {
            high_windows++;
        }
        total_windows++;
    }
    /* Deaf mode triggers after 16 late frames (~3 windows), clearing frame asks and relaxing by 1 refresh for 1 s. */
    assert(high_windows <= total_windows / 2u);
    assert(speed < 11u);
}

static void test_sparse_video_full_refresh_budget(void) {
    /* 60 fps video on 120 Hz panel (2 refreshes apart), drawn late in refresh (due - since = 3.33 ms). */
    struct adreno8_governor_state g;
    adreno8_governor_reset(&g);
    uint64_t now = NS_MS(100);
    uint32_t khz = 660000u;
    uint32_t ask_before = 0, ask_after = 0;

    /* First 4 sparse frames (below SlowFrames=8): frame rule budgets tight 3.33 ms -> high ask. */
    for (unsigned f = 0; f < 4; f++) {
        uint64_t base = now + f * (2 * REFRESH_120_NS);
        uint64_t since = base + 4500000ull;
        uint64_t due = base + REFRESH_120_NS - MARGIN_NS; /* 3.33 ms budget */
        uint64_t done = since + 4500000ull;               /* ~3.0M cycles at 660 MHz */
        adreno8_governor_frame(&g, khz, 1100000u, since, done, due, REFRESH_120_NS);
    }
    now += NS_MS(100);
    adreno8_governor_window(&g, now, khz, 270u);
    ask_before = adreno8_governor_khz(&g);
    assert(ask_before >= 800000u);

    /* Continue sparse frames past SlowFrames=8 with busy < 500 permille across ADRENO8_GOV_WINDOWS+1 windows. */
    for (unsigned w = 0; w < ADRENO8_GOV_WINDOWS + 2u; w++) {
        for (unsigned f = 0; f < 6; f++) {
            uint64_t base = now + f * (2 * REFRESH_120_NS);
            uint64_t since = base + 4500000ull;
            uint64_t due = base + REFRESH_120_NS - MARGIN_NS;
            uint64_t done = since + 4500000ull;
            adreno8_governor_frame(&g, khz, 1100000u, since, done, due, REFRESH_120_NS);
        }
        now += NS_MS(100);
        adreno8_governor_window(&g, now, khz, 270u);
    }
    assert(g.unhurried);
    ask_after = adreno8_governor_khz(&g);
    /* Full refresh budget (8.33 ms): 3.0M / 8.33 ms * 1.1 = ~396 MHz; BusySlow (450): 660 * 270 / 450 = 396 MHz. */
    assert(ask_after < 500000u && ask_after < ask_before / 2u + 100000u);

    /* First back-to-back 120 Hz frame immediately clears slow counter. */
    uint64_t s1 = now + 500000ull;
    uint64_t s2 = s1 + REFRESH_120_NS;
    adreno8_governor_frame(&g, khz, 1100000u, s1, s1 + 2000000ull, s1 + 7000000ull, REFRESH_120_NS);
    adreno8_governor_frame(&g, khz, 1100000u, s2, s2 + 2000000ull, s2 + 7000000ull, REFRESH_120_NS);
    assert(g.slow == 0u);
}

static void test_window_rolling_max_and_idle_resume(void) {
    struct adreno8_governor_state g;
    adreno8_governor_reset(&g);
    uint64_t now = NS_MS(100);

    /* Single spike window holds for ADRENO8_GOV_WINDOWS (3) windows then expires cleanly. */
    adreno8_governor_window(&g, now, 734000u, 750u);
    assert(adreno8_governor_khz(&g) == 734000u);
    for (uint32_t i = 0; i < ADRENO8_GOV_WINDOWS - 1u; i++) {
        now += NS_MS(100);
        adreno8_governor_window(&g, now, 160000u, 100u);
        assert(adreno8_governor_khz(&g) == 734000u);
    }
    now += NS_MS(100);
    adreno8_governor_window(&g, now, 160000u, 100u);
    assert(adreno8_governor_khz(&g) < 30000u);

    /* Idle resume floor: light prior load (< ResumeKhz / 2) resumes at ADRENO8_GOV_RESUME_KHZ (525 MHz). */
    adreno8_governor_pause(&g);
    assert(adreno8_governor_khz(&g) == ADRENO8_GOV_RESUME_KHZ);
    now += NS_MS(100);
    adreno8_governor_window(&g, now, 525000u, 50u);
    assert(!g.resuming && adreno8_governor_khz(&g) < 50000u);

    /* Idle resume 2x: heavier prior load (400 MHz) resumes at 800 MHz (> ResumeKhz). */
    now += NS_MS(100);
    adreno8_governor_window(&g, now, 600000u, 500u); /* 600 * 500 / 750 = 400 MHz */
    assert(adreno8_governor_khz(&g) == 400000u);
    adreno8_governor_pause(&g);
    assert(adreno8_governor_khz(&g) == 800000u);
}

static void test_edge_guards_and_note_frame(void) {
    struct adreno8_governor_state g;
    uint64_t frame_done = 0;
    adreno8_governor_reset(&g);

    /* Invalid inputs are ignored without UB. */
    adreno8_governor_frame(&g, 525000u, 1100000u, 1000u, 1000u, 2000u, REFRESH_120_NS);
    adreno8_governor_frame(&g, 525000u, 1100000u, 1000u, 2000u, 3000u, 0u);
    adreno8_governor_frame(&g, 0u, 1100000u, 1000u, 2000u, 3000u, REFRESH_120_NS);
    adreno8_governor_frame(&g, 525000u, 0u, 1000u, 2000u, 3000u, REFRESH_120_NS);
    adreno8_governor_frame(&g, 1100000u, 1100000u, 1000u, UINT64_MAX, 2000u, REFRESH_120_NS);
    assert(g.frame == 0u);

    /* note_frame clamps overlapping since to prior frame_done and drops frames spanning a clock change. */
    adreno8_governor_note_frame(&g, &frame_done, NS_MS(10), 443000u, 1100000u,
        NS_MS(5), NS_MS(15), NS_MS(12), REFRESH_120_NS); /* straddles level_since=10ms -> skipped */
    assert(frame_done == NS_MS(15) && g.frame == 0u);

    /* Next frame starts at 12ms (< frame_done=15ms), finishes at 17ms: only 2ms charged, not 5ms. */
    adreno8_governor_note_frame(&g, &frame_done, NS_MS(10), 443000u, 1100000u,
        NS_MS(12), NS_MS(17), NS_MS(23), REFRESH_120_NS);
    assert(frame_done == NS_MS(17));
    /* 2 ms * 443000 / 8 ms * 1.1 = ~121825 kHz (far below 5 ms -> ~304562 kHz). */
    assert(g.frame > 100000u && g.frame < 150000u);
}

int main(void) {
    test_cycle_invariance();
    test_frame_120hz_9ms_reachable_and_drop();
    test_frame_120hz_unreachable_targets_60hz();
    test_consecutive_late_no_self_excitation();
    test_sparse_video_full_refresh_budget();
    test_window_rolling_max_and_idle_resume();
    test_edge_guards_and_note_frame();
    puts("adreno8_governor.h unit tests: PASS");
    return 0;
}
'''

INTEGRATION_SOURCE = r'''
#include <assert.h>
#include <sys/param.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

struct adreno8_gpu_level { uint32_t hz, level, bus; };
''' + BOOT_DATA + r'''
static const struct adreno8_gpu_level *adreno8_speeds = adreno8_boot_speeds;
#define os_atomic_load(p, o) (*(p))
#define os_atomic_store(p, v, o) (*(p) = (v))

/* 24 MHz ARM64 timebase (non-1:1) to verify mach_absolute_time -> ns conversion. */
#define NS_TO_TICKS(ns) (((uint64_t)(ns) * 3ull) / 125ull)
static void absolutetime_to_nanoseconds(uint64_t ticks, uint64_t *ns) {
    *ns = (ticks / 3ull) * 125ull + ((ticks % 3ull) * 125ull) / 3ull;
}

static uint64_t clock_ticks = NS_TO_TICKS(100000000ull);
static uint64_t mach_absolute_time(void) { return clock_ticks; }

static bool adreno8_gmu_talks = true, adreno8_hfi_tables_sent = true;
static unsigned adreno8_hfi_seq;
static uint32_t adreno8_speed_now = 1, adreno8_speed_changes, adreno8_speed_asked = 14;
static uint32_t adreno8_gx_count = 15, adreno8_gx_hz[17];
static uint32_t adreno8_bus_rests;
static bool adreno8_bus_resting;
static uint64_t adreno8_retired_total, touched_ticks;
static int32_t gpu_temp_tenths = 450;
static bool gpu_temp_ok = true;
static int batt_temp_c = 25;
static bool perfctl_interactive_mock, gpu_focal_mock;
static bool drain_ok = true, vote_ok = true;
static unsigned drain_calls, vote_calls, unit_sleeps;
static uint32_t last_voted_speed, last_voted_bus;

static bool annibale_gpu_temperature(int32_t *t) { *t = gpu_temp_tenths; return gpu_temp_ok; }
static int annibale_battery_temperature(void) { return batt_temp_c; }
static uint64_t annibale_cpufreq_touched(void) { return touched_ticks; }
bool annibale_perfctl_gpu_interactive_active(uint64_t now) { (void)now; return perfctl_interactive_mock; }
bool annibale_gpu_focal_active(uint64_t now) { (void)now; return gpu_focal_mock; }
static bool adreno8_unit_sleep(void) { unit_sleeps++; return true; }
static bool adreno8_context_drained(const char *what, uint32_t us) {
    (void)what; (void)us; drain_calls++; return drain_ok;
}
static bool adreno8_hfi_send(uint32_t id, const uint32_t *msg, uint32_t words, const char *what) {
    (void)what;
    assert(id == 30 && words == 3 && msg[0] == 1);
    vote_calls++;
    last_voted_speed = msg[1];
    last_voted_bus = msg[2];
    return vote_ok;
}
#define printf(...) ((void)0)
''' + SPEED_FUNCTIONS + "\n" + RECOVERY_FN + r'''
#undef printf

static void init_env(void) {
    adreno8_gx_hz[0] = 0;
    for (unsigned i = 1; i <= 14; i++) {
        adreno8_gx_hz[i] = adreno8_boot_speeds[i - 1].hz;
    }
    adreno8_gx_count = 15;
    adreno8_speed_asked = 14;
    adreno8_hfi_tables_sent = true;
    adreno8_gmu_talks = true;
    adreno8_speed_floor = 1;
    adreno8_touch_ms = 300;
    adreno8_touch_speed = 6;
    adreno8_hurry_speed = 10;
    adreno8_hurries = 0;
    adreno8_hurried = 0;
    adreno8_retired_total = 0;
    adreno8_hfi_reset_for_recovery();
    adreno8_hfi_tables_sent = true;
    adreno8_gmu_talks = true;
    adreno8_speed_changes = 0;
    adreno8_bus_rests = 0;
    clock_ticks = NS_TO_TICKS(1000000000ull);
    touched_ticks = 0;
    gpu_temp_tenths = 450;
    gpu_temp_ok = true;
    batt_temp_c = 25;
    perfctl_interactive_mock = false;
    gpu_focal_mock = false;
    drain_ok = true;
    vote_ok = true;
    drain_calls = vote_calls = unit_sleeps = 0;
}

static void add_busy_ns(uint64_t busy_ns) {
    /* 19.2 MHz always-on ticks: busy_ns = ticks * 10000 / 192 -> ticks = busy_ns * 192 / 10000. */
    adreno8_retired_total += (busy_ns * 192ull + 9999ull) / 10000ull;
}

static void test_hurry_ignored_when_governor_on(void) {
    init_env();
    assert(adreno8_governor == 0u);

    /* Arm hurry while legacy mode is active, then enable governor: hurry must be ignored. */
    adreno8_speed_hurry();
    assert(adreno8_hurries == 1u);
    adreno8_governor = 1u;
    adreno8_speed_hurry();
    assert(adreno8_hurries == 1u); /* ignored while governor is on */

    /* Prime baseline tick, then run a light 100 ms window with touch=0: must stay at speed 1, not jump to hurry=10. */
    adreno8_speed_tick();
    clock_ticks += NS_TO_TICKS(100000000ull);
    add_busy_ns(5000000ull);
    adreno8_speed_tick();
    assert(adreno8_speed_now == 1u && vote_calls == 0u);
}

static void test_hfi_frame_120hz_9ms_and_drop(void) {
    init_env();
    adreno8_governor = 1u;
    adreno8_speed_tick(); /* prime baseline */

    /* Raise to speed 5 (443 MHz) via steady work first. */
    clock_ticks += NS_TO_TICKS(100000000ull);
    add_busy_ns(100000000ull); /* saturated at 160 MHz -> 320 MHz -> speed 3 (342 MHz) */
    adreno8_speed_tick();
    assert(adreno8_speed_now == 3u);

    /* Report a 120 Hz frame taking 9.5 ms at 342 MHz (~3.25M cycles -> ~487 MHz -> speed 6 = 525 MHz). */
    uint64_t base_ns = 1200000000ull;
    uint64_t period_ticks = NS_TO_TICKS(8333333ull);
    uint64_t since_ticks = NS_TO_TICKS(base_ns + 500000ull);
    uint64_t done_ticks = NS_TO_TICKS(base_ns + 10000000ull); /* 9.5 ms */
    uint64_t due_ticks = NS_TO_TICKS(base_ns + 7833333ull);   /* 7.33 ms budget */
    adreno8_speed_frame(since_ticks, done_ticks, due_ticks, period_ticks);
    clock_ticks += NS_TO_TICKS(100000000ull);
    add_busy_ns(50000000ull); /* 50% at 342 MHz -> work=228 MHz, frame=~487 MHz */
    adreno8_speed_tick();
    assert(adreno8_speed_now == 6u && last_voted_bus == adreno8_boot_speeds[5].bus);

    /* Drop workload to light: after ADRENO8_GOV_WINDOWS (3) windows, speed returns to floor (1 = 160 MHz). */
    for (uint32_t w = 0; w < ADRENO8_GOV_WINDOWS; w++) {
        clock_ticks += NS_TO_TICKS(100000000ull);
        add_busy_ns(2000000ull);
        adreno8_speed_tick();
    }
    assert(adreno8_speed_now == 1u);
}

static void test_hfi_idle_pause_and_resume(void) {
    init_env();
    adreno8_governor = 1u;
    adreno8_speed_tick(); /* prime baseline */

    /* Drive GPU to speed 6 (525 MHz) with ~400 MHz demand (busy 75% at 525 MHz -> 525 MHz). */
    adreno8_speed_now = 6u;
    clock_ticks += NS_TO_TICKS(100000000ull);
    add_busy_ns(58000000ull); /* 525 * 580 / 750 = 406 MHz -> speed 5 (443 MHz) */
    adreno8_speed_tick();
    assert(adreno8_speed_now == 5u);

    /* 500 ms idle: adreno8_speed_idle_tick() drops to floor (speed 1) and arms governor pause. */
    clock_ticks += NS_TO_TICKS(500000000ull);
    adreno8_speed_idle_tick();
    assert(adreno8_speed_now == 1u && adreno8_gov_paused && adreno8_gov.resuming);

    /* Next submission arrives only 5 ms later (< 100 ms): wakes immediately at 2 * 406 MHz = 812 MHz -> speed 10 (832 MHz). */
    clock_ticks += NS_TO_TICKS(5000000ull);
    adreno8_speed_tick();
    assert(!adreno8_gov_paused && adreno8_speed_now == 10u);

    /* After 1 active light window, resuming clears and load settles back down. */
    for (uint32_t w = 0; w < ADRENO8_GOV_WINDOWS; w++) {
        clock_ticks += NS_TO_TICKS(100000000ull);
        add_busy_ns(1000000ull);
        adreno8_speed_tick();
    }
    assert(adreno8_speed_now == 1u);

    /* Idle from speed 1 (light prior load) still arms pause -> resumes at >= ResumeKhz (525 MHz = speed 6). */
    clock_ticks += NS_TO_TICKS(500000000ull);
    adreno8_speed_idle_tick();
    assert(adreno8_gov_paused && adreno8_speed_now == 1u);
    clock_ticks += NS_TO_TICKS(5000000ull);
    adreno8_speed_tick();
    assert(adreno8_speed_now == 6u);
}

static void test_hfi_guardrails_under_governor(void) {
    init_env();
    adreno8_governor = 1u;
    adreno8_speed_tick(); /* prime baseline */

    /* Touch boost wakes speed 1 immediately within < 100 ms to adreno8_touch_speed (6 = 525 MHz). */
    clock_ticks += NS_TO_TICKS(10000000ull);
    touched_ticks = clock_ticks;
    adreno8_speed_tick();
    assert(adreno8_speed_now == 6u);

    /* Refused drain prevents speed change. */
    touched_ticks = 0;
    drain_ok = false;
    clock_ticks += NS_TO_TICKS(100000000ull);
    add_busy_ns(95000000ull); /* BusyFull -> wants 1050 MHz (speed 13) */
    adreno8_speed_tick();
    assert(adreno8_speed_now == 6u);
    drain_ok = true;
    clock_ticks += NS_TO_TICKS(100000000ull);
    add_busy_ns(95000000ull);
    adreno8_speed_tick();
    assert(adreno8_speed_now == 13u);

    /* Battery >= 42 C caps at step_floor (3); >= 45 C caps at 1. */
    batt_temp_c = 42;
    clock_ticks += NS_TO_TICKS(100000000ull);
    add_busy_ns(95000000ull);
    adreno8_speed_tick();
    assert(adreno8_speed_now == 3u);
    batt_temp_c = 45;
    clock_ticks += NS_TO_TICKS(100000000ull);
    add_busy_ns(95000000ull);
    adreno8_speed_tick();
    assert(adreno8_speed_now == 1u);
    batt_temp_c = 25;

    /* Floor honored when normal temp, thermal cut (95 C) overrides floor. */
    adreno8_speed_floor = 4u;
    clock_ticks += NS_TO_TICKS(100000000ull);
    add_busy_ns(1000000ull);
    adreno8_speed_tick();
    assert(adreno8_speed_now >= 4u);
    gpu_temp_tenths = 950;
    clock_ticks += NS_TO_TICKS(100000000ull);
    adreno8_speed_tick();
    assert(adreno8_speed_now == 1u);

    /* Recovery resets governor state cleanly. */
    adreno8_hfi_reset_for_recovery();
    assert(adreno8_speed_now == 1u && !adreno8_gov_paused && adreno8_governor_khz(&adreno8_gov) == 0u);
}

int main(void) {
    test_hurry_ignored_when_governor_on();
    test_hfi_frame_120hz_9ms_and_drop();
    test_hfi_idle_pause_and_resume();
    test_hfi_guardrails_under_governor();
    puts("adreno8_hfi.c governor integration tests: PASS");
    return 0;
}
'''


def compile_and_run(name: str, source: str) -> None:
    with tempfile.TemporaryDirectory(prefix=f"adreno8-gov-{name}-") as directory:
        src = Path(directory) / f"{name}.c"
        binary = Path(directory) / name
        src.write_text(source)
        subprocess.run(
            [
                "cc",
                "-std=c11",
                "-Wall",
                "-Wextra",
                "-Werror",
                "-Wno-unused-parameter",
                "-fsanitize=address,undefined",
                "-I",
                str(DEV),
                str(src),
                "-o",
                str(binary),
            ],
            check=True,
        )
        result = subprocess.run([str(binary)], capture_output=True, text=True)
        if result.returncode != 0:
            raise AssertionError(f"{name} failed ({result.returncode}):\n{result.stdout}{result.stderr}")
        print(result.stdout, end="")


def main() -> None:
    assert 'PE_parse_boot_argn("adreno8_governor", &adreno8_governor, sizeof(adreno8_governor))' in COMMON
    assert re.search(
        r"SYSCTL_INT\(_kern_annibale,\s*OID_AUTO,\s*adreno8_governor,\s*CTLFLAG_RW\s*\|\s*CTLFLAG_LOCKED,\s*&adreno8_governor,",
        COMMON,
    )
    compile_and_run("unit", UNIT_SOURCE)
    compile_and_run("integration", INTEGRATION_SOURCE)
    print("adreno8 governor boot-arg, sysctl, unit and integration tests: PASS")


if __name__ == "__main__":
    main()
