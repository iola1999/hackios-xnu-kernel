/* Standalone QMI voice notifications and call commands under modem_lock. */
#define QMI_VOICE_CALL_INCOMING         0x02u
#define QMI_VOICE_CALL_WAITING          0x07u
#define QMI_VOICE_CALL_ENDED            0x09u
#define QMI_VOICE_CALL_SETUP            0x0au

static int modem_voice_call_id = -1;

static void
modem_voice_handle_rx(uint8_t qmi_flags, uint16_t msg_id, const uint8_t *tlvs, uint16_t tlv_len,
    uint32_t *call_state_out)
{
	if (qmi_flags == 0x04u && msg_id == QMI_VOICE_ALL_CALL_STATUS_IND) {
		const unsigned call_info_size = 7;
		const uint8_t *calls = NULL;
		uint32_t state = 0;
		int call_id = -1;
		unsigned live_calls = 0;

		while (tlv_len >= 3u) {
			uint16_t size = tlvs[1] | ((uint16_t)tlvs[2] << 8);
			if (size > tlv_len - 3u) {
				return;
			}
			if (tlvs[0] == 0x01u) {
				if (calls != NULL || size == 0 || size != 1u + tlvs[3] * call_info_size) {
					return;
				}
				calls = tlvs + 3u;
			}
			tlv_len -= 3u + size;
			tlvs += 3u + size;
		}
		if (tlv_len != 0 || calls == NULL) {
			return;
		}
		for (unsigned i = 0; i < calls[0]; i++) {
			const uint8_t *call = calls + 1u + i * call_info_size;
			uint8_t call_state = call[1];

			if (call_state == QMI_VOICE_CALL_ENDED) {
				continue;
			}
			live_calls++;
			if (state == 0 && call_state != 0) {
				state = call_state;
				call_id = call[0];
			}
		}
		modem_voice_call_id = live_calls == 1 ? call_id : -1;
		*call_state_out = state;
		printf("annibale-modem: QMI Voice call_state=%u\n", state);
	} else if (qmi_flags == 0x02u &&
	    (msg_id == QMI_VOICE_DIAL_CALL || msg_id == QMI_VOICE_END_CALL || msg_id == QMI_VOICE_ANSWER_CALL)) {
		uint16_t result, error;

		if (svc_qmi_read_result(tlvs, tlv_len, &result, &error)) {
			printf("annibale-modem: QMI Voice msg=0x%04x result=%u error=%u\n", msg_id, result, error);
		}
	}
}

static int
modem_voice_send_call_id(uint16_t message, uint8_t call_id)
{
	const uint8_t tlv[] = { 0x01, 0x01, 0x00, call_id };
	return modem_qmi_send(SLOT_VOICE, message, tlv, sizeof(tlv));
}

static int
modem_voice_action(const struct annibale_modem_voice_cmd *cmd)
{
	if (cmd == NULL) {
		return EINVAL;
	}
	if (cmd->action == 1) {
		uint8_t tlv[36];
		size_t nlen = strnlen(cmd->number, sizeof(cmd->number) - 1);
		if (nlen == 0) {
			return EINVAL;
		}
		tlv[0] = 0x01;
		tlv[1] = (uint8_t)nlen;
		tlv[2] = 0x00;
		memcpy(tlv + 3, cmd->number, nlen);
		printf("annibale-modem: initiating voice dial (number=***)\n");
		return modem_qmi_send(SLOT_VOICE, QMI_VOICE_DIAL_CALL, tlv, (uint16_t)(3 + nlen));
	} else if (cmd->action == 2 || cmd->action == 3) {
		return modem_voice_send_call_id(cmd->action == 2 ? QMI_VOICE_ANSWER_CALL : QMI_VOICE_END_CALL,
		    cmd->call_id ? cmd->call_id : 1);
	}
	return EINVAL;
}

static int
modem_voice_text_action(uint16_t message)
{
	if (!qmi_slots[SLOT_VOICE].online || qmi_slots[SLOT_VOICE].qrtr_port == NULL) {
		return ENOTCONN;
	}
	uint32_t state = modem_status.call_state;
	if (modem_voice_call_id < 0 || state > QMI_VOICE_CALL_SETUP ||
	    (message == QMI_VOICE_ANSWER_CALL && state != QMI_VOICE_CALL_INCOMING && state != QMI_VOICE_CALL_WAITING)) {
		return ENOENT;
	}
	int error = modem_voice_send_call_id(message, (uint8_t)modem_voice_call_id);
	return error == EAGAIN ? EBUSY : error;
}
