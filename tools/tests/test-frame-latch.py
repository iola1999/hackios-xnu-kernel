#!/usr/bin/env python3
"""Compile the real framebuffer time conversion and latch routines with a mocked 19.2 MHz clock."""
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
FB = ROOT / "xnu/files/iokit/Kernel/MiniIOMobileFramebuffer.cpp"
FLIP = ROOT / "xnu/files/iokit/Kernel/MiniFramebufferFlip.inc"


def function(source, name):
    marker = source.index(f"\n{name}(")
    start = source.rfind("\n", 0, marker) + 1
    brace = source.index("{", marker)
    depth = 0
    for at in range(brace, len(source)):
        if source[at] == "{":
            depth += 1
        elif source[at] == "}":
            depth -= 1
            if depth == 0:
                return source[start:at + 1]
    raise AssertionError(f"unterminated function {name}")


fb = FB.read_text()
flip = FLIP.read_text()
routines = "\n\n".join([
    function(fb, "micros"),
    function(flip, "flip_note_taken"),
    function(flip, "flip_look_again"),
    function(flip, "flip_taken"),
    function(flip, "flip_latch"),
    function(flip, "flip_program").replace("__builtin_arm_dsb(0xf)", "__atomic_thread_fence(__ATOMIC_SEQ_CST)"),
    function(flip, "flip_restore_autorefresh"),
    function(flip, "flip_resume_probe_locked"),
    function(flip, "flip_target"),
    function(flip, "flip_probe_autorefresh").replace(" = false)", ")").replace(
        "flip_refresh_sample{}", "(struct flip_refresh_sample){0}"),
    function(flip, "MiniIOMobileFramebufferQuiesce").replace('extern "C"', "static"),
])

limits = "".join(line + "\n" for line in flip.splitlines() if line.startswith(
    ("#define FLIP_WATCH_MS", "#define FLIP_LATCH_US", "#define FLIP_LATE_US")))

