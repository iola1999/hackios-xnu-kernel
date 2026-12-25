#!/usr/bin/env python3
"""Check how the AWDL dwells give way to the joined network (wifi/lx/src/lx_awdl_pace.h, lx_awdl.c).

The first part is the rule alone: when the station's traffic counts as busy, and the gap for each state of the peers.
The second runs next_channel() of lx_awdl.c over the pinned protocol source with a clock of its own, next to the
choice made before there was a gap: an idle network and a running transfer must get the very same dwells.
"""
from pathlib import Path
import re
import subprocess
import tempfile

root = Path(__file__).resolve().parents[2]
revision = re.search(r"^AWDL_REV=(\w+)$", (root / "tools/mk-ath12k.sh").read_text(), re.M).group(1)
awdl = root / "xnu-deps/build/ath12k/awdl" / revision
if not (awdl / "nw_awdl_proto.c").is_file():
    print("SKIP: run tools/mk-ath12k.sh fetch first")
    raise SystemExit(77)

source = (root / "wifi/lx/src/lx_awdl.c").read_text()
begin = source.index("static unsigned\nnetwork_gap_ms(")
choice = source[begin:source.index("int\nlx_awdl_listen(", begin)]

fixture = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "nw_awdl_proto.h"
#include "lx_awdl_pace.h"
#define ETH_ALEN 6
#define min(a, b) ((a) < (b) ? (a) : (b))
#define max(a, b) ((a) > (b) ? (a) : (b))
struct channel { unsigned center_freq; };
struct lx_radio {
	struct nw_awdl_proto *awdl_proto;
	struct lx_awdl_pace awdl_pace;
	struct { struct { struct channel *chan; } def; } *channel;
	unsigned sent, received;
};
static uint64_t clock_us, rate, carried, queue_at;
static bool yielding;
static struct lx_radio *traffic;
static uint64_t lx_os_nanoseconds(void) { return clock_us * 1000; }
static bool lx_os_awdl_yield(void) { return yielding; }
static bool lx_os_awdl_pending(void) { return queue_at && clock_us >= queue_at; }
static void pass(uint64_t us) {
	clock_us += us;
	carried += us * rate;
	traffic->received += carried / 1000000;
	carried %= 1000000;
}
static void lx_pause_ms(unsigned ms) { assert(ms && ms <= 64); pass(ms * 1000); }
""" + choice + r"""
/* next_channel() as it was: always the next shared slot */
static unsigned
at_once(struct lx_radio *radio, unsigned previous)
{
	struct nw_awdl_proto *proto = radio->awdl_proto;
	unsigned home = radio->channel->def.chan->center_freq;
	if (!proto->has_master_sync) {
		lx_pause_ms(64);
		unsigned alternate = previous == 2437 ? 5745 : 2437;
		return alternate == home ? previous : alternate;
	}
	uint64_t now = lx_os_nanoseconds() / 1000, target = now + NW_AWDL_SLOT_US - nw_awdl_proto_slot_offset_us(proto, now);
	for (unsigned i = 0; i < NW_AWDL_CHANSEQ_LEN; i++, target += NW_AWDL_SLOT_US) {
		unsigned freq = nw_awdl_proto_current_freq_mhz(proto, (target + 1000) / 1000);
		if (freq == home || (freq != 2437 && freq != 5745) || target < now + 47000) continue;
		while (target > now + 36000) {
			lx_pause_ms(min(32u, (unsigned)((target - 35000 - now) / 1000)));
			now = lx_os_nanoseconds() / 1000;
		}
		return freq;
	}
	return 0;
}

enum { NO_PEER, SYNCED, WEAK };                 /* WEAK: heard, but too faint to take the slot clock from */
struct run {
	unsigned home; int peer; uint64_t rate;
	bool before, open, timed_by_us;
	uint64_t gone_us, queue_us;             /* when the peer falls silent; when a frame is queued */
	unsigned hears;                         /* the peer is heard in one of so many dwells */
};
struct result { unsigned dwells, on_2437, expired; uint64_t away_us, longest_us, start[4096]; };

