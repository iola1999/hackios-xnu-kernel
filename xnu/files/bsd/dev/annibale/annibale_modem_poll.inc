#ifndef _ANNIBALE_MODEM_POLL_INC_
#define _ANNIBALE_MODEM_POLL_INC_

/*
 * The kernel's own QMI clients of the modem: the first queries once each service is online, the LOC
 * registration and the bounded LOC probe. With bb=1 CommCenter's clients own UIM, DMS, NAS, WDS and WMS
 * through the baseband bridge: here only LOC is asked, and the operating mode is read (never set) once
 * DMS is online and on each "poll" written to /dev/annibale-modem.
 *
 * Included by bsd/dev/annibale/annibale_modem.c, which polls it every 20 ticks under modem_lock.
 */

#define UIM_EVENT_ATTEMPTS 3u
#define UIM_EVENT_TIMEOUT_SECONDS 5u
#define UIM_EVENT_RETRY_SECONDS 1u
#define UIM_EVENT_DEVICE_NOT_READY 52u
#define UIM_EVENT_MASK 0x11u

static struct {
	uint64_t deadline;
	uint16_t txn, card_txn;
	unsigned attempts_left, refresh_attempts_left;
	bool refresh_slots_sent;
} uim_events = { .attempts_left = UIM_EVENT_ATTEMPTS };

static void
modem_uim_events_reset(void)
{
	uim_events.deadline = 0;
	uim_events.txn = uim_events.card_txn = 0;
	uim_events.attempts_left = UIM_EVENT_ATTEMPTS;
	uim_events.refresh_attempts_left = 0;
	uim_events.refresh_slots_sent = false;
}

static bool
modem_uim_send_retryable(int error)
{
	return error == EAGAIN || error == EBUSY || error == ENOTCONN || error == ENOMEM || error == EIO;
}

static void
modem_uim_events_poll(void)
{
	const struct qmi_svc_slot *uim = &qmi_slots[SLOT_UIM];

	if (!uim->online || uim->qrtr_port == NULL ||
	    (uim_events.attempts_left == 0 && uim_events.txn == 0) ||
	    mach_absolute_time() < uim_events.deadline) {
		return;
	}
	uim_events.txn = 0;
	if (uim_events.attempts_left == 0) {
		return;
	}

	static const uint8_t mask[] = { 0x01, 0x04, 0x00, UIM_EVENT_MASK, 0x00, 0x00, 0x00 };
	uim_events.attempts_left--;
	int error = modem_qmi_send(SLOT_UIM, QMI_UIM_EVENT_REG, mask, sizeof(mask));
	if (error == 0) {
		uim_events.txn = uim->next_txn;
		clock_interval_to_deadline(UIM_EVENT_TIMEOUT_SECONDS, NSEC_PER_SEC, &uim_events.deadline);
	} else if (modem_uim_send_retryable(error)) {
		clock_interval_to_deadline(UIM_EVENT_RETRY_SECONDS, NSEC_PER_SEC, &uim_events.deadline);
	} else {
		uim_events.attempts_left = 0;
	}
}

static void
modem_uim_events_reply(bool current, uint8_t flags, uint16_t txn, const uint8_t *tlvs, uint16_t len)
{
	uint16_t result, error, mask_len;

	if (!current || flags != 0x02u || uim_events.txn == 0 || uim_events.txn != txn ||
	    mach_absolute_time() >= uim_events.deadline ||
	    !svc_qmi_read_exact_result(tlvs, len, &result, &error)) {
		return;
	}
	const uint8_t *mask = annibale_qmi_find_tlv(tlvs, len, 0x10u, &mask_len);
	if (mask != NULL && mask_len != sizeof(uint32_t)) {
		return;
	}

	uim_events.txn = 0;
	uim_events.deadline = 0;
	if (result != 0 && error == UIM_EVENT_DEVICE_NOT_READY) {
		clock_interval_to_deadline(UIM_EVENT_RETRY_SECONDS, NSEC_PER_SEC, &uim_events.deadline);
	} else {
		const bool recovered = result == 0 && uim_events.attempts_left < UIM_EVENT_ATTEMPTS - 1;
		uim_events.attempts_left = 0;
		if (result == 0 && mask != NULL && (mask[0] & UIM_EVENT_MASK) != UIM_EVENT_MASK) {
			printf("annibale-modem: QMI UIM EVENT_REG notification mask incomplete\n");
			return;
		}
		if (recovered) {
			uim_events.refresh_attempts_left = UIM_EVENT_ATTEMPTS;
			clock_interval_to_deadline(UIM_EVENT_TIMEOUT_SECONDS, NSEC_PER_SEC, &uim_events.deadline);
		}
	}
	printf("annibale-modem: QMI UIM EVENT_REG res=%u err=%u\n", result, error);
}

