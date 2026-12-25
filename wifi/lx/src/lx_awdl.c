/*
 * The station thread owns the P2P interfaces across discovery windows
 * and the protocol state. RX queues frames; it cannot take wiphy.
 */
#include "lx_80211.h"
#include "core.h"
#include "nw_awdl_proto.h"

struct lx_awdl {
	struct nw_awdl_rx_ring rx;
	uint8_t services[NW_AWDL_MAX_SERVICE_TLVS];
	unsigned frequency;
	unsigned polls[2], reaped[2];
	unsigned received, delivered, data_seen;
	struct {
		size_t length;
		uint8_t frame[NW_AWDL_MAX_ETH_FRAME];
	} data[8];
	unsigned ppdus, mpdus, pending, drops, left, monitor_frames, off_channel, setup_ms, beacons, monitor_beacons;
};

bool
lx_awdl_listening(struct ieee80211_hw *hw)
{
	return __atomic_load_n(&lx_radio_of(hw)->awdl, __ATOMIC_RELAXED) != NULL;
}

void
lx_awdl_status(struct ieee80211_hw *hw, unsigned ring, unsigned reaped)
{
	lx_os_lock();
	struct lx_awdl *window = lx_radio_of(hw)->awdl;
	if (window && ring < nitems(window->polls)) {
		window->polls[ring]++;
		window->reaped[ring] += reaped;
	}
	lx_os_unlock();
}

void
lx_awdl_receive(struct ieee80211_hw *hw, const uint8_t *frame, unsigned length, unsigned frequency, int signal, bool monitor)
{
	if (!lx_awdl_listening(hw)) {
		return;
	}
	struct lx_radio *radio = lx_radio_of(hw);
	uint64_t now = lx_os_nanoseconds() / 1000;

	lx_os_lock();
	struct lx_awdl *window = radio->awdl;
	if (window) {
		window->monitor_frames += monitor;
		if (frequency && frequency != window->frequency) {
			window->off_channel++;
		} else if (monitor && length >= 24 && (frame[0] == 0x08 || frame[0] == 0x88)) {
			unsigned i = window->received;
			window->data_seen++;
			if (i < nitems(window->data) && !nw_awdl_data_decap(frame, length,
			    window->data[i].frame, sizeof(window->data[i].frame), &window->data[i].length)) {
				window->received++;
				lx_os_wakeup(window);
			}
		} else if (length >= 36 && frame[0] == 0x80) {
			if (monitor) {
				window->monitor_beacons++;
			} else {
				window->beacons++;
			}
		} else {
			nw_awdl_rx_ring_ingest(&window->rx, frame, length, window->frequency, signal, now);
			if (window->rx.count == 1) {
				lx_os_wakeup(window);
			}
		}
	}
	lx_os_unlock();
}

/* Slots are append-only until detach. The station thread can process a
 * published prefix while the monitor fills the remaining slots. */
static unsigned
ingest_actions(struct lx_awdl *window, struct nw_awdl_proto *proto, unsigned first, unsigned end)
{
	struct nw_awdl_rx_ring *rx = &window->rx;
	unsigned expired = 0;

	for (unsigned i = first; i < end; i++) {
		const struct nw_awdl_rx_slot *slot = &rx->slots[(rx->head + i) % NW_AWDL_RX_RING_SLOTS];
		uint64_t received = slot->meta.rx_ts_us / 1000;
		expired += nw_awdl_proto_expire_peers(proto, received);
		if (!memcmp(slot->meta.sa, proto->self_mac, ETH_ALEN)) {
			continue;
		}
		nw_awdl_proto_ingest_rx(proto, &slot->meta, slot->frame, slot->len, received);
	}
	return expired;
}

/* Only the station thread advances delivered. RX never overwrites a
 * published slot, so XNU can consume it without holding the RX lock. */
