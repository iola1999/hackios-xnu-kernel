/* SPDX-License-Identifier: MIT */
/*
 * Cycle-normalized GPU frequency governor (adapted from SM8750 A830Governor).
 * Pure C header with no kernel dependencies so host tests compile it directly.
 *
 * Two rules ask for a clock in kHz, both independent of the clock at which they
 * were measured:
 *  - Work: a window with busy_permille busy time needs khz * busy_permille /
 *    target, or khz * 2 once saturated (>= ADRENO8_GOV_BUSY_FULL).
 *  - Display frame: a frame drawn from since_ns to done_ns at khz took
 *    khz * (done_ns - since_ns) scaled cycles; it asks for the lowest clock
 *    (with 1.1x margin) that hits the first reachable refresh starting at
 *    due_ns, relaxing by one refresh for 1 s after ADRENO8_GOV_LATE_FRAMES
 *    consecutive misses that higher clocks did not rescue.
 * Sparse video frames (>= 1.5 refreshes apart with busy < 500 permille) are
 * budgeted a full refresh and use ADRENO8_GOV_BUSY_SLOW so no clock chases an
 * unachievable cadence.
 *
 * Constants calibrated for K90's 100 ms DCVS tick (each frequency change drains
 * in-flight GPU batches via adreno8_context_drained()):
 *  - ADRENO8_GOV_WINDOWS = 3: 3 x 100 ms = 300 ms max-hold, matching
 *    adreno8_touch_ms (300 ms) and shorter than legacy SPEED_DOWN_NS (500 ms),
 *    preventing single-window oscillation while releasing spikes in 300 ms.
 *  - ADRENO8_GOV_LATE_FRAMES = 16: at 120 Hz up to ~12 pipelined frames can
 *    finish inside one 100 ms window before the first clock raise runs; 16
 *    ensures the governor tries raising the clock at least once before giving
 *    up for ADRENO8_GOV_GIVE_UP_NS (1 s).
 *  - ADRENO8_GOV_SLOW_FRAMES = 8: 8 sparse frames span 133-333 ms (60-24 fps
 *    video on a 120 Hz panel), 1-3 windows.
 *  - ADRENO8_GOV_RESUME_KHZ = 525000: K90 speed 6 (525 MHz, matching
 *    adreno8_touch_speed), delivering ~4.1M cycles within a 120 Hz refresh on
 *    the 1156x2510 panel at GX level 0x50 / DDR row 4.
 *
 * Concurrency: adreno8_governor_window(), adreno8_governor_pause(), and
 * adreno8_governor_khz() run under AnnibaleGPU's lock; adreno8_governor_frame()
 * runs lock-free from the single display presenter thread.
 */
#ifndef _DEV_ADRENO8_GOVERNOR_H
#define _DEV_ADRENO8_GOVERNOR_H

#include <stdbool.h>
#include <stdint.h>

#define ADRENO8_GOV_BUSY_TARGET         750u
#define ADRENO8_GOV_BUSY_SLOW           450u
#define ADRENO8_GOV_BUSY_FULL           900u
#define ADRENO8_GOV_FRAME_MARGIN        1100u
#define ADRENO8_GOV_WINDOWS             3u
#define ADRENO8_GOV_LATE_FRAMES         16u
#define ADRENO8_GOV_SLOW_FRAMES         8u
#define ADRENO8_GOV_RESUME_KHZ          525000u
#define ADRENO8_GOV_GIVE_UP_NS          1000000000ull

struct adreno8_gov_ask {
	uint32_t work;
	uint32_t frame;
};

struct adreno8_governor_state {
	struct adreno8_gov_ask asks[ADRENO8_GOV_WINDOWS];
	uint32_t next;
	bool resuming;
	uint32_t frame;         /* max kHz asked by display frames since last window (atomic) */
	uint32_t late;          /* consecutive late frames a higher clock should have rescued (atomic) */
	uint64_t last;          /* start timestamp (ns) of previous display frame (display thread) */
	uint32_t slow;          /* consecutive sparse frames, capped at ADRENO8_GOV_SLOW_FRAMES (atomic) */
	bool unhurried;         /* sparse frames with <50% GPU busy (atomic) */
	bool deaf;              /* within give-up relaxation window (atomic) */
	uint64_t deaf_until;    /* ns deadline for deaf mode (tick thread) */
};