static int
modem_uim_query_status(void)
{
	static const uint8_t request[] = {0x10, 1, 0, 1};
	bool diagnostic = modem_uim_extended_arg == 1;
	int error = modem_qmi_send(SLOT_UIM, QMI_UIM_GET_CARD_STATUS, diagnostic ? request : NULL,
	    diagnostic ? sizeof(request) : 0);
	bool track_reply = diagnostic || modem_wds_manual_arg == 1 || wds_refresh != WDS_REFRESH_NONE;
	if (error == 0) {
		uim_events.card_txn = qmi_slots[SLOT_UIM].next_txn;
	}
	modem_uim_status_txn = track_reply && error == 0 ? qmi_slots[SLOT_UIM].next_txn : 0;
	return error;
}

static void
modem_uim_events_card_reply(bool current, uint8_t flags, uint16_t txn)
{
	if (current && flags == 0x02u && uim_events.card_txn == txn) {
		uim_events.card_txn = 0;
	}
}

static void
modem_uim_poll_status(void)
{
	struct qmi_svc_slot *uim = &qmi_slots[SLOT_UIM];

	/* Enrollment owns the tracked card-status request until confirmation ends. */
	if (!uim->online || modem_enroll.phase == ENROLL_REREAD) {
		return;
	}
	if (uim_events.refresh_attempts_left == 0) {
		if (uim->queried && nas_trace.refresh_card_after_mapping) {
			nas_trace.refresh_card_after_mapping = false;
			(void)modem_uim_query_status();
			return;
		}
		if (!uim->queried) {
			(void)modem_qmi_send(SLOT_UIM, QMI_UIM_GET_SLOTS_STATUS, NULL, 0);
			uim->queried = modem_uim_query_status() == 0;
		}
		return;
	}
	if (!uim_events.refresh_slots_sent && (uim_events.card_txn != 0 || nas_trace.slots_txn != 0) &&
	    mach_absolute_time() < uim_events.deadline) {
		return;
	}

	uim_events.refresh_attempts_left--;
	int error = 0;
	if (!uim_events.refresh_slots_sent) {
		error = modem_qmi_send(SLOT_UIM, QMI_UIM_GET_SLOTS_STATUS, NULL, 0);
		uim_events.refresh_slots_sent = error == 0;
	}
	if (error == 0) {
		error = modem_uim_query_status();
	}
	if (error == 0) {
		uim->queried = true;
	}
	if (!modem_uim_send_retryable(error)) {
		uim_events.refresh_attempts_left = 0;
	}
}

#define WDS_RESPONSE_SECONDS 45u

static void
modem_wds_clear_ipv4(void)
{
	if (modem_status.ipv4_addr == 0) {
		return;
	}
	modem_status.ipv4_addr = modem_status.ipv4_gw = 0;
	modem_status.ipv4_dns1 = modem_status.ipv4_dns2 = 0;
	modem_status.mtu = 1500;
	if (modem_status.state == MODEM_STATE_DATA_CONNECTED) {
		modem_status.state = modem_status.reg_state == 1 ?
		    MODEM_STATE_REGISTERED : MODEM_STATE_QMI_READY;
	}
}

static void
modem_wds_refresh_uim(void)
{
	if (modem_bb_arg != 0 || modem_no_wds_arg == 1) {
		return;
	}

	/* The WDS endpoint still owns its handle. Reconfirm registration before using it. */
	wds_refresh = WDS_REFRESH_UIM;
	if (modem_wds_manual_arg == 1) {
		modem_wds_route_clear();
		modem_wds_clear_ipv4();
		wds_data_wanted = false;
		qmi_slots[SLOT_WDS].queried = false;
	}
	nas_serving_txn = 0;
	qmi_slots[SLOT_NAS].queried = false;
	if (wds_pending_txn != 0 && wds_pending_message == QMI_WDS_GET_RUNTIME_SETTINGS) {
		wds_pending_txn = 0;
		wds_pending_deadline = 0;
		qmi_slots[SLOT_WDS].queried = false;
	}
}