static struct result
simulate(struct run run)
{
	static struct nw_awdl_proto proto;
	static struct result result;
	static const uint8_t self[6] = { 2, 0, 0, 0, 0, 1 }, other[6] = { 2, 0, 0, 0, 0, 2 };
	struct channel home = { run.home };
	struct lx_radio radio = { .awdl_proto = &proto };
	__typeof__(*radio.channel) channel = { .def.chan = &home };
	const uint64_t origin = 1000000000, end = origin + 60000000;

	radio.channel = &channel;
	traffic = &radio;
	memset(&result, 0, sizeof(result));
	clock_us = origin; rate = run.rate; carried = 0; queue_at = run.queue_us ? origin + run.queue_us : 0;
	assert(!nw_awdl_proto_init(&proto, self, clock_us / 1000));
	nw_awdl_proto_set_enabled(&proto, true, NW_AWDL_OPER_MODE_AUTO, clock_us / 1000);
	nw_awdl_proto_set_country(&proto, "CN");
	if (run.peer != NO_PEER) {
		struct nw_awdl_peer *peer = &proto.peers[0];
		proto.peer_count = 1;
		proto.has_master_sync = run.peer == SYNCED;
		peer->in_use = peer->has_election = true;
		peer->last_seen_ms = clock_us / 1000;
		memcpy(peer->mac, other, 6);
		memcpy(peer->election.sync_addr, run.timed_by_us ? self : other, 6);
	}
	/* three seconds of traffic before the first dwell */
	for (unsigned i = 0; i < 12; i++) { network_gap_ms(&radio); pass(250000); }
	unsigned frequency = run.home == 2437 ? 5745 : 2437;
	uint64_t ended = clock_us;
	while (clock_us < end) {
		if (run.open) lx_awdl_pace_open(&radio.awdl_pace, clock_us / 1000);
		frequency = run.before ? at_once(&radio, frequency) : next_channel(&radio, frequency, ended);
		assert(frequency && frequency != run.home);
		pass(35000);                            /* the radio is retuned, */
		uint64_t began = clock_us;
		if (run.peer == SYNCED) {               /* in the slot that was chosen, */
			assert(nw_awdl_proto_current_freq_mhz(&proto, clock_us / 1000 + 3) == frequency);
			assert(nw_awdl_proto_slot_offset_us(&proto, clock_us + 2000) < 6000);
		}
		pass(56000);                            /* and stays there */
		if (result.dwells) result.longest_us = max(result.longest_us, began - result.start[result.dwells - 1]);
		result.start[result.dwells++] = began;
		result.on_2437 += frequency == 2437;
		result.away_us += 56000;
		if (proto.peers[0].in_use && result.dwells % run.hears == 0 && (!run.gone_us || clock_us < origin + run.gone_us)) {
			proto.peers[0].last_seen_ms = clock_us / 1000;
		}
		pass(3000);
		ended = clock_us;
		result.expired += nw_awdl_proto_expire_peers(&proto, clock_us / 1000);
		if (run.gone_us && !run.before && result.expired) break;
	}
	return result;
}

static void
same(struct run run, const char *what)
{
	static struct result now, before;
	now = simulate(run);
	run.before = true;
	before = simulate(run);
	assert(now.dwells == before.dwells && !memcmp(now.start, before.start, sizeof(now.start)));
	printf("%s: %u dwells in 57 s, as before\n", what, now.dwells);
}

