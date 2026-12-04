/* One read of each setting on the standalone WDS client. All access holds modem_lock. */
enum {
	WDS_DIAG_SUBSCRIPTION,
	WDS_DIAG_PROFILE,
	WDS_DIAG_COUNT,
};

enum wds_diag_phase {
	WDS_DIAG_IDLE,
	WDS_DIAG_PRE_REGISTRATION,
	WDS_DIAG_POST_REGISTRATION,
};

static const uint16_t modem_wds_diag_messages[WDS_DIAG_COUNT] = { 0x00b0u, 0x0049u };
static struct {
	uint64_t registered_ready, deadline;
	uint16_t txn[WDS_DIAG_COUNT];
	enum wds_diag_phase phase;
	unsigned attempted;
	bool dms_online, data_started, registered_once;
} modem_wds_diag;

static void
modem_wds_diag_log(unsigned i, const char *status, uint16_t txn, uint16_t error)
{
	bool post = modem_wds_diag.phase == WDS_DIAG_POST_REGISTRATION;
	printf("annibale-modem: WDS diagnostic msg=%#x phase=%s ready=%llu node=%u port=%u txn=%u status=%s error=%u\n",
	    modem_wds_diag_messages[i], post ? "post-registration" : "pre-registration",
	    post ? (unsigned long long)modem_wds_diag.registered_ready : 0ull,
	    qmi_slots[SLOT_WDS].node, qmi_slots[SLOT_WDS].port, txn, status, error);
}

static void
modem_wds_diag_cancel(const char *status)
{
	for (unsigned i = 0; i < WDS_DIAG_COUNT; i++) {
		if (modem_wds_diag.txn[i] != 0) {
			modem_wds_diag_log(i, status, modem_wds_diag.txn[i], 0);
			modem_wds_diag.txn[i] = 0;
		}
	}
	modem_wds_diag.phase = WDS_DIAG_IDLE;
}

static void
modem_wds_diag_dms_mode(bool online)
{
	modem_wds_diag.dms_online = online;
	if (!online && modem_wds_diag.phase == WDS_DIAG_PRE_REGISTRATION) {
		modem_wds_diag_cancel("dms-invalidated");
	}
}

static void
modem_wds_diag_sent(unsigned slot, uint16_t message)
{
	if (modem_uim_config_arg == 2 && slot == SLOT_WDS && message == QMI_WDS_START_NET_IF) {
		modem_wds_diag.data_started = true;
		modem_wds_diag_cancel("data-started");
	}
}

static void modem_wds_diag_poll(void);

static void
modem_wds_diag_nas(unsigned node, bool response, uint8_t reg)
{
	if (modem_uim_config_arg != 2 || node != QRTR_NODE_MPSS || !modem_nas_trace_enabled()) {
		return;
	}
	if (reg != 1u) {
		if (modem_wds_diag.phase == WDS_DIAG_POST_REGISTRATION) {
			modem_wds_diag_cancel("registration-lost");
		}
		modem_wds_diag.registered_ready = 0;
	} else if (response && nas_trace.role == 1u && nas_trace.ready != 0 &&
	    nas_trace.serving_ready == nas_trace.ready) {
		if (modem_wds_diag.registered_ready != nas_trace.ready) {
			modem_wds_diag_cancel("registration-changed");
			modem_wds_diag.registered_ready = nas_trace.ready;
			modem_wds_diag.registered_once = true;
			/* Registration can end before the worker's next service poll. */
			modem_wds_diag_poll();
		}
	}
}

static enum wds_diag_phase
modem_wds_diag_current(void)
{
	const struct qmi_svc_slot *wds = &qmi_slots[SLOT_WDS];
	if (!wds->online || wds->node != QRTR_NODE_MPSS || modem_wds_diag.data_started ||
	    wds_data_wanted || wds_pkt_handle != 0 || wds_pending_txn != 0) {
		return WDS_DIAG_IDLE;
	}
	if (nas_trace.ready != 0 && nas_trace.ready == modem_wds_diag.registered_ready &&
	    modem_status.reg_state == 1u) {
		return WDS_DIAG_POST_REGISTRATION;
	}
	return modem_wds_diag.dms_online && !modem_wds_diag.registered_once ?
	       WDS_DIAG_PRE_REGISTRATION : WDS_DIAG_IDLE;
}