static void
modem_uim_change_endpoint(bool was_online)
{
	modem_status.sim_state = 0;
	if (was_online || wds_refresh != WDS_REFRESH_NONE) {
		modem_wds_refresh_uim();
	}
}

static void
modem_uim_apply_status(enum modem_uim_rx_result result)
{
	if (result == UIM_RX_READY_REPLY && wds_refresh == WDS_REFRESH_UIM &&
	    (modem_wds_manual_arg != 1 || modem_pin_wds_ready())) {
		wds_refresh = WDS_REFRESH_NAS;
		nas_serving_txn = 0;
		qmi_slots[SLOT_NAS].queried = false;
	} else if (result == UIM_RX_NOT_READY && wds_refresh != WDS_REFRESH_UIM) {
		modem_wds_refresh_uim();
		if (wds_refresh == WDS_REFRESH_UIM) {
			qmi_slots[SLOT_UIM].queried = false;
		}
	} else if (result == UIM_RX_REQUERY && wds_refresh == WDS_REFRESH_NAS) {
		modem_wds_refresh_uim();
	}
	if (result == UIM_RX_REQUERY && modem_bb_arg == 0 && modem_uim_query_status() != 0) {
		qmi_slots[SLOT_UIM].queried = false;
	}
}

static void
modem_wds_log_start_failure(uint16_t txn, const uint8_t *tlvs, uint16_t len)
{
	int call_end = -1, verbose_type = -1, verbose_reason = 0;
	bool have_result = false;
	while (len >= 3u) {
		uint8_t tag = tlvs[0];
		uint16_t size = tlvs[1] | ((uint16_t)tlvs[2] << 8);
		const uint8_t *value = tlvs + 3;
		if (size > len - 3u) {
			break;
		}
		if (tag == 2u) {
			if (have_result || size != 4u || value[0] != 1u || value[1] != 0u) {
				break;
			}
			have_result = true;
		} else if (tag == 0x10u) {
			call_end = call_end == -1 && size == 2u ? value[0] | ((uint16_t)value[1] << 8) : -2;
		} else if (tag == 0x11u) {
			if (verbose_type == -1 && size == 4u) {
				verbose_type = value[0] | ((uint16_t)value[1] << 8);
				verbose_reason = (int16_t)(value[2] | ((uint16_t)value[3] << 8));
			} else {
				verbose_type = -2;
			}
		}
		tlvs += 3u + size;
		len -= 3u + size;
	}
	if (len != 0 || !have_result) {
		call_end = verbose_type = -2;
	}
	char basic[10], verbose[16];
	if (call_end >= 0) {
		snprintf(basic, sizeof(basic), "%d", call_end);
	}
	if (verbose_type >= 0) {
		snprintf(verbose, sizeof(verbose), "%d/%d", verbose_type, verbose_reason);
	}
	const struct qmi_svc_slot *wds = &qmi_slots[SLOT_WDS];
	printf("annibale-modem: WDS Start reason node=%u port=%u txn=%u call_end=%s verbose=%s\n",
	    wds->node, wds->port, txn, call_end >= 0 ? basic : call_end == -1 ? "absent" : "malformed",
	    verbose_type >= 0 ? verbose : verbose_type == -1 ? "absent" : "malformed");
}