static inline void
adreno8_governor_reset(struct adreno8_governor_state *g)
{
	for (uint32_t i = 0; i < ADRENO8_GOV_WINDOWS; i++) {
		g->asks[i].work = 0;
		g->asks[i].frame = 0;
	}
	g->next = 0;
	g->resuming = false;
	__atomic_store_n(&g->frame, 0u, __ATOMIC_RELEASE);
	__atomic_store_n(&g->late, 0u, __ATOMIC_RELEASE);
	g->last = 0;
	__atomic_store_n(&g->slow, 0u, __ATOMIC_RELEASE);
	__atomic_store_n(&g->unhurried, false, __ATOMIC_RELEASE);
	__atomic_store_n(&g->deaf, false, __ATOMIC_RELEASE);
	g->deaf_until = 0;
}

static inline void
adreno8_governor_window(struct adreno8_governor_state *g, uint64_t now_ns,
    uint32_t khz, uint32_t busy_permille)
{
	uint32_t frame = __atomic_exchange_n(&g->frame, 0u, __ATOMIC_ACQ_REL);
	uint32_t target, work;
	bool slow;

	g->resuming = false;
	if (__atomic_load_n(&g->late, __ATOMIC_ACQUIRE) >= ADRENO8_GOV_LATE_FRAMES) {
		g->deaf_until = now_ns + ADRENO8_GOV_GIVE_UP_NS;
		__atomic_store_n(&g->late, 0u, __ATOMIC_RELEASE);
		for (uint32_t i = 0; i < ADRENO8_GOV_WINDOWS; i++) {
			g->asks[i].frame = 0;
		}
		frame = 0;
	}
	__atomic_store_n(&g->deaf, now_ns < g->deaf_until, __ATOMIC_RELEASE);
	slow = busy_permille < 500u &&
	    __atomic_load_n(&g->slow, __ATOMIC_ACQUIRE) >= ADRENO8_GOV_SLOW_FRAMES;
	__atomic_store_n(&g->unhurried, slow, __ATOMIC_RELEASE);
	target = slow ? ADRENO8_GOV_BUSY_SLOW : ADRENO8_GOV_BUSY_TARGET;
	if (busy_permille >= ADRENO8_GOV_BUSY_FULL) {
		work = khz > UINT32_MAX / 2u ? UINT32_MAX : khz * 2u;
	} else {
		uint64_t need = (uint64_t)khz * busy_permille / target;
		work = need > UINT32_MAX ? UINT32_MAX : (uint32_t)need;
	}
	g->asks[g->next++ % ADRENO8_GOV_WINDOWS] = (struct adreno8_gov_ask){
		.work = work,
		.frame = frame,
	};
}

static inline void
adreno8_governor_frame(struct adreno8_governor_state *g, uint32_t khz, uint32_t top_khz,
    uint64_t since_ns, uint64_t done_ns, uint64_t due_ns, uint64_t period_ns)
{
	uint64_t dur, cycles, soonest, by, ask;
	uint32_t slow, late, next_late, cur;
	bool apart;

	if (done_ns <= since_ns || period_ns == 0 || top_khz == 0 || khz == 0) {
		return;
	}
	dur = done_ns - since_ns;
	if (dur > UINT64_MAX / khz) {
		return;
	}
	apart = g->last != 0 && since_ns > g->last &&
	    (since_ns - g->last) >= period_ns + period_ns / 2u;
	g->last = since_ns;
	slow = apart ? __atomic_load_n(&g->slow, __ATOMIC_ACQUIRE) + 1u : 0u;
	if (slow > ADRENO8_GOV_SLOW_FRAMES) {
		slow = ADRENO8_GOV_SLOW_FRAMES;
	}
	__atomic_store_n(&g->slow, slow, __ATOMIC_RELEASE);
	if (slow >= ADRENO8_GOV_SLOW_FRAMES &&
	    __atomic_load_n(&g->unhurried, __ATOMIC_ACQUIRE) &&
	    due_ns < since_ns + period_ns) {
		due_ns = since_ns + period_ns;
	}
	cycles = (uint64_t)khz * dur;
	soonest = since_ns + cycles / top_khz + 1u;
	by = __atomic_load_n(&g->deaf, __ATOMIC_ACQUIRE) ? due_ns + period_ns : due_ns;
	if (by < soonest) {
		by += (soonest - by + period_ns - 1u) / period_ns * period_ns;
	}
	late = __atomic_load_n(&g->late, __ATOMIC_ACQUIRE);
	next_late = done_ns <= due_ns ? 0u :
	    (late != 0 || by == due_ns ? late + 1u : 0u);
	if (next_late > ADRENO8_GOV_LATE_FRAMES) {
		next_late = ADRENO8_GOV_LATE_FRAMES;
	}
	__atomic_store_n(&g->late, next_late, __ATOMIC_RELEASE);
	ask = cycles / (by - since_ns);
	ask = ask > UINT64_MAX / ADRENO8_GOV_FRAME_MARGIN ?
	    top_khz : ask * ADRENO8_GOV_FRAME_MARGIN / 1000u;
	if (ask > top_khz) {
		ask = top_khz;
	}
	cur = __atomic_load_n(&g->frame, __ATOMIC_ACQUIRE);
	while ((uint32_t)ask > cur &&
	    !__atomic_compare_exchange_n(&g->frame, &cur, (uint32_t)ask,
	    true, __ATOMIC_RELEASE, __ATOMIC_ACQUIRE)) {
	}
}