static void
deliver_data(struct lx_radio *radio, struct lx_awdl *window, unsigned end)
{
	struct nw_awdl_proto *proto = radio->awdl_proto;
	while (window->delivered < end) {
		unsigned i = window->delivered++;
		uint64_t now = lx_os_nanoseconds() / 1000000;
		nw_awdl_proto_note_rx_eth(proto, window->data[i].frame, window->data[i].length, now);
		/* The monitor also hears what other devices send one another. */
		if (!memcmp(window->data[i].frame, proto->self_mac, ETH_ALEN)) {
			lx_awdl_pace_open(&radio->awdl_pace, now);
		}
		lx_os_awdl_input(window->data[i].frame, window->data[i].length);
	}
}

static void
consume_actions(struct lx_radio *radio, struct lx_awdl *window, unsigned processed, unsigned expired)
{
	struct nw_awdl_proto *proto = radio->awdl_proto;
	struct nw_awdl_rx_ring *rx = &window->rx;
	expired += ingest_actions(window, proto, processed, rx->count);
	expired += nw_awdl_proto_expire_peers(proto, lx_os_nanoseconds() / 1000000);
	/* Notify userspace after dropping wiphy, not in the RX callback. */
	if (proto->service_tlv_len) {
		for (unsigned i = 0; i < NW_AWDL_MAX_PEERS; i++) {
			const struct nw_awdl_peer *peer = &proto->peers[i];
			if (peer->in_use && peer->has_sync) {
				lx_os_awdl_seen(peer->mac, peer->rssi_dbm,
				    (peer->last_seen_ms + NW_AWDL_PEER_EXPIRY_MS) * 1000000ull);
			}
		}
		lx_os_awdl_sync(nw_awdl_proto_is_master(proto) ? 2 : 1);
	}
	for (unsigned i = 0; i < rx->count; i++) {
		const struct nw_awdl_rx_slot *slot = &rx->slots[(rx->head + i) % NW_AWDL_RX_RING_SLOTS];
		if (memcmp(slot->meta.sa, proto->self_mac, ETH_ALEN)) {
			lx_os_awdl_action(slot->frame, slot->len, slot->meta.freq_mhz, slot->meta.rssi_dbm, slot->meta.rx_ts_us);
		}
	}
	deliver_data(radio, window, window->received);
	if (window->data_seen) {
		lx_tell("lx: AWDL decapsulated %u of %u data frames\n", window->received, window->data_seen);
	}
	lx_tell("lx: AWDL %u MHz: setup %u ms polls %u/%u buffers %u/%u beacons %u/%u ppdu %u mpdu %u pending %u drop %u left %u monitor %u other-channel %u actions %u apple %u bad %u full %u PSF %u MIF %u peers %u sync %llu\n",
	    window->frequency, window->setup_ms, window->polls[0], window->polls[1],
	    window->reaped[0], window->reaped[1], window->beacons, window->monitor_beacons,
	    window->ppdus, window->mpdus, window->pending, window->drops, window->left, window->monitor_frames, window->off_channel,
	    rx->stats.rx_mgmt_action, rx->stats.rx_apple_vendor, rx->stats.rx_malformed,
	    rx->stats.rx_dropped_full, rx->stats.rx_psf, rx->stats.rx_mif, proto->peer_count,
	    (unsigned long long)proto->sync_rx_seq);
	if (rx->count || expired) {
		lx_tell("lx: AWDL election: changes %u master %u aligned %u expired %u\n",
		    proto->stats.elections_changed, nw_awdl_proto_is_master(proto), proto->has_master_sync, expired);
	}
}

