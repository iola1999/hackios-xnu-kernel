#!/usr/bin/env python3
"""Compile the real frame-info selector, panel clock and notification code against a simulated panel.

The panel is a TE counter that restarts every PERIOD ticks. Checked: selector 74's outputs stay
inside the caller's buffers with and without fields to offer; a swap is reported at the first
refresh after its flush, less the lead, never in the future; the period converges to the panel's;
every swap is reported once, shown or not; the message is what 23G90's FrameInfoNotifyFunc decodes.
"""
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
KERNEL = ROOT / "xnu/files/iokit/Kernel"

PREFIX = r'''
#include <algorithm>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <vector>
static void IOLog(const char *, ...) {}
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#define NSEC_PER_SEC 1000000000ull
#define NSEC_PER_USEC 1000ull
#define FALSE 0
typedef int IOReturn; typedef int boolean_t; typedef uint64_t io_user_reference_t; typedef uint64_t OSAsyncReference64[8];
enum { kIOReturnSuccess = 0, kIOReturnNoResources = 5, kIOUserNotifyOptionCanDrop = 1 };
struct IOLock { int held; };
static IOLock *IOLockAlloc() { return new IOLock{0}; }
static void IOLockLock(IOLock *l) { assert(l->held++ == 0); }
static void IOLockUnlock(IOLock *l) { assert(--l->held == 0); }
static std::map<std::string, uint32_t> bootargs;
static bool PE_parse_boot_argn(const char *name, void *to, int) {
    if (!bootargs.count(name)) return false;
    memcpy(to, &bootargs[name], 4); return true;
}
/* The panel: TE every PERIOD ticks from tick 1000 on; the counter runs at 59 ticks a count from 2510. */
static const uint64_t PERIOD = 159253, ASLEEP = 777000;
static uint64_t now_ticks = 1000 + 1200 * PERIOD;    /* ten seconds after the start */
static bool counter_dead;
static struct { bool ready; uint32_t intf; uint64_t due; } flip = { true, 1, 0 };
#define FLIP_INTF(n) (0x35000u + 0x1000u * (n))
#define FLIP_INTF_TEAR_COUNT 0x298
#define FLIP_INTF_TEAR_VSYNC 0x288
static uint32_t start_line = 2510;
static uint32_t flip_rd(uint32_t off) {
    switch (off - FLIP_INTF(1)) {
    case 0x288: return 0x00180000u | 59;
    case 0x294: return 2510;
    case 0x298: return counter_dead ? 0 : 2510 + (uint32_t)((now_ticks - 1000) % PERIOD / 59);
    case 0x2a0: return start_line;
    case 0x29c: return 4;
    }
    assert(!"register"); return 0;
}
static uint64_t mach_absolute_time() { return now_ticks; }
static boolean_t ml_set_interrupts_enabled(boolean_t) { return 1; }
static void nanoseconds_to_absolutetime(uint64_t ns, uint64_t *t) { *t = ns * 12 / 625; }
static uint64_t micros(uint64_t t) { return t * 625 / 12 / 1000; }
static uint64_t absolutetime_to_continuoustime(uint64_t t) { return t + ASLEEP; }
static uint64_t continuoustime_to_absolutetime(uint64_t t) { return t - ASLEEP; }
#define FLIP_LATCH_US 40
static uint64_t delayed_until;
static void clock_delay_until(uint64_t t) { delayed_until = t; if (t > now_ticks) now_ticks = t; }
static uint32_t refreshHz() { return 120; }
static uint32_t gTouchLat = 1;
static void annibale_tl(const char *, ...) {}
#define kFBNotifyFrameInfo 3
#define kFBNotifyTypes 8
@DEFS@
@STRUCT@
class IOMobileFramebuffer { public:
    bool fFrameInfoOffered = false; IOLock *fFrameInfoLock = nullptr;
    struct FrameInfo fFrameInfo[FRAME_INFO_SWAPS] = {};
    IOMobileFramebufferUserClient *fFrameInfoClients[FRAME_INFO_CLIENTS] = {};
    void frameInfoStart(void); IOReturn frameInfoClient(IOMobileFramebufferUserClient *, bool);
    void frameInfoRequested(uint32_t, uint64_t); void frameInfoFlushed(uint32_t, uint64_t, uint64_t = 0); void frameInfoDone(uint32_t, uint64_t); void frameInfoHold(uint32_t);
};
struct Message { std::vector<uint64_t> args; };
class IOMobileFramebufferUserClient { public:
    IOMobileFramebuffer *fOwner; IOLock *fLock = IOLockAlloc(); int fTask = 0; bool fClosed = false;
    void *fPorts[kFBNotifyTypes] = {}; uint64_t fCallbacks[kFBNotifyTypes] = {}, fRefcons[kFBNotifyTypes] = {};
    uint32_t fFrameInfoMask = 0; std::vector<Message> got; bool full = false;
    void setAsyncReference64(OSAsyncReference64 ref, void *port, uint64_t cb, uint64_t refcon, int) {
        ref[0] = (uint64_t)port; ref[1] = cb; ref[2] = refcon;
    }
    IOReturn sendAsyncResult64WithOptions(OSAsyncReference64 ref, IOReturn, io_user_reference_t *a, uint32_t n, uint32_t options) {
        assert(fLock->held == 0 && fOwner->fFrameInfoLock->held == 1 && options == kIOUserNotifyOptionCanDrop && ref[1] == 0x1234 && n <= 16);
        if (full) return 1;
        got.push_back({std::vector<uint64_t>(a, a + n)}); return kIOReturnSuccess;
    }
    void frameInfo(uint32_t swap, const uint64_t values[kFBFrameInfoTags]);
    struct Arguments { const uint64_t *scalarInput; uint32_t scalarInputCount; uint64_t *scalarOutput; uint32_t scalarOutputCount;
        void *structureOutput; uint32_t structureOutputSize; };
    IOReturn dispatch(uint32_t selector, Arguments *args);
};
'''

