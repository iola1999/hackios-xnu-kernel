#!/usr/bin/env python3
"""Check the station's negotiated rate encodings and cached peer lookup."""
from pathlib import Path
import subprocess
import tempfile

source = (Path(__file__).resolve().parents[2] / "wifi/lx/ath12k/lx_mac80211.c").read_text()
start = source.index("static unsigned\ntx_rate_mbps(")
end = source.index("\n}", source.index("lx_ath12k_tx_rate_mbps(", start)) + 2
fixture = r"""
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
enum { RATE_INFO_FLAGS_MCS=1, RATE_INFO_FLAGS_VHT_MCS=2, RATE_INFO_FLAGS_SHORT_GI=4 };
enum { RATE_INFO_BW_20=0, RATE_INFO_BW_40=3, RATE_INFO_BW_80, RATE_INFO_BW_160 };
struct rate_info { unsigned flags, bw, legacy, mcs, nss; };
struct ieee80211_channel { int frequency; };
struct ieee80211_hw { void *wiphy; };
struct ath12k_dp_link_peer { void *sta; struct rate_info txrate; };
struct ath12k_dp { int dp_lock; };
struct ath12k { struct ath12k_dp *ab; };
static struct ath12k_dp dp;
static struct ath12k radio = { &dp };
static struct ieee80211_channel channel = { 5220 };
static struct ath12k_dp_link_peer peer;
static uint8_t station[6];
static bool attached = true;
static struct ieee80211_channel *ieee80211_get_channel(void *wiphy, unsigned frequency) {
    (void)wiphy; return (unsigned)channel.frequency == frequency ? &channel : NULL;
}
static struct ath12k *ath12k_mac_get_ar_by_chan(struct ieee80211_hw *hw, struct ieee80211_channel *c) {
    (void)hw; assert(c == &channel); return attached ? &radio : NULL;
}
static struct ath12k_dp *ath12k_ab_to_dp(struct ath12k_dp *d) { return d; }
static void spin_lock_bh(int *lock) { assert(!*lock); *lock=1; }
static void spin_unlock_bh(int *lock) { assert(*lock); *lock=0; }
static struct ath12k_dp_link_peer *ath12k_dp_link_peer_find_by_addr(struct ath12k_dp *d, const uint8_t *addr) {
    assert(d->dp_lock); return addr == station ? &peer : NULL;
}
""" + source[start:end] + r"""
int main(void) {
    struct ieee80211_hw hw = {};
    struct {
        struct rate_info rate;
        unsigned mbps;
    } cases[] = {
        {{0},0}, {{.legacy=55},6}, {{.legacy=540},54},
        {{.flags=1,.mcs=0},7}, {{.flags=1,.mcs=7},65},
        {{.flags=5,.mcs=15,.bw=RATE_INFO_BW_40},300},
        {{.flags=2,.mcs=8,.nss=1,.bw=RATE_INFO_BW_80},351},
        {{.flags=6,.mcs=9,.nss=2,.bw=RATE_INFO_BW_80},867},
        {{.flags=6,.mcs=9,.nss=2,.bw=RATE_INFO_BW_160},1733},
        {{.flags=1,.mcs=32},0}, {{.flags=1,.mcs=6,.bw=RATE_INFO_BW_80},0},
        {{.flags=2,.mcs=10,.nss=1},0}, {{.flags=2,.mcs=8,.nss=0},0},
        {{.flags=2,.mcs=8,.nss=9},0}, {{.flags=16,.mcs=8,.nss=1},0}
    };
    peer.sta = &hw;
    for (unsigned i=0; i<sizeof(cases)/sizeof(cases[0]); i++) {
        peer.txrate = cases[i].rate;
        assert(lx_ath12k_tx_rate_mbps(&hw,5220,station)==cases[i].mbps);
        assert(!dp.dp_lock);
    }
    peer.txrate = (struct rate_info){ .legacy=540 };
    assert(!lx_ath12k_tx_rate_mbps(&hw,2412,station));
    assert(!lx_ath12k_tx_rate_mbps(&hw,5220,NULL));
    peer.sta = NULL; assert(!lx_ath12k_tx_rate_mbps(&hw,5220,station));
    attached = false; assert(!lx_ath12k_tx_rate_mbps(&hw,5220,station));
}
"""
with tempfile.TemporaryDirectory() as folder:
    binary = Path(folder) / "rate"
    binary.with_suffix(".c").write_text(fixture)
    subprocess.run(["clang", "-Wall", "-Wextra", "-Werror", str(binary.with_suffix(".c")),
                    "-o", str(binary)], check=True)
    subprocess.run([str(binary)], check=True)
print("station transmit rate: 15 encodings and 4 unavailable peer cases passed")