static uint16_t
modem_wds_receive(uint8_t flags, uint16_t txn, uint16_t message, const uint8_t *tlvs, uint16_t size)
{
	uint16_t result, error;
	uint32_t handle = 0;

	if (modem_bb_arg != 0 || flags != 0x02u || wds_pending_txn == 0 || txn != wds_pending_txn ||
	    message != wds_pending_message || !svc_qmi_read_exact_result(tlvs, size, &result, &error)) {
		return 0;
	}
	if (result == 0 && message == QMI_WDS_START_NET_IF) {
		uint16_t len = 0;
		const uint8_t *value = annibale_qmi_find_tlv(tlvs, size, 0x01, &len);

		if (value == NULL || len != sizeof(handle)) {
			return 0;
		}
		memcpy(&handle, value, sizeof(handle));
		if (handle == 0) {
			return 0;
		}
	}
	wds_pending_txn = 0;
	wds_pending_deadline = 0;
	if (modem_wds_manual_arg == 1 && message == QMI_WDS_STOP_NET_IF) {
		printf("annibale-modem: WDS Stop reply node=%u port=%u txn=%u result=%u error=%u\n",
		    qmi_slots[SLOT_WDS].node, qmi_slots[SLOT_WDS].port, txn, result, error);
	} else if (result != 0) {
		printf("annibale-modem: WDS response error msg=%#x txn=%u error=%u\n", message, txn, error);
		if (message == QMI_WDS_START_NET_IF) {
			modem_wds_log_start_failure(txn, tlvs, size);
		}
	}
	if (result != 0) {
		if (message == QMI_WDS_START_NET_IF &&
		    (modem_wds_route_clear() || modem_wds_manual_arg == 1)) {
			/* A rejected manual Start needs a new explicit request. */
			wds_data_wanted = false;
		}
		return 0;
	}
	if (message == QMI_WDS_STOP_NET_IF) {
		wds_pkt_handle = 0;
		qmi_slots[SLOT_WDS].queried = false;
		return message;
	}
	if (message == QMI_WDS_GET_RUNTIME_SETTINGS) {
		return wds_data_wanted ? message : 0;
	}
	wds_pkt_handle = handle;
	qmi_slots[SLOT_WDS].queried = false;
	return 0;
}

static void
modem_wds_poll(void)
{
	static const uint8_t start_tlvs[] = { 0x19, 0x01, 0x00, 0x04 };
	static const uint8_t rt_tlvs[] = { 0x10, 0x04, 0x00, 0x10, 0x23, 0x00, 0x00 };
	struct qmi_svc_slot *slot = &qmi_slots[SLOT_WDS];
	uint16_t message;
	int error;

	/* The standalone WDS client stays silent in the boot-selected diagnostic. */
	if (modem_no_wds_arg == 1) {
		return;
	}
	if (wds_pending_txn != 0 && wds_pending_message == QMI_WDS_GET_RUNTIME_SETTINGS && !wds_data_wanted) {
		wds_pending_txn = 0;
		slot->queried = false;
	}
	if (wds_pending_txn != 0) {
		if (wds_pending_deadline != 0 && mach_absolute_time() >= wds_pending_deadline) {
			printf("annibale-modem: WDS response timeout msg=%#x txn=%u node=%u port=%u\n",
			    wds_pending_message, wds_pending_txn, slot->node, slot->port);
			wds_pending_deadline = 0;
			if (wds_pending_message == QMI_WDS_GET_RUNTIME_SETTINGS) {
				wds_pending_txn = 0;
				slot->queried = true;
			}
		}
		return;
	}
	if (!slot->online || slot->queried) {
		return;
	}
	if (!wds_data_wanted) {
		uint8_t stop_tlv[7] = { 0x01, 0x04, 0x00 };

		if (wds_pkt_handle == 0) {
			return;
		}
		memcpy(stop_tlv + 3, &wds_pkt_handle, sizeof(wds_pkt_handle));
		message = QMI_WDS_STOP_NET_IF;
		error = modem_qmi_send(SLOT_WDS, message, stop_tlv, sizeof(stop_tlv));
	} else if (wds_refresh != WDS_REFRESH_NONE || modem_status.reg_state != 1) {
		return;
	} else if (wds_pkt_handle == 0) {
		message = QMI_WDS_START_NET_IF;
		error = modem_qmi_send(SLOT_WDS, message, start_tlvs, sizeof(start_tlvs));
	} else {
		message = QMI_WDS_GET_RUNTIME_SETTINGS;
		error = modem_qmi_send(SLOT_WDS, message, rt_tlvs, sizeof(rt_tlvs));
	}
	if (error == 0) {
		slot->queried = true;
		wds_pending_message = message;
		wds_pending_txn = slot->next_txn;
		clock_interval_to_deadline(WDS_RESPONSE_SECONDS, NSEC_PER_SEC, &wds_pending_deadline);
	}
}

