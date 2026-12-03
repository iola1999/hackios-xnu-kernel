/* Standalone MPSS registration observations. All events are ordered by modem_lock. */
static uint32_t modem_nas_trace_arg, modem_nas_system_info_arg;
static struct {
	uint64_t seq, ready, serving_ready, system_info_deadline;
	uint16_t card_txn, slots_txn, app, system_info_txn;
	bool system_info_attempted;
	unsigned role;
	bool have_mapping;
	uint8_t present_count;
	uint8_t physical[UIM_MAX_PHYSICAL_SLOTS]; /* Indexed by logical slot; zero means no confirmed mapping. */
} nas_trace;

static bool
modem_nas_trace_enabled(void)
{
	return modem_nas_trace_arg == 1 && modem_bb_arg == 0;
}

static void
modem_nas_trace_log(const char *event, unsigned port, unsigned txn, unsigned value)
{
	printf("annibale-modem: NAS trace seq=%llu ticks=%llu ready=%llu event=%s port=%u txn=%u value=%u\n",
	    (unsigned long long)++nas_trace.seq, (unsigned long long)mach_absolute_time(),
	    (unsigned long long)nas_trace.ready, event, port, txn, value);
}

static void modem_wds_refresh_uim(void);

static void
modem_nas_trace_invalidate(const char *event, bool forget_mapping)
{
	if (nas_trace.ready != 0 && modem_pin_wds_enabled()) {
		modem_wds_refresh_uim();
		qmi_slots[SLOT_UIM].queried = false;
	}
	nas_trace.role = 0;
	nas_trace.card_txn = 0;
	nas_trace.serving_ready = 0;
	nas_trace.system_info_txn = 0;
	modem_pin.refresh_txn = 0;
	if (forget_mapping) {
		nas_trace.slots_txn = 0;
		nas_trace.have_mapping = false;
		nas_trace.present_count = 0;
		bzero(nas_trace.physical, sizeof(nas_trace.physical));
	}
	modem_nas_trace_log(event, 0, 0, 0);
	nas_trace.ready = 0;
}

static void
modem_nas_trace_service(unsigned slot, bool arrived, uint32_t node, uint32_t port)
{
	const struct qmi_svc_slot *old = &qmi_slots[slot];
	if ((slot != SLOT_NAS && slot != SLOT_UIM) || !modem_nas_trace_enabled() || !old->online) {
		return;
	}
	bool selected = old->node == node && old->port == port;
	if (arrived != selected) {
		modem_nas_trace_invalidate(slot == SLOT_UIM ? "uim-endpoint" : "nas-endpoint", slot == SLOT_UIM);
	}
}

static void
modem_nas_trace_sent(unsigned slot, uint16_t message, uint16_t txn, int error)
{
	const struct qmi_svc_slot *endpoint = &qmi_slots[slot];
	if (error != 0 || !modem_nas_trace_enabled() || endpoint->node != QRTR_NODE_MPSS) {
		return;
	}
	if (slot == SLOT_NAS && message == QMI_NAS_GET_SERVING_SYSTEM) {
		nas_trace.serving_ready = nas_trace.ready;
		modem_nas_trace_log("nas-send", endpoint->port, txn, 0);
	} else if (slot == SLOT_UIM && message == QMI_UIM_GET_CARD_STATUS) {
		modem_pin_invalidate(false);
		nas_trace.card_txn = txn;
	} else if (slot == SLOT_UIM && message == QMI_UIM_GET_SLOTS_STATUS) {
		modem_pin_invalidate(false);
		nas_trace.slots_txn = txn;
	}
}

/* The validated layout makes every card and app record safe to walk. */
static const uint8_t *
modem_nas_trace_app(const struct uim_card_layout *layout, uint16_t app)
{
	const uint8_t *card = layout->cards;
	for (unsigned s = 0; s < layout->ncards; s++) {
		const uint8_t *entry = card + 6u;
		for (unsigned a = 0; a < card[5]; a++, entry += 14u + entry[6]) {
			if (app == ((s << 8) | a)) {
				return card[0] == 1u ? entry : NULL;
			}
		}
		card = entry;
	}
	return NULL;
}