/* Clamp overlapping frames to prior completion and ignore frames spanning a clock change. */
static inline void
adreno8_governor_note_frame(struct adreno8_governor_state *g, uint64_t *frame_done,
    uint64_t level_since_ns, uint32_t khz, uint32_t top_khz,
    uint64_t since_ns, uint64_t done_ns, uint64_t due_ns, uint64_t period_ns)
{
	if (since_ns < *frame_done) {
		since_ns = *frame_done;
	}
	if (done_ns > *frame_done) {
		*frame_done = done_ns;
	}
	if (since_ns < level_since_ns) {
		return;
	}
	adreno8_governor_frame(g, khz, top_khz, since_ns, done_ns, due_ns, period_ns);
}

static inline void
adreno8_governor_window_busy(struct adreno8_governor_state *g, uint64_t now_ns,
    uint32_t khz, uint64_t busy_ns, uint64_t span_ns)
{
	uint64_t clamped = busy_ns > span_ns ? span_ns : busy_ns;

	if (span_ns == 0) {
		return;
	}
	adreno8_governor_window(g, now_ns, khz, (uint32_t)(clamped * 1000u / span_ns));
}

/* Arm resume boost after idle: start next burst at max(2 * last_ask, ResumeKhz) until a window closes. */
static inline void
adreno8_governor_pause(struct adreno8_governor_state *g)
{
	g->resuming = true;
}

static inline uint32_t
adreno8_governor_khz(const struct adreno8_governor_state *g)
{
	uint32_t most = 0, doubled;

	for (uint32_t i = 0; i < ADRENO8_GOV_WINDOWS; i++) {
		if (g->asks[i].work > most) {
			most = g->asks[i].work;
		}
		if (g->asks[i].frame > most) {
			most = g->asks[i].frame;
		}
	}
	if (!g->resuming) {
		return most;
	}
	doubled = most > UINT32_MAX / 2u ? UINT32_MAX : most * 2u;
	return doubled > ADRENO8_GOV_RESUME_KHZ ? doubled : ADRENO8_GOV_RESUME_KHZ;
}

static inline uint32_t
adreno8_governor_speed_for_khz(const uint32_t *gx_hz, uint32_t floor, uint32_t top,
    uint32_t want_khz)
{
	uint32_t speed = floor;

	while (speed < top && gx_hz[speed] / 1000u < want_khz) {
		speed++;
	}
	return speed;
}

static inline uint32_t
adreno8_governor_select_speed(const struct adreno8_governor_state *g, const uint32_t *gx_hz,
    uint32_t floor, uint32_t step_floor, uint32_t top,
    bool touch_boost, bool interactive_boost, uint32_t touch_want)
{
	uint32_t want = adreno8_governor_speed_for_khz(gx_hz, floor, top, adreno8_governor_khz(g));

	if (touch_boost && want < touch_want) {
		return touch_want;
	}
	if (interactive_boost && want < step_floor) {
		return step_floor;
	}
	return want;
}

#endif /* _DEV_ADRENO8_GOVERNOR_H */