SUFFIX = r'''
enum { kFBMethodSupportedFrameInfo = 74, kFBMethodChangeFrameInfo = 73 };
IOReturn IOMobileFramebufferUserClient::dispatch(uint32_t selector, Arguments *args) {
    const uint64_t *in = args->scalarInput; uint64_t *out = args->scalarOutput;
    switch (selector) {
@BRANCHES@
    default: return -1;
    }
}
typedef IOMobileFramebufferUserClient Client;

static unsigned selector74(Client &c, unsigned fields) {
    const uint64_t sentinel = 0xaaaaaaaaaaaaaaaaull; unsigned scenarios = 0;
    for (uint64_t index : {0ull, 1ull, 2ull, 3ull, ~0ull})
        for (uint32_t capacity : {0u, 1u, 2u, 4u})
            for (uint32_t bytes : {0u, 1u, 63u, 64u, 65u})
                for (bool null_structure : {false, true}) {
                    std::vector<uint64_t> scalars(capacity + 2, sentinel); std::vector<uint8_t> s(bytes + 2, 0x5a);
                    Client::Arguments args = { &index, 1, capacity ? scalars.data() + 1 : nullptr, capacity,
                        null_structure ? nullptr : s.data() + 1, bytes };
                    assert(c.dispatch(74, &args) == kIOReturnSuccess);
                    uint32_t returned = std::min(capacity, 2u); uint64_t at = index < fields ? index : 0;
                    assert(args.scalarOutputCount == returned && args.structureOutputSize == bytes);
                    for (uint32_t i = 0; i < capacity + 2; i++)
                        assert(scalars[i] == (i == 1 && returned > 0 ? fields : i == 2 && returned > 1 ? at : sentinel));
                    assert(s[0] == 0x5a && s[bytes + 1] == 0x5a);
                    if (!null_structure && bytes) {
                        std::string want = fields ? std::string(gFrameInfoNames[at]).substr(0, bytes - 1) : "";
                        assert(want == (char *)s.data() + 1);
                    }
                    scenarios++;
                }
    return scenarios;
}

/* As 23G90's FrameInfoNotifyFunc does: fields by ascending bit, halves joined when bit 31 is set. */
static std::map<std::string, uint64_t> decode(const Message &m, uint32_t *swap) {
    std::map<std::string, uint64_t> out; uint32_t mask = (uint32_t)m.args[0] & 0x7fffffff; size_t at = 2;
    assert((int32_t)m.args[0] < 0); *swap = (uint32_t)m.args[1];
    for (unsigned bit = 0; mask >> bit; bit++) if (mask >> bit & 1) {
        assert(m.args[at] <= UINT32_MAX && m.args[at + 1] <= UINT32_MAX);
        out[gFrameInfoNames[bit]] = m.args[at] | m.args[at + 1] << 32; at += 2;
    }
    assert(at == m.args.size()); return out;
}

static uint64_t next_start(uint64_t t, uint64_t line) { uint64_t e = 1000 + line; return t < e ? e : e + ((t - e) / PERIOD + 1) * PERIOD; }

static unsigned hurries, speed_frames;
static uint64_t sf_since, sf_done, sf_due, sf_period;
static IOLock *sf_lock_check;
extern "C" void adreno8_speed_hurry(void) { hurries++; }
extern "C" void adreno8_speed_frame(uint64_t since, uint64_t done, uint64_t due, uint64_t period) {
    assert(sf_lock_check == nullptr || sf_lock_check->held == 0);
    speed_frames++; sf_since = since; sf_done = done; sf_due = due; sf_period = period;
}

/* near misses: N frames of which every EVERY-th leaves a refresh out, ready AFTER us past the start of that one */
static unsigned near_misses(unsigned n, unsigned every, int after_us, bool meant) {
    static uint64_t taken = 1000 * PERIOD;
    uint64_t kept = fbPanel.period; unsigned before = hurries;
    fbPanel.period = PERIOD; taken += 10 * PERIOD; frame_near_miss(taken - PERIOD / 2, taken, 0);
    for (unsigned i = 1; i <= n; i++) {
        bool miss = every != 0 && i % every == 0;
        taken += miss ? 2 * PERIOD : PERIOD;
        uint64_t ready = miss ? taken - PERIOD + (int64_t)after_us * 96 / 5 : taken - PERIOD / 2;
        frame_near_miss(ready, taken, meant ? taken + PERIOD : taken);
    }
    fbPanel.period = kept;
    return hurries - before;
}

int main() {
    assert(near_misses(200, 0, 0, false) == 0);             /* a frame for every refresh */
    assert(near_misses(200, 6, 1000, false) >= 6);          /* one in six just missed: a faster GPU makes them */
    assert(near_misses(200, 6, 4000, false) == 0);          /* drawn too late for any GPU */
    assert(near_misses(200, 6, -3000, false) == 0);         /* ready in good time: something else held it */
    assert(near_misses(200, 20, 1000, false) == 0);         /* now and then */
    assert(near_misses(200, 1, 1000, true) == 0);           /* 60 frames a second, as asked for */
    assert(near_misses(200, 1, 1000, false) >= 40);
    assert(gFrameInfo == 1 && gFrameInfoLeadUs == 5000);
    bootargs["fb_frameinfo"] = 0;
    IOMobileFramebuffer off; Client idle; idle.fOwner = &off;
    off.frameInfoStart(); assert(!off.fFrameInfoOffered);
    unsigned scenarios = selector74(idle, 0);
    assert(off.frameInfoClient(&idle, true) == kIOReturnSuccess && off.fFrameInfoClients[0] == nullptr);
    off.frameInfoRequested(1, 0); off.frameInfoFlushed(1, 0); off.frameInfoDone(1, 0);

    bootargs["fb_frameinfo"] = 1; bootargs["fb_frameinfo_lead_us"] = 90000;
    IOMobileFramebuffer fb; Client c; c.fOwner = &fb; fb.frameInfoStart();
    assert(fb.fFrameInfoOffered && gFrameInfoLeadUs == FRAME_INFO_LEAD_MAX_US);
    scenarios += selector74(c, kFBFrameInfoTags);
    c.fPorts[3] = &c; c.fCallbacks[3] = 0x1234;
    assert(fb.frameInfoClient(&c, true) == kIOReturnSuccess && fb.frameInfoClient(&c, true) == kIOReturnSuccess);
    assert(fb.fFrameInfoClients[0] == &c && fb.fFrameInfoClients[1] == nullptr);
    uint64_t change[2] = { 3, ~0ull }; Client::Arguments args = { change, 2, nullptr, 0, nullptr, 0 };
    fb.frameInfoRequested(1, 5); fb.frameInfoDone(1, 0); assert(c.got.empty());     /* no field asked for yet */
    assert(c.dispatch(73, &args) == kIOReturnSuccess && c.fFrameInfoMask == 7);

    /* 4000 swaps at uneven times; some draw nothing, some are given up, some are seen taken late. */
    uint32_t swap = 100, seen; uint64_t last = 0;
    for (uint32_t lead_us : {0u, 2500u}) for (uint32_t line : {2510u, 2600u}) {
        gFrameInfoLeadUs = lead_us; start_line = line;
        uint64_t lead = lead_us * 96 / 5, skew = (line - 2510) * 59; c.got.clear();
        for (int i = 0; i < 1000; i++) {
            swap++;
            uint64_t begin = now_ticks, requested = i % 5 ? begin + 160000 : 0;
            fb.frameInfoRequested(swap, requested);
            now_ticks += 40000 + (i * 7919) % 90000;
            uint64_t ready = now_ticks - 30000, taken = 0;
            if (i % 11 == 3) { fb.frameInfoDone(swap, ready); }
            else {
                fb.frameInfoFlushed(swap, ready); taken = next_start(now_ticks, skew);
                now_ticks = taken + (i * 104729) % (2 * PERIOD);        /* the next frame looks up to two refreshes later */
                fb.frameInfoDone(swap, 0);
            }
            assert(c.got.size() == (size_t)i + 1);
            fb.frameInfoDone(swap, 0); assert(c.got.size() == (size_t)i + 1);   /* once */
            auto v = decode(c.got.back(), &seen);
            uint64_t shown = v["Presentation_time"] - ASLEEP;
            assert(seen == swap && v.size() == 3 && shown <= now_ticks);
            assert(v["Requested_presentation"] == (requested ? requested : v["Presentation_time"]));
            assert(v["Last_Fence_or_Event_Time"] == ready + ASLEEP);
            if (i > 100) {
                assert(fbPanel.period > PERIOD - 40 && fbPanel.period < PERIOD + 40);
                uint64_t phase = (shown + lead + PERIOD * 4 - 1000 - skew + 200) % PERIOD;
                assert(phase < 400);                                    /* within 10 us of the panel's start line */
                if (taken) assert(shown + lead + 200 > taken && shown + lead < taken + 200);
            }
            last = shown;
        }
    }
    (void)last;
    /* A frame due at the refresh after the next one waits for the next one to pass; one due at the next does not. */
    gFrameInfoLeadUs = 2500; start_line = 2510;
    for (uint64_t later : {0ull, 1ull, 2ull}) {
        now_ticks = next_start(now_ticks, 0) + 1000; swap++;
        uint64_t next = next_start(now_ticks, 0), began = now_ticks; delayed_until = 0;
        fb.frameInfoRequested(swap, next + later * PERIOD - 48000 + ASLEEP);
        fb.frameInfoHold(swap);
        if (later < 2) assert(delayed_until == 0 && now_ticks == began);
        else assert(now_ticks + 400 > next + 768 && now_ticks < next + 768 + 400);
        fb.frameInfoDone(swap, 0);
    }
    gFrameInfoHold = 0; delayed_until = 0; swap++;
    fb.frameInfoRequested(swap, now_ticks + 4 * PERIOD + ASLEEP); fb.frameInfoHold(swap); fb.frameInfoDone(swap, 0);
    assert(delayed_until == 0); gFrameInfoHold = 1;
    /* B4 governor frame hook: called outside fFrameInfoLock with requested due or taken fallback. */
    sf_lock_check = fb.fFrameInfoLock; speed_frames = 0;
    gFrameInfoLeadUs = 2500; now_ticks = next_start(now_ticks, 0) + 10000; swap++;
    uint64_t req_due = now_ticks + PERIOD - 48000 + ASLEEP;
    fb.frameInfoRequested(swap, req_due);
    fb.frameInfoFlushed(swap, now_ticks, 0); /* since == 0 -> skipped */
    assert(speed_frames == 0);
    fb.frameInfoFlushed(swap, now_ticks, now_ticks - 50000);
    assert(speed_frames == 1 && sf_since == now_ticks - 50000 && sf_done == now_ticks &&
           sf_due == now_ticks + PERIOD && sf_period == fbPanel.period);
    swap++; fb.frameInfoRequested(swap, 0);
    fb.frameInfoFlushed(swap, now_ticks, now_ticks - 40000);
    assert(speed_frames == 2 && sf_since == now_ticks - 40000 && sf_done == now_ticks &&
           sf_due == flip.due && sf_period == fbPanel.period);
    fb.frameInfoDone(swap, 0); sf_lock_check = nullptr; gFrameInfoLeadUs = 0;
    /* A flush reported at once, its refresh still to come: the one before is on the panel. */
    gFrameInfoLeadUs = 0; start_line = 2510; now_ticks = next_start(now_ticks, 0) + 1000; swap++;
    fb.frameInfoRequested(swap, 0); fb.frameInfoFlushed(swap, now_ticks); fb.frameInfoDone(swap, 0);
    assert(decode(c.got.back(), &seen)["Presentation_time"] <= now_ticks + ASLEEP);
    /* Without the counter: the time at which the flush was seen to be taken. */
    counter_dead = true; swap++; fb.frameInfoRequested(swap, 0); fb.frameInfoFlushed(swap, now_ticks); fb.frameInfoDone(swap, 0);
    assert(decode(c.got.back(), &seen)["Presentation_time"] == now_ticks + ASLEEP); counter_dead = false;
    /* One field; a full queue; stopped at run time; closed. */
    size_t n = c.got.size(); change[1] = 2; c.dispatch(73, &args); swap++;
    fb.frameInfoRequested(swap, 9); fb.frameInfoDone(swap, 0); auto one = decode(c.got.back(), &seen);
    assert(one.size() == 1 && one["Requested_presentation"] == 9 && c.got.size() == n + 1);
    c.full = true; swap++; fb.frameInfoRequested(swap, 9); fb.frameInfoDone(swap, 0); assert(gFrameInfoUnsent == 1); c.full = false;
    gFrameInfo = 0; swap++; fb.frameInfoRequested(swap, 9); fb.frameInfoDone(swap, 0); gFrameInfo = 1;
    assert(fb.frameInfoClient(&c, false) == kIOReturnSuccess && fb.fFrameInfoClients[0] == nullptr);
    swap++; fb.frameInfoRequested(swap, 9); fb.frameInfoDone(swap, 0); assert(c.got.size() == n + 1);
    Client more[FRAME_INFO_CLIENTS + 1];
    for (unsigned i = 0; i <= FRAME_INFO_CLIENTS; i++)
        assert(fb.frameInfoClient(&more[i], true) == (i < FRAME_INFO_CLIENTS ? kIOReturnSuccess : kIOReturnNoResources));
    printf("frame info: %u selector 74 scenarios, 4000 swaps on a simulated panel passed\n", scenarios);
}
'''


