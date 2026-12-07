static const char *
modem_rat_to_string(uint8_t rat_code)
{
	switch (rat_code) {
	case 0x00: return "None";
	case 0x04: return "GSM";
	case 0x05:
	case 0x09: return "3G";
	case 0x08: return "LTE";
	case 0x0c: return "5G";
	default: return "Unknown";
	}
}

/* Require an unambiguous Serving System TLV and the exact response result. */
static bool
modem_nas_serving_tlvs(const uint8_t *tlvs, uint16_t len, bool response, uint8_t *ps_attach)
{
	bool serving = false, result = false;
	while (len >= 3u) {
		uint8_t id = tlvs[0];
		uint16_t size = tlvs[1] | ((uint16_t)tlvs[2] << 8);
		if (size > len - 3u) {
			return false;
		}
		if (id == 0x01u) {
			if (serving || size < 5u) {
				return false;
			}
			/* Registration, CS Attach and PS Attach precede the network and RAT list. */
			*ps_attach = tlvs[5];
			serving = true;
		} else if (id == 0x02u && response) {
			if (result || size != 4u || tlvs[3] != 0 || tlvs[4] != 0 || tlvs[5] != 0 || tlvs[6] != 0) {
				return false;
			}
			result = true;
		}
		len -= 3u + size;
		tlvs += 3u + size;
	}
	return len == 0 && serving && (!response || result);
}

/* Report only selected fields from the same-build LTE and NR System Info aggregates. */
static bool
modem_nas_system_info_report(const char *label, const uint8_t *tlvs, uint16_t len)
{
	static const uint8_t tags[] = { 2u, 0x14u, 0x19u, 0x4au, 0x4bu };
	static const unsigned sizes[] = { 4u, 3u, 29u, 3u, 29u };
	unsigned seen = 0;
	for (unsigned off = 0; off < len;) {
		if (len - off < 3u) {
			return false;
		}
		unsigned size = tlvs[off + 1u] | ((unsigned)tlvs[off + 2u] << 8);
		if (size > len - off - 3u) {
			return false;
		}
		for (unsigned i = 0; i < sizeof(tags); i++) {
			if (tlvs[off] == tags[i]) {
				if (size != sizes[i] || (seen & (1u << i))) {
					return false;
				}
				seen |= 1u << i;
				break;
			}
		}
		off += 3u + size;
	}
	uint16_t result, error;
	if (!(seen & 1u) || !svc_qmi_read_result(tlvs, len, &result, &error) || result != 0u || error != 0u) {
		return false;
	}
	for (unsigned i = 1; i < sizeof(tags); i += 2u) {
		const uint8_t *service = annibale_qmi_find_tlv(tlvs, len, tags[i], NULL);
		const uint8_t *system = annibale_qmi_find_tlv(tlvs, len, tags[i + 1u], NULL);
		/* The common domain pair precedes the reject-valid/domain/cause triplet. A missing field prints -1. */
		int domain = system != NULL && system[0] == 1u && system[1] <= 4u ? system[1] : -1;
		bool reject = system != NULL && system[16] == 1u && system[17] <= 4u;
		printf("annibale-modem: %s rat=%s service=%d true_service=%d domain=%d reject_domain=%d reject=%d\n",
		    label, i == 1u ? "LTE" : "NR", service != NULL && service[0] <= 4u ? service[0] : -1,
		    service != NULL && service[1] <= 4u ? service[1] : -1, domain,
		    reject ? system[17] : -1, reject ? system[18] : -1);
	}
	return true;
}

/* Network Reject Indication: RAT, domain and cause. Do not log the optional PLMN or CSG identity. */
static bool
modem_nas_reject_report(const char *label, const uint8_t *tlvs, uint16_t len)
{
	uint8_t fields[3];
	unsigned seen = 0;
	while (len >= 3u) {
		unsigned tag = tlvs[0], width = tlvs[1] | ((unsigned)tlvs[2] << 8);
		if (width > len - 3u) {
			return false;
		}
		if (tag >= 1u && tag <= 3u) {
			unsigned bit = 1u << (tag - 1u);
			if (width != 1u || (seen & bit)) {
				return false;
			}
			fields[tag - 1u] = tlvs[3];
			seen |= bit;
		}
		tlvs += 3u + width;
		len -= 3u + width;
	}
	if (len != 0 || seen != 7u) {
		return false;
	}
	printf("annibale-modem: %s network reject rat=%s domain=%u cause=%u\n", label,
	    modem_rat_to_string(fields[0]), fields[1], fields[2]);
	return true;
}