static int
send_frame(struct lx_radio *radio, struct ieee80211_vif *vif, struct ieee80211_channel *channel,
    const uint8_t *ethernet, unsigned bytes)
{
	struct ieee80211_hw *hw = &radio->hw;
	struct ath12k *ar = ath12k_ah_to_ar(ath12k_hw_to_ah(hw), 0);
	struct ieee80211_tx_control control = {};
	uint8_t *frame;
	size_t length;

	struct sk_buff *skb = lx_frame_new(radio, NW_AWDL_MAX_DOT11_DATA_FRAME, &frame);
	if (!skb) {
		return ENOMEM;
	}
	int error;
	if (ethernet) {
		uint64_t now = lx_os_nanoseconds() / 1000000;
		nw_awdl_proto_note_tx_eth(radio->awdl_proto, ethernet, bytes, now);
		if (!(ethernet[0] & 1)) {
			lx_awdl_pace_open(&radio->awdl_pace, now);
		}
		error = nw_awdl_data_encap(radio->awdl_proto, ethernet, bytes,
		    frame, NW_AWDL_MAX_DOT11_DATA_FRAME, &length);
	} else {
		struct nw_awdl_proto *proto = radio->awdl_proto;
		uint64_t now = lx_os_nanoseconds() / 1000;
		error = proto->hostname[0] && proto->service_tlv_len ?
		    nw_awdl_proto_build_mif(proto, now, frame, NW_AWDL_MAX_FRAME_LEN, &length) :
		    nw_awdl_proto_build_psf(proto, now, frame, NW_AWDL_MAX_FRAME_LEN, &length);
	}
	if (error) {
		dev_kfree_skb_any(skb);
		return EINVAL;
	}
	skb_trim(skb, length);
	struct ieee80211_tx_info *info = IEEE80211_SKB_CB(skb);
	info->control.vif = vif;
	info->band = channel->band;
	info->flags = IEEE80211_TX_CTL_TX_OFFCHAN;
	if (frame[4] & 1) {
		info->flags |= IEEE80211_TX_CTL_NO_ACK;
	}
	radio->ops->tx(hw, &control, skb);
	/* The worker needs the wiphy lock we hold until the end of the ROC. */
	wiphy_work_flush(hw->wiphy, &ar->wmi_mgmt_tx_work);
	return 0;
}

static int
take_services(struct lx_radio *radio, struct lx_awdl *window, unsigned length)
{
	struct nw_awdl_proto *proto = radio->awdl_proto;
	uint16_t known = proto->service_sui;
	int error = nw_awdl_proto_set_service_tlvs(proto, window->services, length);

	if (proto->service_sui != known) {
		lx_awdl_pace_open(&radio->awdl_pace, lx_os_nanoseconds() / 1000000);
	}
	return error;
}

static unsigned
network_gap_ms(struct lx_radio *radio)
{
	const struct nw_awdl_proto *proto = radio->awdl_proto;
	uint64_t now = lx_os_nanoseconds() / 1000000;
	struct lx_awdl_peers peers = {};

	for (unsigned i = 0; i < NW_AWDL_MAX_PEERS; i++) {
		const struct nw_awdl_peer *peer = &proto->peers[i];
		if (!peer->in_use) {
			continue;
		}
		peers.count++;
		peers.timed_by_us |= peer->has_election && !memcmp(peer->election.sync_addr, proto->self_mac, ETH_ALEN);
		if (now > peer->last_seen_ms) {
			peers.unheard_ms = max(peers.unheard_ms, now - peer->last_seen_ms);
		}
	}
	/* Without a peer the queue is not emptied, whatever the dwells. */
	peers.sending = peers.count && lx_os_awdl_pending();
	lx_awdl_pace_traffic(&radio->awdl_pace, now, radio->sent + radio->received);
	return lx_awdl_pace_gap(&radio->awdl_pace, now, &peers);
}

enum { ROC_LEAD_US = 35000 };

/* The first slot shared with the synchronized peer that begins at EARLIEST or
 * later and leaves time for ROC setup: when it begins (us), or 0. */
static uint64_t
next_slot(const struct nw_awdl_proto *proto, uint64_t now, uint64_t earliest, unsigned home, unsigned *frequency)
{
	uint64_t target = now + NW_AWDL_SLOT_US - nw_awdl_proto_slot_offset_us(proto, now);

	for (unsigned i = 0; i < 2 * NW_AWDL_CHANSEQ_LEN; i++, target += NW_AWDL_SLOT_US) {
		*frequency = nw_awdl_proto_current_freq_mhz(proto, (target + 1000) / 1000);
		if (*frequency != home && (*frequency == 2437 || *frequency == 5745) &&
		    target >= now + ROC_LEAD_US + 12000 && target >= earliest) {
			return target;
		}
	}
	return 0;
}

/* Wait on en0 for the next dwell and say on which channel it is; 0: yield to
 * scans or detach. ENDED is when the last dwell ended (us). */
