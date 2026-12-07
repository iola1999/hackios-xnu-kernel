#include <sys/annibale_modem_observation.h>

/* Standalone MPSS registration observations. All events are ordered by modem_lock. */
static uint32_t modem_nas_trace_arg, modem_nas_system_info_arg;
static struct {
	uint64_t seq, ready, serving_ready, system_info_deadline;
	uint16_t card_txn, slots_txn, app, system_info_txn;
	bool system_info_attempted;
	unsigned role;
	bool have_mapping, refresh_card_after_mapping;
	uint8_t present_count;
	uint8_t physical[UIM_MAX_PHYSICAL_SLOTS]; /* Indexed by logical slot; zero means no confirmed mapping. */
	uint64_t observation_invalidated_ready;
	bool observation_card_reply, observation_nas_reply, card_after_dms_online;
} nas_trace;

static struct annibale_modem_observation modem_observation = {
	.pin1_retries = ANNIBALE_MODEM_OBSERVATION_UNKNOWN,
	.nas_registration = ANNIBALE_MODEM_OBSERVATION_UNKNOWN,
};

static bool
modem_nas_trace_enabled(void)
{
	return modem_nas_trace_arg == 1 && modem_bb_arg == 0;
}

static bool
modem_nas_trace_dms_online(void)
{
	return qmi_slots[SLOT_DMS].online &&
	       qmi_slots[SLOT_DMS].node == QRTR_NODE_MPSS && modem_loc_diag.dms_mode == 0;
}

#include "annibale_modem_enroll.inc"

static void
modem_observation_forget_nas(void)
{
	modem_observation.nas_ticks = 0;
	modem_observation.nas_registration = ANNIBALE_MODEM_OBSERVATION_UNKNOWN;
	modem_observation.nas_source = ANNIBALE_MODEM_NAS_UNKNOWN;
	nas_trace.observation_nas_reply = false;
}

static void
modem_observation_forget_card(void)
{
	modem_enroll_invalidate(false);
	nas_trace.observation_card_reply = false;
	nas_trace.card_after_dms_online = false;
	modem_observation.ready_interval = 0;
	modem_observation.target_confirmed = 0;
	modem_observation.uim_ticks = 0;
	modem_observation.primary_gw = ANNIBALE_MODEM_GW_UNKNOWN;
	modem_observation.app_state = 0;
	modem_observation.pin1_state = 0;
	modem_observation.pin1_retries = ANNIBALE_MODEM_OBSERVATION_UNKNOWN;
}

static void
modem_nas_trace_line(const char *event, unsigned port, unsigned txn, unsigned value, const char *suffix)
{
	printf("annibale-modem: NAS trace seq=%llu ticks=%llu ready=%llu event=%s port=%u txn=%u value=%u%s\n",
	    (unsigned long long)++nas_trace.seq, (unsigned long long)mach_absolute_time(),
	    (unsigned long long)nas_trace.ready, event, port, txn, value, suffix);
}

static void
modem_nas_trace_log(const char *event, unsigned port, unsigned txn, unsigned value)
{
	modem_nas_trace_line(event, port, txn, value, "");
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
	nas_trace.refresh_card_after_mapping = false;
	nas_trace.serving_ready = 0;
	nas_trace.system_info_txn = 0;
	modem_pin.refresh_txn = 0;
	if (forget_mapping) {
		modem_enroll_invalidate(true);
		nas_trace.observation_invalidated_ready = 0;
		nas_trace.slots_txn = 0;
		nas_trace.have_mapping = false;
		nas_trace.present_count = 0;
		bzero(nas_trace.physical, sizeof(nas_trace.physical));
	}
	modem_observation_forget_card();
	modem_observation_forget_nas();
	modem_nas_trace_log(event, 0, 0, 0);
	nas_trace.ready = 0;
}

static void
modem_nas_trace_ssr(void)
{
	modem_observation.mpss_session++;
	modem_nas_trace_invalidate("mpss-ssr", true);
}

static void
modem_nas_trace_dms_lost(void)
{
	nas_trace.card_after_dms_online = false;
	if (nas_trace.ready != 0 || modem_enroll.phase == ENROLL_CONFIRMED) {
		modem_nas_trace_invalidate("dms-offline", false);
	}
	modem_enroll_invalidate(true);
}