#define NAS_SET_SELECTION_PREF          0x0033u

/*
 * modem_nas_usage=2: data-centric usage until the modem power cycles, for a session without IMS voice.
 * Activating a subscription loads its voice-centric setting again, so send after each SIM READY.
 */
static uint32_t modem_nas_usage_arg;
static struct {
	uint16_t txn;
	bool sent;
} nas_usage;

static void
modem_nas_usage_poll(void)
{
	/* Change Duration 0 (until power cycle), Usage Preference 2 (data centric). */
	static const uint8_t tlvs[] = { 0x17, 1, 0, 0, 0x21, 4, 0, 2, 0, 0, 0 };
	if (modem_status.sim_state != 2) {
		nas_usage.sent = false;
	}
	if (modem_nas_usage_arg != 2 || modem_boot_arg != 3 || modem_bb_arg != 0 || nas_usage.sent ||
	    modem_status.sim_state != 2 || !qmi_slots[SLOT_NAS].online || qmi_slots[SLOT_NAS].node != QRTR_NODE_MPSS) {
		return;
	}
	nas_usage.sent = true;
	nas_usage.txn = modem_qmi_send(SLOT_NAS, NAS_SET_SELECTION_PREF, tlvs, sizeof(tlvs)) == 0 ?
	    qmi_slots[SLOT_NAS].next_txn : 0;
}

#define NAS_CHANGE_REGISTER_INDICATIONS 0x0003u
#define NAS_CHANGE_SELECTION_PREF       0x0034u
#define NAS_CHANGE_NETWORK_REJECT       0x0068u

static void
modem_nas_selection_report(const char *label, const uint8_t *tlvs, uint16_t len)
{
	/* Only report selection settings; skip identities and the selected PLMN. */
	static const struct { uint8_t tag, width; } fields[] = {
		{0x10, 1}, {0x11, 2}, {0x16, 1}, {0x18, 4}, {0x1d, 4}, {0x22, 2}, {0x1f, 4}, {0x20, 4},
	};
	int values[sizeof(fields) / sizeof(fields[0])];
	unsigned seen = 0;
	for (unsigned i = 0; i < sizeof(values) / sizeof(values[0]); i++) {
		values[i] = -1;
	}
	/* The caller already validated framing and the unique Result TLV. */
	for (; len != 0;) {
		unsigned width = tlvs[1] | ((unsigned)tlvs[2] << 8);
		for (unsigned i = 0; i < sizeof(values) / sizeof(values[0]); i++) {
			if (tlvs[0] != fields[i].tag) {
				continue;
			}
			if (width != fields[i].width || (seen & (1u << i))) {
				printf("annibale-modem: %s invalid selection preference\n", label);
				return;
			}
			seen |= 1u << i;
			uint32_t value = 0;
			for (unsigned j = 0; j < width; j++) {
				value |= (uint32_t)tlvs[3 + j] << (8u * j);
			}
			values[i] = value <= 0xffffu ? (int)value : -1;
			break;
		}
		tlvs += 3u + width;
		len -= 3u + width;
	}
	printf("annibale-modem: %s selection emergency=%d mode_mask=%d network=%d domain=%d restriction=%d disabled_mask=%d usage=%d voice=%d\n",
	    label, values[0], values[1], values[2], values[3], values[4], values[5], values[6], values[7]);
}

/* modem_nas_system_info=2: each registration change reads system info, selection preference and signal. */
static struct {
	uint16_t txn, message;
	uint8_t reg;
	bool indications;
} nas_change = { .reg = UINT8_MAX };

static void
modem_nas_change_send(uint16_t message)
{
	nas_change.message = message;
	nas_change.txn = modem_qmi_send(SLOT_NAS, message, NULL, 0) == 0 ? qmi_slots[SLOT_NAS].next_txn : 0;
}

static void
modem_nas_change_diag(uint32_t node, uint8_t reg)
{
	static const uint8_t indications[] = { 0x13, 1, 0, 1, 0x21, 2, 0, 1, 0 };
	if (modem_nas_system_info_arg != 2 || !modem_nas_trace_enabled() || node != QRTR_NODE_MPSS) {
		return;
	}
	if (!nas_change.indications) {
		nas_change.indications = modem_qmi_send(SLOT_NAS, NAS_CHANGE_REGISTER_INDICATIONS, indications,
		    sizeof(indications)) == 0;
	}
	if (reg != nas_change.reg && nas_change.txn == 0) {
		nas_change.reg = reg;
		modem_nas_change_send(QMI_NAS_GET_SYSTEM_INFO);
	}
}