static bool
modem_pin_wds_ready(void)
{
	if (!modem_pin_wds_enabled()) {
		return true;
	}
	return nas_trace.ready != 0 && nas_trace.role == 1u && nas_trace.present_count == 1u &&
	    (modem_pin.status.state < ANNIBALE_MODEM_PIN_PENDING ||
	    (modem_pin.status.state == ANNIBALE_MODEM_PIN_ACCEPTED &&
	    modem_pin_matches_target(nas_trace.app, nas_trace.physical[nas_trace.app >> 8])));
}

static void
modem_nas_trace_card(const uint8_t *tlvs, uint16_t len, bool indication)
{
	uint16_t status_len, ext_len, validity_len;
	const uint8_t *status = annibale_qmi_find_tlv(tlvs, len, 0x10u, &status_len);
	const uint8_t *ext = annibale_qmi_find_tlv(tlvs, len, indication ? 0x12u : 0x13u, &ext_len);
	const uint8_t *validity = annibale_qmi_find_tlv(tlvs, len, indication ? 0x11u : 0x12u, &validity_len);
	struct uim_card_layout legacy, extended;
	bool legacy_ok = modem_uim_card_layout(status, status_len, false, &legacy);
	bool extended_ok = ext != NULL && modem_uim_card_layout(ext, ext_len, true, &extended) &&
	    (status == NULL || (legacy_ok && modem_uim_layout_agrees(&legacy, &extended)));
	const struct uim_card_layout *layout = ext != NULL ? &extended : &legacy;
	uint16_t app = 0;
	unsigned role = 0, assigned = 0;
	if (ext != NULL ? extended_ok : legacy_ok) {
		for (unsigned r = 0; r < layout->ngw; r++) {
			uint16_t index = modem_uim_session_index(layout->gw, layout->ngw, r, ext != NULL);
			if (index != 0xffffu) {
				assigned++;
				app = index;
				role = r + 1u;
			}
		}
	}
	unsigned slot = app >> 8;
	/* QCRIL treats omission of the optional validity array as no invalid slots. */
	bool qualified = assigned == 1 && slot < layout->ncards && nas_trace.physical[slot] != 0 &&
	    (validity == NULL || (validity_len == 1u + layout->ncards && validity[0] == layout->ncards &&
	    validity[1u + slot] == 1u));
	const uint8_t *entry = qualified ? modem_nas_trace_app(layout, app) : NULL;
	bool ready = entry != NULL && entry[0] == 2u && entry[1] == 7u;
	if (indication) {
		bool same_target = ready && role == 1u && nas_trace.present_count == 1u &&
		    modem_pin_matches_target(app, nas_trace.physical[slot]);
		bool same_confirmed = ready && nas_trace.ready != 0 && nas_trace.role == role &&
		    nas_trace.app == app && modem_pin_wds_enabled() && modem_pin_wds_ready();
		/* A repeated READY preserves the query that confirms idle or the confirmed session. */
		if (same_confirmed ||
		    (same_target && nas_trace.card_txn != 0 && nas_trace.card_txn == modem_pin.refresh_txn)) {
			return;
		}
		modem_nas_trace_invalidate("uim-card", false);
		if (same_target) {
			modem_pin_card_indication();
		}
		return;
	}
	uint16_t busy_len;
	const uint8_t *busy = annibale_qmi_find_tlv(tlvs, len, 0x15u, &busy_len);
	bool idle = busy != NULL && qualified && busy_len == 1u + layout->ncards &&
	    busy[0] == layout->ncards && busy[1u + slot] == 0u;
	ready = ready && idle;
	if (!ready || (nas_trace.ready != 0 && (nas_trace.role != role || nas_trace.app != app))) {
		modem_nas_trace_invalidate("uim-card", false);
	}
	if (ready && nas_trace.ready == 0) {
		nas_trace.role = role;
		nas_trace.app = app;
		nas_trace.ready = nas_trace.seq + 1;
		modem_nas_trace_log("ready", qmi_slots[SLOT_UIM].port, 0, role);
	}
	if (role == 1u && ready && nas_trace.present_count == 1u) {
		modem_pin_ready(app, nas_trace.physical[slot]);
	}
	if (role == 1u && entry != NULL && idle && nas_trace.present_count == 1u) {
		modem_pin_observe(app, nas_trace.physical[slot], entry);
	}
}

