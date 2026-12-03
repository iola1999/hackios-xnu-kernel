#!/usr/bin/env python3
"""Compile ath12k's scan functions from pristine or patched 7.0.14 sources."""
import argparse
from pathlib import Path
import subprocess
import tempfile

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--source', type=Path, default=Path(__file__).resolve().parents[2] /
                    'xnu-deps/build/ath12k/src/ath12k/mac.c')
parser.add_argument('--expect-legacy', action='store_true')
args = parser.parse_args()
source = args.source.read_text()
wmi_source = "" if args.expect_legacy else args.source.with_name("wmi.c").read_text()

def wmi_section(begin, end):
    start = wmi_source.index(begin)
    return wmi_source[start:wmi_source.index(end, start)]


def section(begin, end):
    start = source.index(begin)
    return source[start:source.index(end, start)]


code = r'''
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>

#define container_of(ptr, type, member) ((type *)((char *)(ptr) - offsetof(type, member)))
#define lockdep_assert_wiphy(w) assert((w)->held)
#define lockdep_assert_held(lock) assert(*(lock))
#define ath12k_warn(...) ((void)0)
#define fallthrough __attribute__((fallthrough))
#define ATH12K_NUM_MAX_LINKS 1
#define for_each_set_bit(i, map, count) for ((i) = 0; (i) < (count) && (*(map) & 1); ++(i))
#define wiphy_dereference(w, link) (link)

struct wiphy { bool held; };
struct wiphy_work { bool queued; };
struct work_struct { int unused; };
struct delayed_work { struct work_struct work; bool pending, running; };
struct ieee80211_hw { struct wiphy *wiphy; };
struct ath12k;
struct ath12k_link_vif { struct ath12k *ar; bool is_created, is_started; unsigned link_id; };
struct ath12k_vif { unsigned long links_map; struct ath12k_link_vif *link[1]; };
struct ieee80211_vif { struct ath12k_vif priv; };
struct ath12k_hw { struct ieee80211_hw *hw; };
enum { ATH12K_SCAN_IDLE, ATH12K_SCAN_STARTING, ATH12K_SCAN_RUNNING, ATH12K_SCAN_ABORTING };
struct ath12k {
    struct ath12k_hw *ah;
    bool data_lock;
    void *scan_channel;
    struct {
        int state;
        bool is_roc, roc_notify, started, completed, timeout_armed, fw_aborted;
        int roc_freq;
        struct ath12k_link_vif *arvif;
        struct delayed_work timeout;
        struct wiphy_work timeout_wk, vdev_clean_wk;
    } scan;
};
#define ath12k_dbg(...) ((void)0)
#define for_each_ar(ah, p, i) for ((i) = 0, (p) = ar; (i) < 1; ++(i))
struct cfg80211_scan_info { bool aborted; };
typedef unsigned u32;
enum { WMI_SCAN_REASON_COMPLETED, WMI_SCAN_REASON_CANCELLED, WMI_SCAN_REASON_PREEMPTED, WMI_SCAN_REASON_TIMEDOUT };
static struct wiphy mutex;
static struct ieee80211_hw hw = { &mutex };
static struct ath12k_hw ah = { &hw };
static struct ath12k ar = { .ah = &ah };
static unsigned stops, waits, notifications;
static bool last_aborted;
static void ieee80211_scan_completed(struct ieee80211_hw *h, struct cfg80211_scan_info *info) {
    assert(h == &hw);
    last_aborted = info->aborted;
    notifications++;
}
static void ath12k_mac_remove_link_interface(struct ieee80211_hw *h, struct ath12k_link_vif *l) { assert(h == &hw && l); }
static void ath12k_mac_unassign_link_vif(struct ath12k_link_vif *l) { assert(l); }
static bool in_irq;
static struct ieee80211_hw *ath12k_ar_to_hw(struct ath12k *a) { return a->ah->hw; }
static struct ath12k_vif *ath12k_vif_to_ahvif(struct ieee80211_vif *v) { return &v->priv; }
static struct ath12k_hw *ath12k_hw_to_ah(struct ieee80211_hw *h) { assert(h == &hw); return &ah; }
static struct ath12k *ath12k_ah_to_ar(struct ath12k_hw *a, unsigned i) { assert(a == &ah && i == 0); return &ar; }
static void spin_lock_bh(bool *lock) { assert(!*lock); *lock = true; }
static void spin_unlock_bh(bool *lock) { assert(*lock); *lock = false; }
static bool completion_done(const bool *completion) { return *completion; }
static void complete_all(bool *completion) { *completion = true; }
static void ieee80211_remain_on_channel_expired(struct ieee80211_hw *h) { assert(h == &hw); }
static bool cancel_delayed_work(struct delayed_work *d) {
    bool pending = d->pending;
    d->pending = false;
    return pending;
}
static void wiphy_work_queue(struct wiphy *w, struct wiphy_work *work) {
    assert(w == &mutex);
    work->queued = true;
}
static void wiphy_work_cancel(struct wiphy *w, struct wiphy_work *work) {
    assert(w->held && !ar.data_lock);
    work->queued = false;
}
static void wiphy_work_flush(struct wiphy *w, struct wiphy_work *work) {
    assert(w->held && !ar.data_lock && work == &ar.scan.vdev_clean_wk);
    work->queued = false;
}
static void ieee80211_queue_delayed_work(struct ieee80211_hw *h, struct delayed_work *d, unsigned long delay) {
    assert(h->wiphy->held && ar.data_lock && delay && !d->pending && !d->running);
    d->pending = true;
}
static void cancel_delayed_work_sync(struct delayed_work *d);
static int ath12k_scan_stop(struct ath12k *a) {
    assert(a->ah->hw->wiphy->held && !a->data_lock && !in_irq);
    stops++;
    return 0;
}
static void wiphy_lock(struct wiphy *w) {
    if (w->held) {
        puts("original timeout callback needs the wiphy lock held by synchronous cancellation");
        exit(42);
    }
    w->held = true;
}
static void wiphy_unlock(struct wiphy *w) { assert(w->held); w->held = false; }
'''
code += section('void __ath12k_mac_scan_finish(', 'static int ath12k_scan_stop(')
code += section('static void ath12k_scan_abort(', 'static void ath12k_mac_scan_send_complete(')
if not args.expect_legacy:
    code += section('static void ath12k_mac_scan_send_complete(', 'static int ath12k_start_scan(')
    code += wmi_section('static void ath12k_wmi_event_scan_completed(', 'static void ath12k_wmi_event_scan_bss_chan(')
    hw_scan = section('static int ath12k_mac_initiate_hw_scan(', 'int ath12k_mac_op_hw_scan(')
    start = hw_scan.index('\tath12k_scan_timeout_reset_idle(ar);')
    code += r'''
static void reinit_completion(bool *completion) { *completion = false; }
static int scan_enter_starting(struct ath12k *ar, struct ath12k_link_vif *arvif) {
    int ret = -EINVAL;
''' + hw_scan[start:hw_scan.index('\n\tif (ret)', start)] + r'''
    return ret;
}
'''
code += section('void ath12k_mac_op_cancel_hw_scan(', 'EXPORT_SYMBOL(ath12k_mac_op_cancel_hw_scan);')
code += section('int ath12k_mac_op_cancel_remain_on_channel(', 'EXPORT_SYMBOL(ath12k_mac_op_cancel_remain_on_channel);')
code += r'''
static void cancel_delayed_work_sync(struct delayed_work *d) {
    assert(mutex.held && !ar.data_lock && !in_irq);
    cancel_delayed_work(d);
    if (!d->running)
        return;
    waits++;
#ifdef LEGACY
    ath12k_scan_timeout_work(&d->work);
#else
    ath12k_scan_timeout_schedule(&d->work);
#endif
    d->running = false;
}

int main(void) {
    struct ath12k_link_vif link = { .ar = &ar, .is_created = true, .is_started = true };
    struct ieee80211_vif vif = { { 1, { &link } } };
    wiphy_lock(&mutex);
    ar.scan.arvif = &link;
    ar.scan.state = ATH12K_SCAN_RUNNING;
    ar.scan.timeout.running = true;
    ath12k_mac_op_cancel_hw_scan(&hw, &vif);
#ifdef LEGACY
    assert(!"legacy cancel must enter the wiphy lock cycle");
#else
    assert(waits == 1 && stops == 1 && !ar.scan.timeout_wk.queued);
    assert(!ar.scan.timeout.running && !ar.scan.timeout_armed);

    /* Stop/restart while the old submitter is active. It queues before cancel removes it. */
    ar.scan.state = ATH12K_SCAN_RUNNING;
    ath12k_scan_timeout_arm(&ar, 100);
    ar.scan.timeout.pending = false;
    ar.scan.timeout.running = true;
    ar.scan.state = ATH12K_SCAN_IDLE;
    ath12k_scan_timeout_reset_idle(&ar);
    assert(waits == 2 && !ar.scan.timeout_wk.queued && !ar.scan.timeout_armed);
    ar.scan.state = ATH12K_SCAN_RUNNING;
    ath12k_scan_timeout_arm(&ar, 100);
    ath12k_scan_timeout_reset_idle(&ar);
    assert(ar.scan.timeout_armed && ar.scan.timeout.pending);

    /* Firmware completion can run under data_lock while wiphy is held elsewhere. */
    ar.scan.timeout.pending = false;
    ath12k_scan_timeout_schedule(&ar.scan.timeout.work);
    in_irq = true;
    ath12k_mac_scan_finish(&ar);
    in_irq = false;
    assert(ar.scan.completed && ar.scan.timeout_wk.queued && !ar.scan.timeout_armed);
    ar.scan.timeout_wk.queued = false;
    ath12k_scan_timeout_work(&mutex, &ar.scan.timeout_wk);
    assert(stops == 1);
    ath12k_scan_timeout_arm(&ar, 100);
    assert(!ar.scan.timeout.pending);

    /* A live timeout reaches ath12k_scan_abort under wiphy, then takes data_lock. */
    ar.scan.completed = false;
    ath12k_scan_timeout_arm(&ar, 100);
    ar.scan.timeout.pending = false;
    ath12k_scan_timeout_schedule(&ar.scan.timeout.work);
    ar.scan.timeout_wk.queued = false;
    ath12k_scan_timeout_work(&mutex, &ar.scan.timeout_wk);
    assert(stops == 2 && ar.scan.state == ATH12K_SCAN_ABORTING && !ar.scan.timeout_armed);
    ath12k_mac_scan_timeout_cancel(&ar);
    assert(!ar.scan.timeout.pending && !ar.scan.timeout_wk.queued);

    ar.scan.state = ATH12K_SCAN_RUNNING;
    ar.scan.is_roc = true;
    ar.scan.roc_notify = true;
    ath12k_scan_timeout_arm(&ar, 100);
    assert(ath12k_mac_op_cancel_remain_on_channel(&hw, &vif) == 0);
    assert(stops == 3 && !ar.scan.roc_notify && !ar.scan.timeout.pending && !ar.scan.timeout_armed);
    ar.scan.state = ATH12K_SCAN_IDLE;
    ar.scan.vdev_clean_wk.queued = false;
    for (unsigned i = 0; i < 3; ++i) {
        unsigned reason = i == 0 ? WMI_SCAN_REASON_CANCELLED : i == 1 ? WMI_SCAN_REASON_TIMEDOUT : WMI_SCAN_REASON_COMPLETED;
        assert(scan_enter_starting(&ar, &link) == 0 && ar.scan.state == ATH12K_SCAN_STARTING);
        assert(!ar.scan.is_roc && ar.scan.arvif == &link);
        if (i == 0) {
            spin_lock_bh(&ar.data_lock);
            ath12k_wmi_event_scan_completed(&ar, WMI_SCAN_REASON_CANCELLED);
            spin_unlock_bh(&ar.data_lock);
        }
        assert(!ar.scan.completed && !ar.scan.fw_aborted && !ar.scan.vdev_clean_wk.queued);
        ar.scan.state = ATH12K_SCAN_RUNNING; /* Firmware STARTED has arrived. */
        ath12k_scan_timeout_arm(&ar, 100);
        spin_lock_bh(&ar.data_lock);
        ath12k_wmi_event_scan_completed(&ar, reason);
        spin_unlock_bh(&ar.data_lock);
        assert(ar.scan.vdev_clean_wk.queued && ar.scan.completed && !ar.scan.timeout_armed);
        ar.scan.vdev_clean_wk.queued = false;
        ath12k_scan_vdev_clean_work(&mutex, &ar.scan.vdev_clean_wk);
        assert(ar.scan.state == ATH12K_SCAN_IDLE && ar.scan.arvif == NULL && notifications == i + 1);
        assert(last_aborted == (i < 2));
    }
    wiphy_unlock(&mutex);
    puts("scan timeout: held-lock cancel, stop/restart, firmware completion, live abort, ROC cancel and firmware cancel/timeout status passed");
#endif
    return 0;
}
'''

with tempfile.TemporaryDirectory() as directory:
    exe = Path(directory) / 'test'
    fixture = exe.with_suffix('.c')
    fixture.write_text(code)
    flags = ['-DLEGACY', '-Wno-unused-function'] if args.expect_legacy else []
    subprocess.run(['clang', '-std=gnu17', '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter',
                    *flags, str(fixture), '-o', str(exe)], check=True)
    result = subprocess.run([str(exe)], timeout=5)
    expected = 42 if args.expect_legacy else 0
    if result.returncode != expected:
        raise SystemExit(f'expected exit {expected}, got {result.returncode}')