/* Returns true when the message belongs only to the change diagnostics. */
static bool
modem_nas_change_receive(uint8_t flags, uint16_t txn, uint16_t msg_id, const uint8_t *tlvs, uint16_t len)
{
	if (modem_nas_system_info_arg != 2 || !modem_nas_trace_enabled()) {
		return false;
	}
	if (flags == 0x04u && msg_id == NAS_CHANGE_NETWORK_REJECT) {
		(void)modem_nas_reject_report("NAS", tlvs, len);
		return true;
	}
	if (flags != 0x02u || txn == 0 || txn != nas_change.txn || msg_id != nas_change.message) {
		return false;
	}
	nas_change.txn = 0;
	uint16_t result = UINT16_MAX, error = UINT16_MAX;
	bool ok = svc_qmi_read_exact_result(tlvs, len, &result, &error) && result == 0;
	if (msg_id == QMI_NAS_GET_SYSTEM_INFO) {
		if (!ok || !modem_nas_system_info_report("NAS change system info", tlvs, len)) {
			printf("annibale-modem: NAS change system info result=%u error=%u\n", result, error);
		}
		modem_nas_change_send(NAS_CHANGE_SELECTION_PREF);
		return true;
	}
	if (msg_id == NAS_CHANGE_SELECTION_PREF) {
		if (ok) {
			modem_nas_selection_report("NAS change", tlvs, len);
		}
		modem_nas_change_send(QMI_NAS_GET_SIG_INFO);
		return true;
	}
	int16_t rsrp = -140;
	uint8_t bars = 0;
	bool parsed = ok && annibale_qmi_nas_parse_signal(tlvs, len, false, &rsrp, &bars);
	printf("annibale-modem: NAS change signal parsed=%u rsrp=%d bars=%u\n", parsed, rsrp, bars);
	return false;   /* the ordinary handler below also records the signal */
}

static void
modem_nas_system_info_submit(unsigned node, unsigned port)
{
	if (modem_nas_system_info_arg != 1 || !modem_nas_trace_enabled() ||
	    (modem_no_wds_arg != 1 && modem_wds_manual_arg != 1) || node != QRTR_NODE_MPSS || nas_trace.role != 1u ||
	    nas_trace.ready == 0 || nas_trace.serving_ready != nas_trace.ready || nas_trace.system_info_attempted) {
		return;
	}
	nas_trace.system_info_attempted = true;
	if (modem_qmi_send(SLOT_NAS, QMI_NAS_GET_SYSTEM_INFO, NULL, 0) == 0) {
		nas_trace.system_info_txn = qmi_slots[SLOT_NAS].next_txn;
		clock_interval_to_deadline(30u, NSEC_PER_SEC, &nas_trace.system_info_deadline);
		modem_nas_trace_log("nas-system-info-send", port, nas_trace.system_info_txn, 0);
	} else {
		modem_nas_trace_log("nas-system-info-send-failed", port, 0, 0);
	}
}

static void
modem_nas_set_registration(uint8_t reg)
{
	modem_status.reg_state = reg;
	if (reg == 1 && modem_status.state < MODEM_STATE_REGISTERED) {
		modem_status.state = MODEM_STATE_REGISTERED;
	} else if (reg != 1 && modem_status.state == MODEM_STATE_REGISTERED) {
		modem_status.state = MODEM_STATE_QMI_READY;
	}
}

static void
modem_nas_forget_endpoint(void)
{
	nas_serving_txn = 0;
	nas_usage.sent = false;
	nas_usage.txn = 0;
	modem_nas_set_registration(0);
	modem_status.mcc = modem_status.mnc = 0;
	modem_status.operator_name[0] = '\0';
	strlcpy(modem_status.rat, "None", sizeof(modem_status.rat));
	modem_status.signal_bars = 0;
	modem_status.rsrp_dbm = -140;
}