static void
modem_qmi_poll_services(void)
{
	if (modem_bb_arg != 0) {
		if (qmi_slots[SLOT_DMS].online && !qmi_slots[SLOT_DMS].queried &&
		    modem_qmi_send(SLOT_DMS, QMI_DMS_GET_OPERATING_MODE, NULL, 0) == 0) {
			qmi_slots[SLOT_DMS].queried = true;
		}
		goto loc;       /* the bridge's clients own these services */
	}
	modem_uim_events_poll();
	modem_uim_poll_status();
	if (qmi_slots[SLOT_DMS].online && !qmi_slots[SLOT_DMS].queried &&
	    modem_tick >= dms_retry_at_tick &&
	    modem_qmi_send(SLOT_DMS, QMI_DMS_GET_OPERATING_MODE, NULL, 0) == 0) {
		qmi_slots[SLOT_DMS].queried = true;
	}
	if (qmi_slots[SLOT_NAS].online && !qmi_slots[SLOT_NAS].queried &&
	    modem_qmi_send(SLOT_NAS, QMI_NAS_GET_SERVING_SYSTEM, NULL, 0) == 0) {
		qmi_slots[SLOT_NAS].queried = true;
		modem_qmi_send(SLOT_NAS, QMI_NAS_GET_SIG_INFO, NULL, 0);
	}
	modem_nas_usage_poll();
	modem_wds_poll();
	modem_wms_poll_events();
loc:
	if (qmi_slots[SLOT_LOC].online && !qmi_slots[SLOT_LOC].queried) {
		static const uint8_t loc_fields_tlvs[] = { 0x01, 0x02, 0x00, 0x21, 0x00 };
		static const uint8_t loc_rev_tlvs[] = { 0x01, 0x04, 0x00, 0x02, 0x00, 0x00, 0x00 };
		(void)modem_qmi_send(SLOT_LOC, QMI_LOC_GET_SUPPORTED_MSGS, NULL, 0);
		(void)modem_qmi_send(SLOT_LOC, QMI_LOC_GET_SUPPORTED_FIELDS, loc_fields_tlvs, sizeof(loc_fields_tlvs));
		if (modem_qmi_send(SLOT_LOC, QMI_LOC_INFORM_CLIENT_REV, loc_rev_tlvs, sizeof(loc_rev_tlvs)) == 0) {
			qmi_slots[SLOT_LOC].queried = true;
			printf("annibale-modem: QMI LOC querying msgs/fields(0x21) + INFORM_CLIENT_REV=2\n");
		}
	}
	if (modem_loc_probe_arg == 1 && qmi_slots[SLOT_LOC].online && loc_reg_ok && !loc_probe_started) {
		if (modem_qmi_send(SLOT_LOC, QMI_LOC_START, loc_start_tlvs, sizeof(loc_start_tlvs)) == 0) {
			loc_probe_started = true;
			loc_stop_tick = modem_tick + 600u;
			printf("annibale-modem: QMI LOC probe START (15s bounded)\n");
		}
	}
}

static int
modem_wds_request(bool wanted)
{
	if (wanted && (modem_no_wds_arg == 1 || modem_bb_arg != 0)) {
		return ENOTSUP;
	}
	if (modem_wds_manual_arg == 1 && wanted) {
		/* An early request must be retried after confirming UIM and NAS. */
		if (wds_refresh != WDS_REFRESH_NONE || modem_status.sim_state != 2 || !modem_pin_wds_ready() ||
		    modem_status.reg_state != 1 || !qmi_slots[SLOT_WDS].online || !qmi_slots[SLOT_UIM].online ||
		    !qmi_slots[SLOT_NAS].online || qmi_slots[SLOT_NAS].node != QRTR_NODE_MPSS) {
			return EAGAIN;
		}
		if (!wds_data_wanted && (wds_pkt_handle != 0 || wds_pending_txn != 0)) {
			return EBUSY;
		}
	}
	if (!wanted) {
		modem_wds_route_clear();
	}
	wds_data_wanted = wanted;
	qmi_slots[SLOT_WDS].queried = false;
	modem_qmi_poll_services();
	return 0;
}

#endif /* _ANNIBALE_MODEM_POLL_INC_ */