static void
modem_nas_trace_service(unsigned slot, bool arrived, uint32_t node, uint32_t port)
{
	const struct qmi_svc_slot *old = &qmi_slots[slot];
	if (!modem_nas_trace_enabled() || !old->online) {
		return;
	}
	bool selected = old->node == node && old->port == port;
	if (arrived != selected) {
		if (slot == SLOT_NAS && modem_enroll.phase == ENROLL_REREAD) {
			/* NAS changed before READY; the current UIM reread still owns its reply. */
			nas_trace.serving_ready = 0;
			nas_trace.system_info_txn = 0;
			modem_observation_forget_nas();
			modem_nas_trace_log("nas-endpoint", 0, 0, 0);
		} else if (slot == SLOT_NAS || slot == SLOT_UIM) {
			modem_nas_trace_invalidate(slot == SLOT_UIM ? "uim-endpoint" : "nas-endpoint", slot == SLOT_UIM);
		} else if (slot == SLOT_DMS) {
			modem_nas_trace_dms_lost();
		}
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
		nas_trace.observation_nas_reply = nas_trace.ready == modem_observation.ready_interval;
		modem_nas_trace_log("nas-send", endpoint->port, txn, 0);
	} else if (slot == SLOT_UIM && message == QMI_UIM_GET_CARD_STATUS) {
		modem_pin_invalidate(false);
		modem_enroll_invalidate(false);
		nas_trace.card_txn = txn;
		nas_trace.refresh_card_after_mapping = false;
		nas_trace.observation_card_reply = true;
		nas_trace.card_after_dms_online = modem_nas_trace_dms_online();
	} else if (slot == SLOT_UIM && message == QMI_UIM_GET_SLOTS_STATUS) {
		modem_pin_invalidate(false);
		modem_enroll_invalidate(false);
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

static void
modem_uim_trace_primary_candidate(const struct uim_card_layout *layout, bool extended,
    const uint8_t *validity, uint16_t validity_len, const uint8_t *busy, uint16_t busy_len,
    uint16_t txn)
{
	/* This is a card-state observation, not a subscription enablement decision. */
	if (txn == 0 || modem_boot_arg != 3 || modem_no_wds_arg != 1 || !modem_nas_trace_dms_online() ||
	    !nas_trace.have_mapping || nas_trace.slots_txn != 0 ||
	    nas_trace.present_count != 1u || nas_trace.physical[0] != 1u ||
	    layout->ngw < 2u || layout->ncards == 0 || layout->cards[0] != 1u ||
	    layout->cards[4] != 0 || busy == NULL || busy_len != 1u + layout->ncards ||
	    busy[0] != layout->ncards || busy[1] != 0 ||
	    (validity != NULL && (validity_len != 1u + layout->ncards ||
	    validity[0] != layout->ncards || validity[1] != 1u))) {
		return;
	}
	for (unsigned r = 0; r < layout->ngw; r++) {
		if (modem_uim_session_index(layout->gw, layout->ngw, r, extended) != 0xffffu) {
			return;
		}
	}
	const uint8_t *entry = layout->cards + 6u;
	const uint8_t *usim = NULL;
	unsigned index = 0;
	for (unsigned a = 0; a < layout->cards[5]; a++, entry += 14u + entry[6]) {
		if (entry[0] == 2u && usim == NULL) {
			usim = entry;
			index = a;
		}
	}
	for (unsigned s = 1; s < layout->ncards; s++) {
		if (entry[0] != 0u && entry[0] != 2u) {
			return;
		}
		unsigned apps = entry[5];
		entry += 6u;
		for (unsigned a = 0; a < apps; a++) {
			entry += 14u + entry[6];
		}
	}
	if (usim != NULL && (usim[1] == 1u || usim[1] == 7u) && usim[6] != 0u) {
		printf("annibale-modem: QMI UIM primary GW preflight txn=%u physical=1 logical=1 app=%u state=%u\n",
		    txn, index, usim[1]);
		modem_enroll_observe(usim, index, layout->cards[1]);
	}
}

static void
modem_observation_card(const struct uim_card_layout *layout, bool extended,
    const uint8_t *validity, uint16_t validity_len, bool target_confirmed)
{
	modem_observation_forget_card();
	modem_observation.uim_ticks = mach_absolute_time();
	if (layout->ngw == 0) {
		return;
	}
	uint16_t primary = modem_uim_session_index(layout->gw, layout->ngw, 0, extended);
	if (primary == 0xffffu) {
		modem_observation.primary_gw = ANNIBALE_MODEM_GW_UNASSIGNED;
		return;
	}
	const uint8_t *entry = modem_nas_trace_app(layout, primary);
	unsigned slot = primary >> 8;
	if (entry == NULL || (validity != NULL && (validity_len != 1u + layout->ncards ||
	    validity[0] != layout->ncards || validity[slot + 1u] != 1u))) {
		return;
	}
	modem_observation.primary_gw = ANNIBALE_MODEM_GW_ASSIGNED;
	if (entry[0] != 2u || !target_confirmed) {
		return;
	}
	modem_observation.target_confirmed = 1;
	if (nas_trace.role == 1u && nas_trace.app == primary && entry[1] == 7u &&
	    nas_trace.ready != nas_trace.observation_invalidated_ready) {
		modem_observation.ready_interval = nas_trace.ready;
	}
	if (entry[1] <= 7u) {
		modem_observation.app_state = entry[1];
	}
	const uint8_t *pin = entry + 7u + entry[6];
	if (pin[0] == 0u && pin[1] >= 1u && pin[1] <= 5u) {
		modem_observation.pin1_state = pin[1];
		modem_observation.pin1_retries = pin[2];
	}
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
modem_nas_trace_card(const uint8_t *tlvs, uint16_t len, bool indication, bool observe, uint16_t txn)
{
	uint16_t preflight_txn = nas_trace.card_after_dms_online ? txn : 0;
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
	bool layout_ok = ext != NULL ? extended_ok : legacy_ok;
	if (layout_ok) {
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
		if (modem_enroll.phase == ENROLL_REPLY || modem_enroll.phase == ENROLL_REREAD) {
			/* A card notice may precede the response or the confirming read. */
			bool same = assigned == 1 && role == 1u && modem_enroll_same_application(app, entry);
			if (!same && layout_ok && assigned == 0) {
				same = modem_enroll_same_application(modem_enroll.app,
				    modem_nas_trace_app(layout, modem_enroll.app));
			}
			if (!same) {
				modem_enroll_finish("unexpected card notice");
			} else {
				if (modem_enroll.phase == ENROLL_REREAD && nas_trace.card_txn == modem_enroll.txn) {
					nas_trace.observation_card_reply = true;
				}
				return;
			}
		}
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
	bool target_confirmed = role == 1u && idle && nas_trace.have_mapping && nas_trace.present_count == 1u;
	bool current_target = ready && target_confirmed && nas_trace.physical[slot] == 1u;
	ready = ready && idle;
	if (modem_enroll.phase == ENROLL_CONFIRMED &&
	    (!current_target || !modem_enroll_same_application(app, entry))) {
		modem_enroll_finish("confirmed application lost");
	}
	bool enroll_target = role == 1u && nas_trace.have_mapping && nas_trace.present_count == 1u &&
	    qualified && nas_trace.physical[slot] == 1u;
	bool enrolled = modem_enroll_verify(txn, enroll_target, app, entry, current_target);
	if (modem_enroll.phase != ENROLL_UNUSED && modem_enroll.phase != ENROLL_CONFIRMED) {
		ready = false;
	}
	if (!ready || (nas_trace.ready != 0 && (nas_trace.role != role || nas_trace.app != app))) {
		modem_nas_trace_invalidate("uim-card", false);
	}
	bool reaffirmed = ready && observe && target_confirmed && nas_trace.observation_invalidated_ready != 0;
	if (reaffirmed) {
		/* This card reply was requested after the notice. Require a new NAS query, too. */
		nas_serving_txn = 0;
		nas_trace.serving_ready = 0;
		qmi_slots[SLOT_NAS].queried = false;
	}
	if (enrolled) {
		nas_serving_txn = 0;
		qmi_slots[SLOT_NAS].queried = false;
	}
	if (ready && (nas_trace.ready == 0 || reaffirmed || enrolled)) {
		modem_observation_forget_nas();
		nas_trace.role = role;
		nas_trace.app = app;
		nas_trace.ready = nas_trace.seq + 1;
		modem_nas_trace_log("ready", qmi_slots[SLOT_UIM].port, 0, role);
	}
	if (layout_ok && observe) {
		modem_observation_card(layout, ext != NULL, validity, validity_len, target_confirmed);
		modem_uim_trace_primary_candidate(layout, ext != NULL, validity, validity_len, busy, busy_len, preflight_txn);
		nas_trace.observation_invalidated_ready = 0;
	}
	if (role == 1u && ready && nas_trace.present_count == 1u) {
		modem_pin_ready(app, nas_trace.physical[slot]);
	}
	if (role == 1u && entry != NULL && idle && nas_trace.present_count == 1u) {
		modem_pin_observe(app, nas_trace.physical[slot], entry);
	}
}

static void
modem_nas_trace_uim_rx(bool current, uint8_t flags, uint16_t message, uint16_t txn,
    const uint8_t *tlvs, uint16_t len)
{
	if (!current || !modem_nas_trace_enabled()) {
		return;
	}
	if (message == QMI_UIM_CHANGE_PROVISIONING_SESSION) {
		modem_enroll_receive(flags, txn, tlvs, len);
		return;
	}
	bool physical = message == QMI_UIM_GET_SLOTS_STATUS || message == 0x0048u;
	bool indication = message == 0x0032u || message == 0x0048u;
	if ((!physical && message != QMI_UIM_GET_CARD_STATUS && !indication) ||
	    flags != (indication ? 0x04u : 0x02u)) {
		return;
	}
	if (indication && !physical) {
		/* A replacement can keep the endpoint, slot and application index. */
		if (modem_enroll.phase == ENROLL_CONFIRMED) {
			modem_enroll_finish("card status changed");
		}
		if (nas_trace.ready != 0) {
			nas_trace.observation_invalidated_ready = nas_trace.ready;
		}
		nas_trace.system_info_txn = 0;
		modem_observation_forget_card();
		modem_observation_forget_nas();
		modem_pin_invalidate(false);
		bool valid_notice = modem_uim_status_tlvs(tlvs, len, false);
		bool enrolling = modem_enroll.phase == ENROLL_REPLY || modem_enroll.phase == ENROLL_REREAD;
		if (!valid_notice && enrolling) {
			modem_enroll_finish("invalid card notice");
		}
		if (valid_notice && (modem_pin.refresh_on_notice || modem_pin.refresh_txn != 0 ||
		    (modem_pin_wds_enabled() && nas_trace.ready != 0) || enrolling)) {
			modem_nas_trace_card(tlvs, len, true, false, 0);
		} else {
			modem_nas_trace_invalidate("uim-card", false);
		}
		if (nas_trace.observation_invalidated_ready != 0 && modem_pin.refresh_txn == 0 &&
		    modem_uim_valid_card_status(tlvs, len, true)) {
			qmi_slots[SLOT_UIM].queried = false;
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
	if (!modem_uim_status_tlvs(tlvs, len, !indication)) {
		if (!physical && (modem_enroll.phase == ENROLL_CONFIRMED ||
		    (modem_enroll.phase == ENROLL_REREAD && txn == modem_enroll.txn))) {
			modem_enroll_finish("invalid card status");
		}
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
		bool first_mapping = !nas_trace.have_mapping &&
		    modem_observation.primary_gw == ANNIBALE_MODEM_GW_ASSIGNED &&
		    memcmp(nas_trace.physical, physical_map, sizeof(physical_map)) != 0;
		bool primary_preflight = modem_boot_arg == 3 && modem_no_wds_arg == 1 &&
		    modem_nas_trace_dms_online() && physical_map[0] == 1u &&
		    modem_observation.primary_gw == ANNIBALE_MODEM_GW_UNASSIGNED;
		/* Preflight also waits for an outstanding refresh of an unchanged slot map. */
		if (!indication && nas_trace.card_txn == 0 && present_count == 1 &&
		    (first_mapping || primary_preflight)) {
			nas_trace.refresh_card_after_mapping = true;
		}
		memcpy(nas_trace.physical, physical_map, sizeof(physical_map));
		nas_trace.have_mapping = true;
		nas_trace.present_count = present_count;
	} else {
		bool observe = nas_trace.observation_card_reply;
		nas_trace.observation_card_reply = false;
		modem_nas_trace_card(tlvs, len, false, observe, txn);
	}
}

static bool
modem_observation_nas(uint32_t node, bool response, uint8_t reg)
{
	if (node != QRTR_NODE_MPSS || !modem_nas_trace_enabled()) {
		return false;
	}
	bool current = nas_trace.ready == modem_observation.ready_interval &&
	    (!response || nas_trace.observation_nas_reply);
	if (current) {
		modem_observation.nas_ticks = mach_absolute_time();
		modem_observation.nas_registration = reg;
		modem_observation.nas_source = response ? ANNIBALE_MODEM_NAS_MATCHED_REPLY : ANNIBALE_MODEM_NAS_INDICATION;
	}
	nas_trace.observation_nas_reply = false;
	return current && modem_observation.ready_interval != 0;
}

static void
modem_observation_read(struct annibale_modem_observation *out)
{
	*out = modem_observation;
	out->ap_state = (uint8_t)modem_status.state;
}

static void
modem_nas_trace_rx(uint32_t node, uint32_t port, uint16_t txn, const char *event, uint8_t reg,
    uint8_t ps_attach)
{
	static const char *const attach_fields[] = { " ps_attach=0", " ps_attach=1", " ps_attach=2" };
	if (node == QRTR_NODE_MPSS && modem_nas_trace_enabled()) {
		const char *suffix = ps_attach < sizeof(attach_fields) / sizeof(attach_fields[0]) ?
		    attach_fields[ps_attach] : "";
		modem_nas_trace_line(event, port, txn, reg, suffix);
	}
}
