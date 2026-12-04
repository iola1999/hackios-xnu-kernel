#define WMS_EVENT_MAX_ATTEMPTS       3u
#define WMS_EVENT_RESPONSE_SECONDS   5u
#define WMS_EVENT_RETRY_SECONDS      1u

enum {
	WMS_QMI_DEVICE_IN_USE = 23,
	WMS_QMI_DEVICE_NOT_READY = 52,
	WMS_QMI_NETWORK_NOT_READY = 53,
};

static uint16_t wms_event_txn;
static uint8_t wms_event_attempts_left = WMS_EVENT_MAX_ATTEMPTS;
static uint64_t wms_event_deadline;

/* The selected WMS endpoint's outstanding Raw Send requests, under modem_lock. */
static uint32_t wms_raw_send_pending[UINT16_MAX / 32u + 1u];

static bool
modem_wms_has_pending_send(uint16_t txn)
{
	return (wms_raw_send_pending[txn / 32u] & (1u << (txn % 32u))) != 0;
}

static inline uint16_t
modem_wms_next_txn(uint16_t txn)
{
	for (unsigned i = 0; i < UINT16_MAX; i++) {
		if (++txn == 0) {
			txn = 1;
		}
		if (txn != wms_event_txn && !modem_wms_has_pending_send(txn)) {
			return txn;
		}
	}
	return 0;
}

static inline void
modem_wms_track_send(uint16_t txn)
{
	wms_raw_send_pending[txn / 32u] |= 1u << (txn % 32u);
}

static inline void
modem_wms_forget_endpoint(void)
{
	memset(wms_raw_send_pending, 0, sizeof(wms_raw_send_pending));
	wms_event_txn = 0;
	wms_event_deadline = 0;
	wms_event_attempts_left = WMS_EVENT_MAX_ATTEMPTS;
}

/* WMS Event Report multiplexes stored messages, transfer routes and broadcast reports. */
static bool
modem_wms_has_mt_message(const uint8_t *tlvs, uint16_t len)
{
	bool stored = false, has_transfer = false, transfer_sms = false;
	while (len >= 3u) {
		unsigned size = tlvs[1] | ((unsigned)tlvs[2] << 8);
		const uint8_t *value = tlvs + 3u;
		if (size > len - 3u) {
			return false;
		}
		if (tlvs[0] == 0x10u) {
			/* UIM or NV storage, followed by the 32-bit memory index. */
			if (stored || size != 5u || value[0] > 1u) {
				return false;
			}
			stored = true;
		} else if (tlvs[0] == 0x11u) {
			/* ACK indicator, transaction, format and length-prefixed PDU. */
			if (has_transfer || size <= 8u || value[0] > 1u ||
			    8u + (value[6] | ((unsigned)value[7] << 8)) != size) {
				return false;
			}
			has_transfer = true;
			transfer_sms = value[5] == 0x00u || value[5] == 0x06u;
		}
		len -= 3u + size;
		tlvs += 3u + size;
	}
	return len == 0 && (has_transfer ? transfer_sms : stored);
}

static inline void
modem_wms_poll_events(void)
{
	struct qmi_svc_slot *wms = &qmi_slots[SLOT_WMS];
	if (!wms->online || wms->queried || mach_absolute_time() < wms_event_deadline) {
		return;
	}
	wms_event_txn = 0;
	if (wms_event_attempts_left == 0) {
		return;
	}

	static const uint8_t report_mt[] = { 0x10, 0x01, 0x00, 0x01 };
	wms_event_attempts_left--;
	int error = modem_qmi_send(SLOT_WMS, QMI_WMS_EVENT_REPORT, report_mt, sizeof(report_mt));
	if (error == 0) {
		wms_event_txn = wms->next_txn;
		clock_interval_to_deadline(WMS_EVENT_RESPONSE_SECONDS, NSEC_PER_SEC, &wms_event_deadline);
	} else if (error == EAGAIN || error == EBUSY || error == ENOTCONN || error == ENOMEM || error == EIO) {
		clock_interval_to_deadline(WMS_EVENT_RETRY_SECONDS, NSEC_PER_SEC, &wms_event_deadline);
	} else {
		wms_event_attempts_left = 0;
	}
}

static bool
modem_wms_read_result(const uint8_t *tlvs, uint16_t len, uint16_t *res, uint16_t *err)
{
	bool found = false;
	while (len >= 3u) {
		uint16_t size = tlvs[1] | ((uint16_t)tlvs[2] << 8);
		if (size > len - 3u) {
			return false;
		}
		if (tlvs[0] == 0x02u) {
			if (found || size != 4u) {
				return false;
			}
			*res = tlvs[3] | ((uint16_t)tlvs[4] << 8);
			*err = tlvs[5] | ((uint16_t)tlvs[6] << 8);
			found = true;
		}
		len -= 3u + size;
		tlvs += 3u + size;
	}
	return len == 0 && found && ((*res == 0 && *err == 0) || (*res == 1 && *err != 0));
}

static void
modem_wms_handle_rx(uint8_t qmi_flags, uint16_t msg_id, uint16_t txn, const uint8_t *tlvs, uint16_t tlv_len,
    uint32_t *sms_rx_out, uint32_t *sms_tx_out)
{
	if (msg_id == QMI_WMS_EVENT_REPORT && qmi_flags == 0x04u) {
		if (modem_wms_has_mt_message(tlvs, tlv_len)) {
			(*sms_rx_out)++;
			printf("annibale-modem: QMI WMS incoming SMS indication (total_rx=%u, sender=***)\n",
			    *sms_rx_out);
		}
	} else if (msg_id == QMI_WMS_EVENT_REPORT && qmi_flags == 0x02u) {
		uint16_t res, err;
		if (wms_event_txn == 0 || txn != wms_event_txn || mach_absolute_time() >= wms_event_deadline ||
		    !modem_wms_read_result(tlvs, tlv_len, &res, &err)) {
			return;
		}

		wms_event_txn = 0;
		wms_event_deadline = 0;
		if (res == 0) {
			qmi_slots[SLOT_WMS].queried = true;
		} else if (err == WMS_QMI_DEVICE_IN_USE || err == WMS_QMI_DEVICE_NOT_READY ||
		    err == WMS_QMI_NETWORK_NOT_READY) {
			clock_interval_to_deadline(WMS_EVENT_RETRY_SECONDS, NSEC_PER_SEC, &wms_event_deadline);
		} else {
			wms_event_attempts_left = 0;
		}
		printf("annibale-modem: QMI WMS SET_EVENT_REPORT rsp res=%u err=%u\n", res, err);
	} else if (msg_id == QMI_WMS_RAW_SEND && qmi_flags == 0x02u && modem_wms_has_pending_send(txn)) {
		uint16_t result, error;

		if (modem_wms_read_result(tlvs, tlv_len, &result, &error)) {
			wms_raw_send_pending[txn / 32u] &= ~(1u << (txn % 32u));
			if (result == 0) {
				(*sms_tx_out)++;
			} else {
				printf("annibale-modem: QMI WMS RAW_SEND error=%u\n", error);
			}
		}
	}
}