int main(void) {
	struct lx_awdl_pace pace = {};
	struct lx_awdl_peers none = {}, one = { .count = 1 };
	uint64_t t = 5000;

	/* the first look only notes the count; a window shorter than 250 ms says nothing */
	lx_awdl_pace_traffic(&pace, t, 1000000);
	assert(!pace.busy_until_ms);
	lx_awdl_pace_traffic(&pace, t + 249, 1100000);
	assert(!pace.busy_until_ms && pace.frames == 1000000);
	/* 9 frames in 250 ms are below 40 a second, 10 are not */
	lx_awdl_pace_traffic(&pace, t += 250, 1000009);
	assert(lx_awdl_pace_gap(&pace, t, &one) == 0);
	lx_awdl_pace_traffic(&pace, t += 250, 1000019);
	assert(lx_awdl_pace_gap(&pace, t, &one) == LX_AWDL_PEER_GAP_MS && lx_awdl_pace_gap(&pace, t, &none) == LX_AWDL_ALONE_GAP_MS);
	/* once busy, 10 a second keep it so; below that it ends 2 s after the last busy window, not in between */
	uint32_t frames = 1000019;
	for (unsigned i = 0; i < 40; i++) lx_awdl_pace_traffic(&pace, t += 300, frames += 3);
	assert(lx_awdl_pace_gap(&pace, t, &one));
	for (unsigned i = 0; i < 7; i++) {
		lx_awdl_pace_traffic(&pace, t += 250, frames += 2);
		assert(lx_awdl_pace_gap(&pace, t, &one));
	}
	lx_awdl_pace_traffic(&pace, t += 250, frames += 2);
	assert(!lx_awdl_pace_gap(&pace, t, &one));
	/* ... and 10 a second do not start it again */
	for (unsigned i = 0; i < 20; i++) lx_awdl_pace_traffic(&pace, t += 300, frames += 3);
	assert(!lx_awdl_pace_gap(&pace, t, &one));
	/* a new join counts from 0: no huge difference, no busy network */
	lx_awdl_pace_traffic(&pace, t += 250, 5);
	assert(!lx_awdl_pace_gap(&pace, t, &one) && pace.frames == 5);
	/* long between two looks: the rate, not the number, decides */
	lx_awdl_pace_traffic(&pace, t += 60000, 605);
	assert(!lx_awdl_pace_gap(&pace, t, &one));
	lx_awdl_pace_traffic(&pace, t += 1000, 1605);
	assert(lx_awdl_pace_gap(&pace, t, &one) == LX_AWDL_PEER_GAP_MS);

	/* what lifts the gap */
	one.sending = true;
	assert(!lx_awdl_pace_gap(&pace, t, &one));
	one.sending = false; one.timed_by_us = true;
	assert(!lx_awdl_pace_gap(&pace, t, &one));
	one.timed_by_us = false; one.unheard_ms = LX_AWDL_UNHEARD_MS - 1;
	assert(lx_awdl_pace_gap(&pace, t, &one));
	one.unheard_ms++;
	assert(!lx_awdl_pace_gap(&pace, t, &one));
	one.unheard_ms = 0;
	lx_awdl_pace_open(&pace, t);
	pace.busy_until_ms = t + 10000;
	assert(!lx_awdl_pace_gap(&pace, t + LX_AWDL_OPEN_MS - 1, &one) && !lx_awdl_pace_gap(&pace, t + LX_AWDL_OPEN_MS - 1, &none));
	assert(lx_awdl_pace_gap(&pace, t + LX_AWDL_OPEN_MS, &one));
	/* two whole periods of every shared slot are left to hear a peer before it expires */
	assert(LX_AWDL_UNHEARD_MS + 2 * NW_AWDL_SLOT_US * NW_AWDL_CHANSEQ_LEN / 1000 < NW_AWDL_PEER_EXPIRY_MS);

	/* nothing on the network, or a transfer under way: every dwell where it was */
	static const unsigned homes[] = { 5200, 5745, 2437 };
	for (unsigned i = 0; i < 3; i++) {
		same((struct run){ .home = homes[i], .peer = SYNCED, .hears = 1 }, "idle, synced peer");
		same((struct run){ .home = homes[i], .peer = NO_PEER, .hears = 1 }, "idle, nobody");
		same((struct run){ .home = homes[i], .peer = SYNCED, .rate = 5000, .open = true, .hears = 1 }, "busy, AWDL transfer");
		same((struct run){ .home = homes[i], .peer = SYNCED, .rate = 5000, .queue_us = 1, .hears = 1 }, "busy, frames queued");
		same((struct run){ .home = homes[i], .peer = SYNCED, .rate = 5000, .timed_by_us = true, .hears = 1 }, "busy, a peer follows us");
	}

	/* a busy network */
	const uint64_t period = (uint64_t)NW_AWDL_SLOT_US * NW_AWDL_CHANSEQ_LEN;
	for (unsigned i = 0; i < 3; i++) {
		static struct result now, before;
		for (int peer = NO_PEER; peer <= WEAK; peer++) {
			struct run run = { .home = homes[i], .peer = peer, .rate = 5000, .hears = 1 };
			now = simulate(run);
			run.before = true;
			before = simulate(run);
			double share = now.away_us / 570000.0, was = before.away_us / 570000.0;
			printf("busy, home %u MHz, %s: away %.1f%% (was %.1f%%), %u dwells (%u on 2437 MHz), at most %.0f ms apart\n",
			    homes[i], peer == NO_PEER ? "nobody" : peer == SYNCED ? "synced peer" : "faint peer", share, was,
			    now.dwells, now.on_2437, now.longest_us / 1000.0);
			assert(!now.expired && now.dwells <= before.dwells);
			assert(now.longest_us <= period + 70000);
			if (peer == SYNCED) {
				assert(now.dwells >= (homes[i] == 5745 ? 1 : 2) * (57000000 / period) - 1);
			} else if (homes[i] == 5200) {
				assert(now.on_2437 >= now.dwells / 2 && now.on_2437 <= (now.dwells + 1) / 2);
			}
			assert(share < (peer == NO_PEER ? 6 : 12));
		}
		/* heard in one dwell of three: the peer stays */
		now = simulate((struct run){ .home = homes[i], .peer = SYNCED, .rate = 5000, .hears = 3 });
		assert(!now.expired);
	}

	/* a peer that falls silent: after 2 s every shared slot listens for it until it expires */
	static struct result now;
	now = simulate((struct run){ .home = 5200, .peer = SYNCED, .rate = 5000, .gone_us = 20000000, .hears = 1 });
	unsigned late = 0;
	for (unsigned i = 0; i < now.dwells; i++) late += now.start[i] > 1000000000 + 20000000 + 2000000;
	printf("silent peer: %u dwells between 2 s and its expiry\n", late);
	assert(now.expired == 1 && late >= 10);

	/* a frame queued in the gap is sent in the next shared slot */
	for (uint64_t at = 10000000; at < 10000000 + 2 * period; at += 7000) {
		static struct result before;
		struct run run = { .home = 5200, .peer = SYNCED, .rate = 5000, .queue_us = at, .hears = 1 };
		now = simulate(run);
		unsigned i = 0, j = 0;
		run.before = true;
		before = simulate(run);
		while (now.start[i] < 1000000000 + at) i++;
		while (before.start[j] < 1000000000 + at) j++;
		/* (noticed within 32 ms; a slot needs 47 ms of notice) */
		assert(now.start[i] <= before.start[j] || now.start[i] - (1000000000 + at) <= 79000 + 6 * NW_AWDL_SLOT_US);
	}
	yielding = true;
	struct channel home = { 5200 };
	static struct nw_awdl_proto proto;
	struct lx_radio radio = { .awdl_proto = &proto };
	__typeof__(*radio.channel) channel = { .def.chan = &home };
	radio.channel = &channel;
	assert(!next_channel(&radio, 2437, clock_us));
	puts("AWDL pace: PASS");
	return 0;
}
"""

with tempfile.TemporaryDirectory(prefix="awdl-pace-") as directory:
    c, exe = Path(directory) / "pace.c", Path(directory) / "pace"
    c.write_text(fixture)
    subprocess.run(["/usr/bin/cc", "-std=gnu11", "-O1", "-g", "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined",
                    f"-I{awdl}", f"-I{root / 'wifi/lx/src'}", str(c), str(awdl / "nw_awdl_proto.c"),
                    str(awdl / "nw_p2p_awdl.c"), "-o", str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