static void
modem_wds_diag_poll(void)
{
	if (modem_uim_config_arg != 2 || modem_boot_arg != 3 || modem_wds_manual_arg != 1 ||
	    modem_no_wds_arg == 1 || !modem_nas_trace_enabled()) {
		return;
	}
	enum wds_diag_phase phase = modem_wds_diag_current();
	if (modem_wds_diag.phase != WDS_DIAG_IDLE && modem_wds_diag.phase != phase) {
		modem_wds_diag_cancel("invalidated");
	}
	if (phase == WDS_DIAG_IDLE) {
		return;
	}
	if (modem_wds_diag.attempted & (1u << phase)) {
		if (modem_wds_diag.phase != WDS_DIAG_IDLE && mach_absolute_time() >= modem_wds_diag.deadline) {
			modem_wds_diag_cancel("timeout");
		}
		return;
	}
	modem_wds_diag.attempted |= 1u << phase;
	modem_wds_diag.phase = phase;
	clock_interval_to_deadline(30u, NSEC_PER_SEC, &modem_wds_diag.deadline);
	/* The device's default 3GPP embedded profile. No profile contents are requested. */
	static const uint8_t profile_family[] = { 1u, 2u, 0u, 0u, 0u };
	for (unsigned i = 0; i < WDS_DIAG_COUNT; i++) {
		bool profile = i == WDS_DIAG_PROFILE;
		int error = modem_qmi_send(SLOT_WDS, modem_wds_diag_messages[i],
		    profile ? profile_family : NULL, profile ? sizeof(profile_family) : 0);
		if (error == 0) {
			modem_wds_diag.txn[i] = qmi_slots[SLOT_WDS].next_txn;
		}
		modem_wds_diag_log(i, error == 0 ? "sent" : "send-failed", modem_wds_diag.txn[i], 0);
	}
}

static const char *
modem_wds_diag_field(const uint8_t *tlvs, uint16_t len, uint8_t tag, uint16_t field_size,
    const uint8_t **out, uint16_t *error)
{
	const uint8_t *field = NULL;
	bool have_result = false;
	uint16_t result = 0;
	while (len >= 3u) {
		uint16_t size = tlvs[1] | ((uint16_t)tlvs[2] << 8);
		if (size > len - 3u) {
			return "malformed";
		}
		if (tlvs[0] == 2u) {
			if (have_result || size != 4u) {
				return "malformed";
			}
			have_result = true;
			result = tlvs[3] | ((uint16_t)tlvs[4] << 8);
			*error = tlvs[5] | ((uint16_t)tlvs[6] << 8);
		} else if (tlvs[0] == tag) {
			if (field != NULL || size != field_size) {
				return "malformed";
			}
			field = tlvs + 3;
		}
		len -= 3u + size;
		tlvs += 3u + size;
	}
	if (len != 0 || !have_result || result > 1u || (result == 0 && *error != 0)) {
		return "malformed";
	}
	if (result != 0) {
		return "rejected";
	}
	if (field == NULL) {
		return "missing";
	}
	*out = field;
	return NULL;
}

static const char *
modem_wds_diag_result(unsigned i, const uint8_t *tlvs, uint16_t len, uint16_t *error)
{
	const uint8_t *field;
	const char *status = i == WDS_DIAG_SUBSCRIPTION ?
	    modem_wds_diag_field(tlvs, len, 0x10u, 4u, &field, error) :
	    modem_wds_diag_field(tlvs, len, 0x01u, 1u, &field, error);
	if (status != NULL) {
		return status;
	}
	if (i == WDS_DIAG_PROFILE) {
		return "present";
	}
	static const char *const roles[] = { "default", "primary", "secondary", "tertiary" };
	uint32_t role = field[0] | ((uint32_t)field[1] << 8) |
	    ((uint32_t)field[2] << 16) | ((uint32_t)field[3] << 24);
	if (role == 0xffu) {
		return "dont-care";
	}
	return role < sizeof(roles) / sizeof(roles[0]) ? roles[role] : "unknown";
}

static void
modem_wds_diag_receive(uint8_t flags, uint16_t txn, uint16_t message, const uint8_t *tlvs, uint16_t len)
{
	if (flags != 2u || txn == 0) {
		return;
	}
	for (unsigned i = 0; i < WDS_DIAG_COUNT; i++) {
		if (message != modem_wds_diag_messages[i] || txn != modem_wds_diag.txn[i]) {
			continue;
		}
		bool current = modem_wds_diag_current() == modem_wds_diag.phase;
		if (!current || mach_absolute_time() >= modem_wds_diag.deadline) {
			modem_wds_diag_cancel(current ? "timeout" : "invalidated");
			return;
		}
		modem_wds_diag.txn[i] = 0;
		uint16_t error = 0;
		const char *status = modem_wds_diag_result(i, tlvs, len, &error);
		modem_wds_diag_log(i, status, txn, error);
		return;
	}
}