static unsigned
next_channel(struct lx_radio *radio, unsigned previous, uint64_t ended)
{
	const struct nw_awdl_proto *proto = radio->awdl_proto;
	unsigned home = radio->channel->def.chan->center_freq;
	uint64_t called = lx_os_nanoseconds() / 1000;

	for (;;) {
		uint64_t now = lx_os_nanoseconds() / 1000, begin;
		unsigned frequency, gap = network_gap_ms(radio);
		uint64_t earliest = ended + gap * 1000ull;

		if (proto->has_master_sync) {
			begin = next_slot(proto, now, earliest, home, &frequency);
			if (!begin) {
				return 0;
			}
			begin -= ROC_LEAD_US;
		} else {
			begin = max(called + 64000, earliest);
			frequency = previous == 2437 ? 5745 : 2437;
			if (frequency == home) {
				frequency = previous;
			}
		}
		/* A slot is chosen once: choosing again just before it would pass it over.
		 * Only what ends the need for the gap, such as a frame to send, starts over. */
		for (;;) {
			if (lx_os_awdl_yield()) {
				return 0;
			}
			if (begin <= now + 1000) {
				return frequency;
			}
			lx_pause_ms(min(32u, (unsigned)((begin - now) / 1000)));
			now = lx_os_nanoseconds() / 1000;
			if (gap && begin > now + 12000 && network_gap_ms(radio) < gap) {
				break;
			}
		}
	}
}