def between(text, start, end):
    at = text.index(start)
    return text[at:text.index(end, at)]


def main():
    main_source = (KERNEL / "MiniIOMobileFramebuffer.cpp").read_text()
    client = (KERNEL / "MiniFramebufferUserClient.inc").read_text()
    prefix = PREFIX.replace("@DEFS@", between(main_source, "enum { kFBFrameInfoPresented", "#define FRAME_TIMES"))
    prefix = prefix.replace("@STRUCT@", between(main_source, "class IOMobileFramebufferUserClient;", "struct RowJob;"))
    suffix = SUFFIX.replace("@BRANCHES@", between(client, "\tcase kFBMethodChangeFrameInfo:", "\tcase kFBMethodRequestPowerChange:") +
                            between(client, "\tcase kFBMethodSupportedFrameInfo:", "\tcase kFBMethodGetBlock:"))
    with tempfile.TemporaryDirectory(prefix="frame-info-") as directory:
        source, binary = Path(directory) / "frame-info.cc", Path(directory) / "frame-info"
        source.write_text(prefix + (KERNEL / "MiniFramebufferFrameInfo.inc").read_text() + suffix)
        subprocess.run(["clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter", "-O1",
                        "-fsanitize=address,undefined", str(source), "-o", str(binary)], check=True)
        subprocess.run([str(binary)], check=True, timeout=30)


if __name__ == "__main__":
    main()
