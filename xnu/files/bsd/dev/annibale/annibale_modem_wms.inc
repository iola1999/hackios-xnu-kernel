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
		if (!modem_wms_has_pending_send(txn)) {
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
modem_wms_forget_sends(void)
{
	memset(wms_raw_send_pending, 0, sizeof(wms_raw_send_pending));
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

		if (svc_qmi_read_result(tlvs, tlv_len, &res, &err)) {
			printf("annibale-modem: QMI WMS SET_EVENT_REPORT rsp res=%u err=%u\n", res, err);
		}
	} else if (msg_id == QMI_WMS_RAW_SEND && qmi_flags == 0x02u && modem_wms_has_pending_send(txn)) {
		uint16_t result, error;

		if (svc_qmi_read_result(tlvs, tlv_len, &result, &error)) {
			wms_raw_send_pending[txn / 32u] &= ~(1u << (txn % 32u));
			if (result == 0) {
				(*sms_tx_out)++;
			} else {
				printf("annibale-modem: QMI WMS RAW_SEND error=%u\n", error);
			}
		}
	}
}
