/*
 * What ath12k asks of mac80211 next to src/lx_80211.c: the work that
 * mac80211 runs for a driver under the radio's lock ("wiphy work": ath12k sends its management
 * frames and cleans up after a scan this way), and a question about the queues.
 */
#include <linux/kernel.h>
#include <linux/list.h>
#include <linux/workqueue.h>
#include <net/cfg80211.h>
#include <net/mac80211.h>

#include <lx_os.h>
#include "lx.h"
#include "core.h"
#include "mac.h"
#include "dp.h"
#include "dp_peer.h"

/* There is one radio: its work waiting, in order, and the work item that runs it. */
static struct {
	struct list_head waiting;
	struct workqueue_struct *queue;
	struct work_struct runner;
	struct wiphy *wiphy;
	volatile bool ready;
} works;

/* as cfg80211's wiphy_work_run(): one at a time, each under the radio's lock, taken before the next is looked for */
static void
works_run(struct work_struct *runner)
{
	for (;;) {
		struct wiphy_work *work = NULL;

		wiphy_lock(works.wiphy);
		lx_os_lock();
		if (!list_empty(&works.waiting)) {
			work = list_first_entry(&works.waiting, struct wiphy_work, entry);
			list_del_init(&work->entry);
		}
		lx_os_unlock();
		if (work != NULL) {
			work->fn(works.wiphy, work);
		}
		wiphy_unlock(works.wiphy);
		if (work == NULL) {
			return;
		}
	}
}

void
linuxkpi_wiphy_work_queue(struct wiphy *wiphy, struct wiphy_work *work)
{
	if (!works.ready) {
		INIT_LIST_HEAD(&works.waiting);
		works.queue = alloc_ordered_workqueue("wifi-wiphy", 0);
		INIT_WORK(&works.runner, works_run);
		works.ready = true;
	}
	lx_os_lock();
	works.wiphy = wiphy;
	if (list_empty(&work->entry)) {
		list_add_tail(&work->entry, &works.waiting);
	}
	lx_os_unlock();
	queue_work(works.queue, &works.runner);
}

/* (called with the radio's lock held, as in Linux: what has not begun does not) */
void
linuxkpi_wiphy_work_cancel(struct wiphy *wiphy, struct wiphy_work *work)
{
	lx_os_lock();
	if (!list_empty(&work->entry)) {
		list_del_init(&work->entry);
	}
	lx_os_unlock();
}

/* (with the radio's lock held: what is waiting is run now) */
void
linuxkpi_wiphy_work_flush(struct wiphy *wiphy, struct wiphy_work *work)
{
	bool waiting;

	lx_os_lock();
	waiting = !list_empty(&work->entry);
	if (waiting) {
		list_del_init(&work->entry);
	}
	lx_os_unlock();
	if (waiting) {
		work->fn(wiphy, work);
	}
}

/* reg.c: ath12k_reg_notifier(), for a country a user asks for */
int
lx_ath12k_set_country(struct ieee80211_hw *hw, const uint8_t *alpha2)
{
	struct ath12k_hw *ah = ath12k_hw_to_ah(hw);
	struct wmi_set_current_country_arg country = {};
	struct ath12k *ar;
	int i, ret = 0;

	memcpy(country.alpha2, alpha2, sizeof(country.alpha2));
	ah->regd_updated = false;
	for_each_ar(ah, ar, i) {
		reinit_completion(&ar->regd_update_completed);
		memcpy(ar->alpha2, alpha2, sizeof(ar->alpha2));
		if ((ret = ath12k_wmi_send_set_current_country_cmd(ar, &country)) != 0) {
			complete_all(&ar->regd_update_completed);
			break;
		}
	}
	return (ret);
}

/* the station of lx_80211.c never stops a queue */
bool
ieee80211_queue_stopped(struct ieee80211_hw *hw, int queue)
{
	return (false);
}

/* Legacy rates are in 100 kbit/s. HT and VHT encode bits per OFDM symbol. */
static unsigned
tx_rate_mbps(const struct rate_info *rate)
{
	static const uint8_t bits_per_tone_x6[] = { 3, 6, 9, 12, 18, 24, 27, 30, 36, 40 };
	unsigned encoding = rate->flags & ~RATE_INFO_FLAGS_SHORT_GI;
	unsigned streams = rate->nss, mcs = rate->mcs, tones;

	if (encoding == 0) {
		return (rate->legacy + 5u) / 10u;
	}
	if (encoding == RATE_INFO_FLAGS_MCS) {
		if (mcs >= 32 || (rate->bw != RATE_INFO_BW_20 && rate->bw != RATE_INFO_BW_40)) return 0;
		streams = 1 + mcs / 8;
		mcs %= 8;
	} else if (encoding != RATE_INFO_FLAGS_VHT_MCS || mcs >= 10 || streams == 0 || streams > 8) {
		return 0;
	}
	switch (rate->bw) {
	case RATE_INFO_BW_20: tones = 52; break;
	case RATE_INFO_BW_40: tones = 108; break;
	case RATE_INFO_BW_80: tones = 234; break;
	case RATE_INFO_BW_160: tones = 468; break;
	default: return 0;
	}
	/* One symbol takes 3.6 or 4 microseconds including the guard interval. */
	unsigned divisor = 6u * (rate->flags & RATE_INFO_FLAGS_SHORT_GI ? 36u : 40u);
	return (tones * bits_per_tone_x6[mcs] * streams * 10u + divisor / 2) / divisor;
}

unsigned
lx_ath12k_tx_rate_mbps(struct ieee80211_hw *hw, unsigned int frequency, const uint8_t *address)
{
	struct ieee80211_channel *channel = ieee80211_get_channel(hw->wiphy, frequency);
	struct ath12k *ar = channel ? ath12k_mac_get_ar_by_chan(hw, channel) : NULL;
	struct rate_info rate = {};

	if (!ar) return 0;
	struct ath12k_dp *dp = ath12k_ab_to_dp(ar->ab);
	spin_lock_bh(&dp->dp_lock);
	struct ath12k_dp_link_peer *peer = ath12k_dp_link_peer_find_by_addr(dp, address);
	if (peer && peer->sta) rate = peer->txrate;
	spin_unlock_bh(&dp->dp_lock);
	return tx_rate_mbps(&rate);
}