int
lx_awdl_listen(unsigned frequency)
{
	struct lx_radio *radio = the_radio;
	if (!radio || !radio->registered || !radio->started || !radio->vif) {
		return ENXIO;
	}
	if (!radio->ops->remain_on_channel || !radio->ops->cancel_remain_on_channel) {
		return EOPNOTSUPP;
	}
	if (!radio->joined || !radio->channel || !radio->channel->def.chan) {
		return ENOTCONN;
	}
	if (radio->channel->def.chan->center_freq == frequency) {
		return EBUSY;
	}
	struct ieee80211_hw *hw = &radio->hw;
	struct ath12k *ar = ath12k_ah_to_ar(ath12k_hw_to_ah(hw), 0);
	struct ath12k_pdev_mon_stats *stats = &ar->dp.mon_data.rx_mon_stats;
	uint8_t monitor_mac[ETH_ALEN];
	unsigned processed = 0, expired = 0;
	struct lx_awdl *window = kzalloc(sizeof(*window), GFP_KERNEL);
	void *memory = kzalloc(64 + sizeof(struct ieee80211_vif) + hw->vif_data_size, GFP_KERNEL);
	int error = ENOMEM;
	if (!window || !memory) {
		goto out;
	}
	struct ieee80211_vif *vif = (struct ieee80211_vif *)roundup2((uintptr_t)memory, 64);
	const uint8_t *address = lx_os_awdl_address();
	uint64_t now = lx_os_nanoseconds() / 1000000;
	error = EINVAL;
	if (nw_p2p_derive_mac(radio->vif->addr, 1, vif->addr) ||
	    nw_p2p_derive_mac(radio->vif->addr, 2, monitor_mac)) {
		goto out;
	}
	if (address) {
		memcpy(vif->addr, address, ETH_ALEN);
	}
	if (!radio->awdl_proto) {
		struct nw_awdl_proto *proto = kzalloc(sizeof(*proto), GFP_KERNEL);
		if (!proto) {
			error = ENOMEM;
			goto out;
		}
		if (nw_awdl_proto_init(proto, vif->addr, now)) {
			kfree(proto);
			goto out;
		}
		nw_awdl_proto_set_enabled(proto, true, NW_AWDL_OPER_MODE_AUTO, now);
		nw_awdl_proto_set_country(proto, ANNIBALE_STA_COUNTRY);
		/* The pinned encoder's Version TLV identifies a macOS sender. */
		proto->omit_mask = NW_AWDL_OMIT_VERSION;
		radio->awdl_proto = proto;
	}
	window->frequency = frequency;
	if (address) {
		struct nw_awdl_proto *proto = radio->awdl_proto;
		lx_os_awdl_hostname(proto->hostname, sizeof(proto->hostname));
		unsigned bytes = lx_os_awdl_services(window->services, sizeof(window->services));
		if (take_services(radio, window, bytes)) {
			goto out;
		}
	}
	nw_awdl_rx_ring_init(&window->rx, NULL, NULL);
	nw_awdl_rx_ring_set_enabled(&window->rx, true);
	vif->type = NL80211_IFTYPE_P2P_DEVICE;
	vif->p2p = true;
	vif->bss_conf.vif = vif;
	vif->bss_conf.bssid = no_network;
	memcpy(vif->bss_conf.addr, vif->addr, ETH_ALEN);
	vif->link_conf[0] = &vif->bss_conf;

	mutex_lock(&hw->wiphy->mtx);
	struct ieee80211_channel *channel = ieee80211_get_channel(hw->wiphy, frequency);
	if (!channel || (channel->flags & (IEEE80211_CHAN_DISABLED | IEEE80211_CHAN_RADAR))) {
		goto unlock;
	}
	error = -radio->ops->add_interface(hw, vif);
	if (error) {
		goto unlock;
	}
	error = -lx_ath12k_awdl_monitor_prepare(hw, monitor_mac, &radio->channel->def);
	if (error) {
		goto remove;
	}
	/* ath12k waits for WMI's matching foreign channel event before returning.
	 * Cancel under wiphy to flush its scan cleanup before releasing the VIF. */
	const unsigned dwell = 56, listen_ms = dwell - 16;
	uint64_t ended = 0;
	for (unsigned round = 0;; round++) {
		bool sync = address && !(channel->flags & IEEE80211_CHAN_NO_IR);
		lx_os_lock();
		radio->awdl_offchannel = true;
		lx_os_unlock();
		uint64_t requested = lx_os_nanoseconds();
		error = -radio->ops->remain_on_channel(hw, vif, channel, dwell,
		    sync ? IEEE80211_ROC_TYPE_MGMT_TX : IEEE80211_ROC_TYPE_NORMAL);
		if (error) {
			lx_os_lock();
			radio->awdl_offchannel = false;
			lx_os_unlock();
			break;
		}
		uint64_t began = lx_os_nanoseconds();
		lx_tell("lx: AWDL dwell %u wait %u ms after %u ms on the network\n", round,
		    (unsigned)((began - requested) / 1000000), round ? (unsigned)((requested / 1000 - ended) / 1000) : 0);
		unsigned ppdus = READ_ONCE(stats->status_ppdu_done);
		unsigned mpdus = READ_ONCE(stats->dest_mpdu_done);
		unsigned pending = READ_ONCE(stats->dest_mon_not_reaped);
		unsigned drops = READ_ONCE(stats->dest_mpdu_drop);
		lx_os_lock();
		__atomic_store_n(&radio->awdl, window, __ATOMIC_RELEASE);
		lx_os_unlock();
		if (!round) {
			error = -lx_ath12k_awdl_monitor_up(hw);
		}
		bool up = !error;
		if (!error) {
			error = -lx_ath12k_awdl_filter(hw, frequency, true, address != NULL);
		}
		window->setup_ms = (unsigned)((lx_os_nanoseconds() - began) / 1000000);
		if (!error && sync) {
			struct nw_awdl_proto *proto = radio->awdl_proto;
			expired = nw_awdl_proto_expire_peers(proto, began / 1000000);
			uint64_t cutoff = began + 24000000;
			lx_os_lock();
			uint64_t ready = lx_os_nanoseconds();
			if (!window->rx.count && !window->received && ready < cutoff) {
				lx_os_sleep(window, cutoff - ready);
			}
			processed = window->rx.count;
			lx_os_unlock();
			expired += ingest_actions(window, proto, 0, processed);
			/* A local browse can solicit the first reply. Do not require
			 * a peer from a previous, possibly unrelated window. */
			if ((proto->peer_count || proto->service_tlv_len) && lx_os_nanoseconds() - began < 30000000) {
				error = send_frame(radio, vif, channel, NULL, 0);
				/* Allow a short burst without extending the ROC. Leave 10 ms
				 * for completions and stop dequeuing if WMI falls behind. */
				enum { burst = 6 };
				uint64_t deadline = began + 30000000;
				unsigned sent = 0;
				while (!error && proto->peer_count && sent < burst && lx_os_nanoseconds() < deadline) {
					lx_os_lock();
					unsigned received = window->received;
					lx_os_unlock();
					bool incoming = received != window->delivered;
					deliver_data(radio, window, received);
					if (lx_os_nanoseconds() >= deadline || atomic_read(&ar->num_pending_mgmt_tx) >= burst) {
						break;
					}
					uint8_t packet[NW_AWDL_MAX_ETH_FRAME];
					unsigned length = lx_os_awdl_dequeue(packet, sizeof(packet));
					if (length) {
						error = send_frame(radio, vif, channel, packet, length);
						sent++;
						continue;
					}
					lx_os_lock();
					uint64_t stamp = lx_os_nanoseconds();
					if (window->received == received && stamp < deadline) {
						uint64_t wait = deadline - stamp;
						/* ifnet_input queues IP processing on a separate thread. */
						lx_os_sleep(window, incoming ? min(wait, 1000000ull) : wait);
					}
					lx_os_unlock();
				}
				if (window->delivered) {
					lx_tell("lx: AWDL early input %u, TX %u\n", window->delivered, sent);
				}
			}
		}
		/* Reserve the end of the ROC for stopping the monitor. On the home
		 * channel the firmware would divert station traffic away from REO. */
		unsigned elapsed = (unsigned)((lx_os_nanoseconds() - began) / 1000000);
		if (!error && elapsed < listen_ms) {
			lx_pause_ms(listen_ms - elapsed);
		}
		int restore = up ? -lx_ath12k_awdl_filter(hw, frequency, false, false) : 0;
		lx_os_lock();
		__atomic_store_n(&radio->awdl, NULL, __ATOMIC_RELEASE);
		lx_os_unlock();
		window->ppdus = READ_ONCE(stats->status_ppdu_done) - ppdus;
		window->mpdus = READ_ONCE(stats->dest_mpdu_done) - mpdus;
		window->pending = READ_ONCE(stats->dest_mon_not_reaped) - pending;
		window->drops = READ_ONCE(stats->dest_mpdu_drop) - drops;
		int cancel = -radio->ops->cancel_remain_on_channel(hw, vif);
		ended = lx_os_nanoseconds() / 1000;
		window->left = (unsigned)lx_ath12k_awdl_drain(hw);
		lx_os_lock();
		radio->awdl_offchannel = false;
		lx_os_unlock();
		if (restore) {
			lx_tell("lx: AWDL filter restore failed: %d\n", restore);
		}
		if (!error) {
			error = restore ? restore : cancel;
		}
		if (error) {
			break;
		}
		mutex_unlock(&hw->wiphy->mtx);
		consume_actions(radio, window, processed, expired);
		if (!address || !radio->awdl_proto->service_tlv_len || window->setup_ms >= listen_ms) {
			error = window->setup_ms >= listen_ms ? ETIMEDOUT : 0;
			mutex_lock(&hw->wiphy->mtx);
			break;
		}
		frequency = next_channel(radio, frequency, ended);
		memset(window, 0, sizeof(*window));
		processed = expired = 0;
		window->frequency = frequency;
		nw_awdl_rx_ring_init(&window->rx, NULL, NULL);
		nw_awdl_rx_ring_set_enabled(&window->rx, true);
		unsigned size = lx_os_awdl_services(window->services, sizeof(window->services));
		mutex_lock(&hw->wiphy->mtx);
		if (!frequency || !size || take_services(radio, window, size)) {
			break;
		}
		channel = ieee80211_get_channel(hw->wiphy, frequency);
		if (!channel || (channel->flags & (IEEE80211_CHAN_DISABLED | IEEE80211_CHAN_RADAR))) {
			error = EINVAL;
			break;
		}
	}
	int stop = -lx_ath12k_awdl_monitor_delete(hw);
	if (stop) {
		lx_tell("lx: AWDL monitor cleanup failed: %d\n", stop);
		if (!error) {
			error = stop;
		}
	}
remove:
	radio->ops->remove_interface(hw, vif);
unlock:
	mutex_unlock(&hw->wiphy->mtx);
out:
	kfree(memory);
	kfree(window);
	return error;
}