static void
modem_nas_receive(uint32_t node, uint32_t port, uint8_t flags, uint16_t txn,
    uint16_t msg_id, const uint8_t *tlvs, uint16_t tlv_len)
{
	struct qmi_svc_slot *slot = &qmi_slots[SLOT_NAS];
	if (!slot->online || node != slot->node || port != slot->port) {
		return;
	}
	if (modem_nas_change_receive(flags, txn, msg_id, tlvs, tlv_len)) {
		return;
	}
	if (msg_id == NAS_SET_SELECTION_PREF) {
		uint16_t result = UINT16_MAX, error = UINT16_MAX;
		if (flags == 0x02u && txn != 0 && txn == nas_usage.txn) {
			nas_usage.txn = 0;
			(void)svc_qmi_read_exact_result(tlvs, tlv_len, &result, &error);
			printf("annibale-modem: NAS data-centric usage until power cycle result=%u error=%u\n", result, error);
		}
		return;
	}
	if (msg_id == QMI_NAS_GET_SYSTEM_INFO) {
		if (flags == 0x02u && txn != 0 && txn == nas_trace.system_info_txn) {
			nas_trace.system_info_txn = 0;
			if (mach_absolute_time() < nas_trace.system_info_deadline) {
				bool valid = modem_nas_system_info_report("NAS system info", tlvs, tlv_len);
				modem_nas_trace_log(valid ? "nas-system-info-response" : "nas-system-info-invalid",
				    port, txn, 0);
			}
		}
		return;
	}
	if (msg_id == QMI_NAS_GET_SERVING_SYSTEM) {
		bool response = flags == 0x02u;
		if (response) {
			if (nas_serving_txn == 0 || txn != nas_serving_txn) {
				return;
			}
			nas_serving_txn = 0;
		} else if (flags != 0x04u) {
			return;
		}
		uint8_t ps_attach = UINT8_MAX;
		if (!modem_nas_serving_tlvs(tlvs, tlv_len, response, &ps_attach)) {
			if (response) {
				if (node == QRTR_NODE_MPSS && modem_nas_trace_enabled()) {
					modem_observation_forget_nas();
				}
				modem_nas_trace_rx(node, port, txn, "nas-rejected", 0, UINT8_MAX);
			}
			return;
		}
		uint8_t reg = 0, rat = 0;
		uint16_t mcc = 0, mnc = 0;
		if (annibale_qmi_nas_parse_serving(tlvs, tlv_len, &reg, &rat, &mcc, &mnc,
		    modem_status.operator_name, sizeof(modem_status.operator_name))) {
			/* Recovery still needs a matching reply after an indication supersedes its query. */
			if (!response && wds_refresh == WDS_REFRESH_NAS && node == QRTR_NODE_MPSS &&
			    (nas_serving_txn != 0 || (modem_wds_manual_arg == 1 && reg == 1))) {
				slot->queried = false;
			}
			/* A valid indication supersedes any query sent before it. */
			nas_serving_txn = 0;
			modem_nas_set_registration(reg);
			bool current_ready = modem_observation_nas(node, response, reg);
			if (wds_refresh == WDS_REFRESH_NAS && response && node == QRTR_NODE_MPSS &&
			    (modem_wds_manual_arg != 1 || reg == 1)) {
				wds_refresh = WDS_REFRESH_NONE;
			}
			modem_nas_trace_rx(node, port, response ? txn : 0, response ? "nas-response" : "nas-indication",
			    reg, current_ready ? ps_attach : UINT8_MAX);
			if (mcc != 0) {
				modem_status.mcc = mcc;
				modem_status.mnc = mnc;
			}
			strlcpy(modem_status.rat, modem_rat_to_string(rat), sizeof(modem_status.rat));
			printf("annibale-modem: QMI NAS reg=%u rat=%s\n", reg, modem_status.rat);
			modem_nas_change_diag(node, reg);
			modem_wds_diag_nas(node, response, reg);
			if (reg != 2u) {
				nas_trace.system_info_txn = 0;
			} else if (response) {
				modem_nas_system_info_submit(node, port);
			}
		} else if (response) {
			if (node == QRTR_NODE_MPSS && modem_nas_trace_enabled()) {
				modem_observation_forget_nas();
			}
			modem_nas_trace_rx(node, port, txn, "nas-rejected", 0, UINT8_MAX);
		}
	} else if (msg_id == QMI_NAS_GET_SIG_INFO || msg_id == QMI_NAS_SIG_INFO_IND ||
	    msg_id == QMI_NAS_GET_SIGNAL_STRENGTH) {
		int16_t rsrp = -140;
		uint8_t bars = 0;
		if (annibale_qmi_nas_parse_signal(tlvs, tlv_len, msg_id == QMI_NAS_GET_SIGNAL_STRENGTH, &rsrp, &bars)) {
			modem_status.rsrp_dbm = rsrp;
			modem_status.signal_bars = bars;
		}
	}
}