test = r'''
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
static inline void IOLog(const char *format, ...) { (void)format; }
#define NSEC_PER_USEC 1000ull
#define NSEC_PER_MSEC 1000000ull

#define FLIP_CTL(n) (0x15000u + 0x1000u * (n))
#define FLIP_CTL_FLUSH 0x018u
#define FLIP_CTL_START 0x01cu
#define FLIP_INTF(n) (0x34000u + 0x1000u * (n))
#define FLIP_INTF_FRAME_COUNT 0xacu
#define FLIP_INTF_TEAR_VSYNC 0x288u
#define FLIP_INTF_AUTOREFRESH 0x2b4u
#define FLIP_MDP 0x1000u
#define FLIP_PIPES 1u
#define FLIP_SSPP_SRC0_ADDR 0x14u
#define SSPP_ADDRESS (FLIP_MDP + 0x4000u + FLIP_SSPP_SRC0_ADDR)
static const struct { uint32_t base; } flipPipe[FLIP_PIPES] = {{0x4000u}};

static struct {
    uint32_t ctl, flush, intf, pending_swap, taken_frame, pipes, offset[FLIP_PIPES];
    uint64_t taken;
    bool taken_valid, ready, pending, needStart;
    uint64_t late, due, pa[2];
    unsigned shown, bytes;
    uint8_t *va[2];
    uint32_t probe_auto, probe_te;
    uint64_t probe_deadline;
    uintptr_t dispcc;
    void *probe_timer;
} flip;
static uint64_t now_ticks;
static uint32_t hardware_flush, hardware_frame;
static uint32_t hardware_te, hardware_auto, hardware_address, next_address;
static int clear_after = -1, new_flush_after = -1;
static bool frame_running, restore_rejected, address_rejected, scanout_reset;

#define DSI_STATUS 0x8u
#define DSI_STATUS_DMA_BUSY 2u
#define DSI_TPG_CTRL 0x15cu
enum { DCS_OFF, DCS_READY };
static struct { uint64_t dsi; int state; uint32_t sent; int call; } dcs;
static uint32_t dma, tpg, brightness_wanted, brightness_retries;
static uint32_t dcs_rd(uint32_t off) { return off == DSI_STATUS ? dma : tpg; }
static uint32_t MiniIOMobileFramebufferDCSWanted(void) { return brightness_wanted; }
static void thread_call_enter(int call) { assert(call == dcs.call); brightness_retries++; }

uint64_t mach_absolute_time(void) { return now_ticks; }
void absolutetime_to_nanoseconds(uint64_t ticks, uint64_t *ns) { *ns = ticks * 625 / 12; }
void delay(uint32_t us) {
    now_ticks += us * 96 / 5;
    if (frame_running && (hardware_auto & 0x80000000u))
        hardware_frame++;
}
void IOSleep(uint32_t ms) { now_ticks += ms * 19200; }
static void nanoseconds_to_absolutetime(uint64_t ns, uint64_t *ticks) { *ticks = ns * 12 / 625; }
static uint64_t slept_until;
static void clock_delay_until(uint64_t ticks) { slept_until = ticks; if (ticks > now_ticks) now_ticks = ticks; }
static uint64_t fbd_scanout_base(uint64_t splash) { return splash; }

static uint32_t flip_rd(uint32_t off)
{
    if (off == FLIP_INTF(flip.intf) + FLIP_INTF_FRAME_COUNT)
        return hardware_frame;
    if (off == FLIP_INTF(flip.intf) + FLIP_INTF_AUTOREFRESH)
        return hardware_auto;
    if (off == FLIP_INTF(flip.intf) + FLIP_INTF_TEAR_VSYNC)
        return hardware_te;
    if (off == SSPP_ADDRESS)
        return hardware_address;
    if (off == FLIP_MDP)
        return 0xc0000000u;
    if (off == FLIP_INTF(flip.intf))
        return 0;
    assert(off == FLIP_CTL(flip.ctl) + FLIP_CTL_FLUSH);
    if (clear_after > 0 && --clear_after == 0) {
        hardware_flush = 0;
        if (!address_rejected)
            hardware_address = next_address;
    }
    return hardware_flush;
}

static void flip_wr(uint32_t off, uint32_t value)
{
    if (off == FLIP_INTF(flip.intf) + FLIP_INTF_TEAR_VSYNC)
        hardware_te = value;
    else if (off == SSPP_ADDRESS)
        next_address = value;
    else if (off == FLIP_CTL(flip.ctl) + FLIP_CTL_FLUSH) {
        hardware_flush = value;
        clear_after = new_flush_after;
    }
    else {
        assert(off == FLIP_INTF(flip.intf) + FLIP_INTF_AUTOREFRESH);
        if (!restore_rejected)
            hardware_auto = value;
    }
}

static bool flip_resume_probe_locked(const char *reason, bool retry_brightness, bool at_once);
static bool flip_resume_probe(const char *reason) { return flip_resume_probe_locked(reason, true, false); }
static struct { bool paused; } still;
static struct { bool routed; } fbs;
static bool direct, handed_back;
static unsigned panel_wakes, panel_rates;
static void panel_wake(bool at_once) { (void)at_once; panel_wakes++; }
static void panel_rate(bool slow) { assert(!slow); panel_rates++; }
static bool fbd_active(void) { return direct; }
static bool fbd_quiesce(bool poweroff) { assert(!poweroff); handed_back = true; return true; }
static void annibale_tl(const char *format, ...) { (void)format; }

#define DCS_PANEL_MIN 5u
#define NSEC_PER_SEC 1000000000ull
#define FLIP_AUTOREFRESH_ENABLE 0x80000000u
#define FLIP_DISP_GDSCR 0u
#define FLIP_DISP_AHB_CBCR 4u
#define FLIP_DISP_MDP_CBCR 8u
struct flip_refresh_sample { uint32_t frames, mdp_frames, busy; };
static struct { bool ready; } dim;
static struct { bool active; } dpuScale;
static uint32_t panel_values[4];
static unsigned panel_writes, panel_sleeps;
static bool dcs_write(uint32_t value, bool log)
{
    (void)log;
    panel_values[panel_writes++] = dcs.sent = value;
    return true;
}
static void panel_sleep(void) { panel_sleeps++; }
static void *thread_call_allocate(void (*call)(void), void *arg) { (void)arg; return (void *)call; }
static void flip_probe_timeout(void) {}
static void thread_call_enter_delayed(void *call, uint64_t at) { (void)call; (void)at; }
static void clock_interval_to_deadline(uint32_t n, uint64_t scale, uint64_t *at) { *at = now_ticks + n * scale; }
static struct flip_refresh_sample flip_sample_refresh(uint32_t base)
{
    (void)base;
    return (struct flip_refresh_sample){1, 1, 0};
}
static bool flip_pause_refresh(uint32_t refresh)
{
    flip.probe_auto = refresh;
    hardware_auto = refresh & ~FLIP_AUTOREFRESH_ENABLE;
    return true;
}
static bool dim_quiesce(void) { return true; }
static bool flip_dpu_scale_restore(bool poweroff) { (void)poweroff; return false; }
static void loader_set_scanout_pa(uint64_t pa) { assert(pa == 0); scanout_reset = true; }
''' + limits + routines + r'''

static void reset(void)
{
    flip = (typeof(flip)){ .flush = 1, .intf = 1 };
    now_ticks = 0;
    hardware_flush = 1;
    hardware_frame = 42;
    hardware_te = hardware_auto = 0;
    clear_after = new_flush_after = -1;
    frame_running = restore_rejected = address_rejected = scanout_reset = false;
    dcs = (typeof(dcs)){ .dsi = 1, .state = DCS_READY };
    dma = tpg = 0;
    brightness_wanted = brightness_retries = 0;
}

int main(void)
{
    /* 19.2 MHz: 19200 ticks are 1 ms. The production helper must convert absolute time, then divide ns by 1000. */
    assert(micros(19200) == 1000);
    assert(micros(19) == 0 && micros(20) == 1);

    uint8_t front, back;
    reset();
    flip.ready = true;
    flip.pending = true;
    flip.shown = 1;
    flip.va[0] = &front;
    flip.va[1] = &back;
    flip.pending_swap = 17;
    assert(flip_target(&back) == NULL);
    assert(flip.pending && flip.late == 1 && flip.pending_swap == 17);
    clear_after = 2;
    assert(flip_target(&back) == &front);
    assert(!flip.pending && flip.taken_valid && flip.pending_swap == 17);

    flip.probe_auto = 0x80000001u;
    flip.probe_te = 0x0018003bu;
    flip.probe_deadline = now_ticks + 19200;
    hardware_auto = 1;
    dcs.sent = 5;
    brightness_wanted = 573;
    restore_rejected = true;
    assert(flip_target(&back) == NULL);
    assert(flip.probe_auto == 0x80000001u && hardware_auto == 1 && brightness_retries == 0);
    restore_rejected = false;
    assert(flip_target(&back) == &front);
    assert(hardware_auto == 0x80000001u && hardware_te == 0x0018003bu);
    assert(flip.probe_auto == 0 && flip.probe_deadline == 0);
    assert(brightness_retries == 1);

    reset();
    assert(flip_resume_probe_locked("manual", true, false) && hardware_auto == 0);
    flip.probe_auto = 0x80000001u;
    flip.probe_te = 0x0018003bu;
    hardware_auto = 1;
    restore_rejected = true;
    /* A failed pause can still own the original register values without a timer. */
    assert(!flip_resume_probe_locked("manual", true, false) && flip.probe_auto == 0x80000001u);
    restore_rejected = false;
    assert(flip_resume_probe_locked("manual", true, false) && flip.probe_auto == 0);
    assert(hardware_auto == 0x80000001u && hardware_te == 0x0018003bu);

    enum { OK, BUSY_DMA, BUSY_TPG, OLD_FLUSH, NEW_FLUSH, WRONG_ADDRESS, NO_REFRESH, NO_FRAMES };
    for (unsigned outcome = OK; outcome <= NO_FRAMES; outcome++) {
        reset();
        panel_wakes = panel_rates = 0;
        front = 11;
        back = 22;
        flip.ready = flip.pending = true;
        flip.shown = 1;
        flip.pipes = 1;
        flip.pa[0] = 0x1000;
        flip.pa[1] = 0x2000;
        hardware_address = next_address = flip.pa[1];
        flip.bytes = 1;
        flip.va[0] = &front;
        flip.va[1] = &back;
        flip.probe_auto = 0x80000001u;
        flip.probe_te = 0x0018003bu;
        flip.probe_deadline = 19200;
        hardware_auto = 1;
        dcs.sent = 5;
        brightness_wanted = 573;
        dma = outcome == BUSY_DMA ? DSI_STATUS_DMA_BUSY : 0;
        tpg = outcome == BUSY_TPG ? 1 : 0;
        clear_after = outcome == OLD_FLUSH ? -1 : 1;
        new_flush_after = outcome == NEW_FLUSH ? -1 : 2;
        address_rejected = outcome == WRONG_ADDRESS;
        restore_rejected = outcome == NO_REFRESH;
        frame_running = outcome != NO_FRAMES;
        assert(MiniIOMobileFramebufferQuiesce() == (outcome == OK));
        assert(scanout_reset == (outcome == OK));
        assert(flip.ready == (outcome != OK));
        assert(brightness_retries == 0);
        if (outcome == OK)
            assert(front == 22 && hardware_address == flip.pa[0] && flip.shown == 0);
        if (outcome == BUSY_DMA || outcome == BUSY_TPG || outcome == OLD_FLUSH || outcome == NO_REFRESH)
            assert(front == 11 && next_address == flip.pa[1]);
        assert((panel_wakes != 0) == (outcome != BUSY_DMA && outcome != BUSY_TPG) && panel_rates == panel_wakes);
    }

    /* A picture that stood still, on the window server's own surface: the refresh back, then fb_direct hands the pipes back. */
    reset();
    flip.ready = still.paused = direct = true;
    flip.probe_auto = 0x80000001u;
    hardware_auto = 1;
    brightness_wanted = 573;
    clear_after = 1;
    assert(MiniIOMobileFramebufferQuiesce());
    assert(!still.paused && hardware_auto == 0x80000001u && brightness_retries == 0 && handed_back && !flip.ready && scanout_reset);
    direct = false;

    /* The screen goes off: iOS's fade can end above the panel's least, and only from there does the panel sleep. */
    static const uint32_t display_clock[3] = {0x80000000u, 0, 0};
    for (unsigned last = 5; last <= 51; last += 46) {
        reset();
        flip.ready = true;
        flip.dispcc = (uintptr_t)display_clock;
        hardware_auto = 0x80000001u;
        hardware_flush = 0;
        dcs.sent = last;
        panel_writes = panel_sleeps = 0;
        assert(flip_probe_autorefresh(0, true) == 0);
        assert(panel_sleeps == 1 && hardware_auto == 1 && dcs.sent == DCS_PANEL_MIN && panel_writes == (last != 5));
    }
    /* With a brightness still asked for, nothing is written over it and the refresh goes on. */
    reset();
    flip.ready = true;
    flip.dispcc = (uintptr_t)display_clock;
    hardware_auto = 0x80000001u;
    hardware_flush = 0;
    dcs.sent = brightness_wanted = 573;
    panel_writes = panel_sleeps = 0;
    assert(flip_probe_autorefresh(0, true) == EBUSY && panel_writes == 0 && panel_sleeps == 0 && dcs.sent == 573);

    reset();
    flip.pending_swap = 77;
    clear_after = 3;
    assert(flip_taken(500, false));
    assert(flip.taken_valid && flip.taken_frame == 42);
    assert(micros(flip.taken) == 100);   /* two 50 us polls before the third read observed clear */
    uint32_t swap = 0, frame = 0;
    uint64_t at = 0;
    assert(flip_latch(&swap, &at, &frame));
    assert(swap == 77 && at == flip.taken && frame == 42);
    assert(!flip_latch(&swap, &at, &frame));

    reset();
    flip.pending_swap = 88;
    flip.taken = 123456;
    assert(!flip_taken(120, false));
    assert(!flip.taken_valid && flip.taken == 123456);   /* a timeout must not manufacture a latch */
    assert(!flip_latch(&swap, &at, &frame));

    /* A flush whose refresh is known: asleep until just after it, then the time of the latch; soon after while it is
     * late, and every FLIP_WATCH_MS when nothing is known. */
    reset();
    flip.pending = true;
    flip.due = 96000;                    /* 5 ms */
    clear_after = 2;
    assert(flip_taken(50000, true));
    assert(slept_until == 96000 + FLIP_LATCH_US * 96 / 5 && flip.taken >= 96000 && micros(flip.taken) < 5100);
    now_ticks = 96000 + 19200;
    assert(flip_look_again() == now_ticks + 4 * (FLIP_LATCH_US * 96 / 5));
    now_ticks = 96000 + 30 * 19200;
    assert(flip_look_again() == now_ticks + FLIP_WATCH_MS * 19200);
    flip.due = 0;
    assert(flip_look_again() == now_ticks + FLIP_WATCH_MS * 19200);

    reset();
    hardware_flush = 0;
    now_ticks = 19200;
    assert(flip_taken(50000, true));
    assert(micros(flip.taken) == 1000 && flip.taken_valid);

    puts("framebuffer latch: timestamp, resume and boot scanout handoff: ok");
    return 0;
}
'''

with tempfile.TemporaryDirectory(prefix="frame-latch-") as directory:
    source = Path(directory) / "latch.c"
    executable = Path(directory) / "latch"
    source.write_text(test)
    subprocess.run(["cc", "-std=gnu11", "-Wall", "-Werror", "-O2", str(source), "-o", str(executable)], check=True)
    subprocess.run([str(executable)], check=True)