/* Validate singleton status fields and an exact successful QMI result before observing a reply. */
static bool
modem_nas_trace_uim_tlvs(const uint8_t *tlvs, uint16_t len, bool response)
{
	unsigned seen = 0;
	while (len >= 3u) {
		unsigned tag = tlvs[0];
		unsigned size = tlvs[1] | ((unsigned)tlvs[2] << 8);
		if (size > len - 3u) {
			return false;
		}
		unsigned bit = tag >= 0x10u && tag <= 0x15u ? 1u << (tag - 0x10u) : 0;
		if (response && tag == 0x02u) {
			bit = 1u << 6;
			if (size != 4u || tlvs[3] || tlvs[4] || tlvs[5] || tlvs[6]) {
				return false;
			}
		}
		if (seen & bit) {
			return false;
		}
		seen |= bit;
		len -= 3u + size;
		tlvs += 3u + size;
	}
	return len == 0 && (!response || (seen & (1u << 6)) != 0);
}

static void
modem_nas_trace_uim_rx(bool current, uint8_t flags, uint16_t message, uint16_t txn,
    const uint8_t *tlvs, uint16_t len)
{
	if (!current || !modem_nas_trace_enabled()) {
		return;
	}
	bool physical = message == QMI_UIM_GET_SLOTS_STATUS || message == 0x0048u;
	bool indication = message == 0x0032u || message == 0x0048u;
	if ((!physical && message != QMI_UIM_GET_CARD_STATUS && !indication) ||
	    flags != (indication ? 0x04u : 0x02u)) {
		return;
	}
	if (indication && !physical) {
		modem_pin_invalidate(false);
		if ((modem_pin.refresh_on_notice || modem_pin.refresh_txn != 0 ||
		    (modem_pin_wds_enabled() && nas_trace.ready != 0)) &&
		    modem_nas_trace_uim_tlvs(tlvs, len, false)) {
			modem_nas_trace_card(tlvs, len, true);
		} else {
			modem_nas_trace_invalidate("uim-card", false);
		}
		return;
	}
	uint16_t *pending = physical ? &nas_trace.slots_txn : &nas_trace.card_txn;
	if (!indication && (*pending == 0 || *pending != txn)) {
		return;
	}
	*pending = 0;
	if (!physical) {
		modem_pin.refresh_txn = 0;
	}
	modem_pin_invalidate(indication && physical);
	if (!modem_nas_trace_uim_tlvs(tlvs, len, !indication)) {
		modem_pin_invalidate(physical);
		modem_nas_trace_invalidate(physical ? "uim-slots" : "uim-card", physical);
		return;
	}
	if (physical) {
		uint16_t status_len;
		const uint8_t *status = annibale_qmi_find_tlv(tlvs, len, 0x10u, &status_len);
		uint8_t physical_map[sizeof(nas_trace.physical)] = {0};
		uint8_t present_count;
		if (!modem_uim_parse_phys_slots(status, status_len, physical_map, &present_count)) {
			modem_pin_invalidate(true);
			modem_nas_trace_invalidate("uim-slots", true);
			return;
		}
		if (indication || (nas_trace.have_mapping && (present_count != nas_trace.present_count ||
		    memcmp(nas_trace.physical, physical_map, sizeof(physical_map)) != 0))) {
			modem_pin_invalidate(true);
			modem_nas_trace_invalidate("uim-slots", true);
		}
		memcpy(nas_trace.physical, physical_map, sizeof(physical_map));
		nas_trace.have_mapping = true;
		nas_trace.present_count = present_count;
	} else {
		modem_nas_trace_card(tlvs, len, false);
	}
}

static void
modem_nas_trace_rx(uint32_t node, uint32_t port, uint16_t txn, const char *event, uint8_t reg)
{
	if (node == QRTR_NODE_MPSS && modem_nas_trace_enabled()) {
		modem_nas_trace_log(event, port, txn, reg);
	}
}
