static const char *
modem_rat_to_string(uint8_t rat_code)
{
	if (rat_code == 0x0c) return "5G";
	if (rat_code == 0x05 || rat_code == 0x0b) return "3G";
	if (rat_code == 0x04) return "GSM";
	return "LTE";
}

/* Require an unambiguous Serving System TLV and the exact response result. */
static bool
modem_nas_serving_tlvs(const uint8_t *tlvs, uint16_t len, bool response)
{
	bool serving = false, result = false;
	while (len >= 3u) {
		uint8_t id = tlvs[0];
		uint16_t size = tlvs[1] | ((uint16_t)tlvs[2] << 8);
		if (size > len - 3u) {
			return false;
		}
		if (id == 0x01u) {
			if (serving) {
				return false;
			}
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
		if (!modem_nas_serving_tlvs(tlvs, tlv_len, response)) {
			if (response) {
				modem_nas_trace_rx(node, port, txn, "nas-rejected", 0);
			}
			return;
		}
		uint8_t reg = 0, rat = 0;
		uint16_t mcc = 0, mnc = 0;
		if (annibale_qmi_nas_parse_serving(tlvs, tlv_len, &reg, &rat, &mcc, &mnc,
		    modem_status.operator_name, sizeof(modem_status.operator_name))) {
			/* Recovery still needs a matching reply after an indication supersedes its query. */
			if (!response && wds_refresh == WDS_REFRESH_NAS && node == QRTR_NODE_MPSS && nas_serving_txn != 0) {
				slot->queried = false;
			}
			/* A valid indication supersedes any query sent before it. */
			nas_serving_txn = 0;
			modem_nas_set_registration(reg);
			if (wds_refresh == WDS_REFRESH_NAS && response && node == QRTR_NODE_MPSS) {
				wds_refresh = WDS_REFRESH_NONE;
			}
			modem_nas_trace_rx(node, port, response ? txn : 0, response ? "nas-response" : "nas-indication", reg);
			if (mcc != 0) {
				modem_status.mcc = mcc;
				modem_status.mnc = mnc;
			}
			if (rat != 0) {
				strlcpy(modem_status.rat, modem_rat_to_string(rat), sizeof(modem_status.rat));
			}
			printf("annibale-modem: QMI NAS reg=%u rat=%s\n", reg, modem_status.rat);
		} else if (response) {
			modem_nas_trace_rx(node, port, txn, "nas-rejected", 0);
		}
	} else if (msg_id == QMI_NAS_GET_SIG_INFO || msg_id == QMI_NAS_SIG_INFO_IND ||
	    msg_id == QMI_NAS_GET_SIGNAL_STRENGTH) {
		int16_t rsrp = -140;
		uint8_t bars = 0, rat = 0;
		if (annibale_qmi_nas_parse_signal(tlvs, tlv_len, &rsrp, &bars, &rat)) {
			modem_status.rsrp_dbm = rsrp;
			modem_status.signal_bars = bars;
			if (rat != 0) {
				strlcpy(modem_status.rat, modem_rat_to_string(rat), sizeof(modem_status.rat));
			}
		}
	}
}
