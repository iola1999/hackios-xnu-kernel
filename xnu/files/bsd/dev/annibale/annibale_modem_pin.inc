/* Verify PIN1 once per boot. The character device and QMI callbacks hold modem_lock. */
static uint32_t modem_pin_verify_arg;
static struct {
	struct annibale_modem_pin_status status;
	uint64_t generation, deadline;
	uint16_t txn, refresh_txn, app;
	uint8_t physical;
	bool sampled_on_request, refresh_on_notice, need_nas;
} modem_pin;

static bool
modem_pin_enabled(void)
{
	return modem_pin_verify_arg == 1 && modem_boot_arg != 0 && modem_bb_arg == 0 &&
	       (modem_no_wds_arg == 1 || modem_wds_manual_arg == 1) &&
	       modem_uim_extended_arg == 0 && modem_nas_trace_enabled();
}

static bool
modem_pin_wds_enabled(void)
{
	return modem_wds_manual_arg == 1 && modem_no_wds_arg != 1 && modem_pin_enabled();
}

static void
modem_pin_invalidate(bool session)
{
	if (modem_pin.status.state == ANNIBALE_MODEM_PIN_ELIGIBLE) {
		modem_pin.status = (struct annibale_modem_pin_status){0};
	}
	if (session) {
		modem_pin.sampled_on_request = false;
		if (modem_pin.txn != 0) {
			modem_pin.status.state = ANNIBALE_MODEM_PIN_UNKNOWN;
			modem_pin.txn = 0;
		}
		modem_pin.refresh_on_notice = false;
		modem_pin.need_nas = false;
	}
}

static void
modem_pin_expire(void)
{
	if (mach_absolute_time() >= modem_pin.deadline) {
		if (modem_pin.status.state == ANNIBALE_MODEM_PIN_PENDING) {
			modem_pin_invalidate(true);
		} else if (modem_pin.status.state == ANNIBALE_MODEM_PIN_ELIGIBLE) {
			modem_pin_invalidate(false);
		}
	}
}

static void
modem_pin_observe(uint16_t app, uint8_t physical, const uint8_t *entry)
{
	if (!modem_pin_enabled() || modem_pin.status.state >= ANNIBALE_MODEM_PIN_PENDING) {
		return;
	}
	modem_pin_invalidate(false);
	if (entry[0] != 2u || entry[1] != 2u || modem_pin.generation == UINT64_MAX) {
		return;
	}
	const uint8_t *pin = entry + 7u + entry[6];
	if (pin[0] != 0u || pin[1] != 1u || pin[2] == 0u || pin[2] == UINT8_MAX) {
		return;
	}
	modem_pin.app = app;
	modem_pin.physical = physical;
	modem_pin.status.observation = ++modem_pin.generation;
	modem_pin.status.retries = pin[2];
	modem_pin.status.state = ANNIBALE_MODEM_PIN_ELIGIBLE;
	clock_interval_to_deadline(15u, NSEC_PER_SEC, &modem_pin.deadline);
}

static int
modem_pin_read_status(struct annibale_modem_pin_status *out, bool map_current, bool query_pending)
{
	*out = (struct annibale_modem_pin_status){0};
	if (!modem_pin_enabled()) {
		return ENOTSUP;
	}
	modem_pin_expire();
	if (map_current && !query_pending && !modem_pin.sampled_on_request &&
	    modem_pin.status.state == ANNIBALE_MODEM_PIN_UNAVAILABLE) {
		modem_pin.sampled_on_request = true;
		(void)modem_uim_query_status();
	}
	*out = modem_pin.status;
	return 0;
}

static int
modem_pin_verify(const struct annibale_modem_verify_pin *req)
{
	modem_pin_expire();
	if (!modem_pin_enabled()) {
		return ENOTSUP;
	}
	if (modem_pin.status.state >= ANNIBALE_MODEM_PIN_PENDING) {
		return EALREADY;
	}
	if (modem_pin.status.state != ANNIBALE_MODEM_PIN_ELIGIBLE ||
	    req->observation != modem_pin.status.observation ||
	    !qmi_slots[SLOT_UIM].online || qmi_slots[SLOT_UIM].node != QRTR_NODE_MPSS) {
		return EAGAIN;
	}
	if (req->length < 4u || req->length > sizeof(req->pin)) {
		return EINVAL;
	}
	for (unsigned i = 0; i < sizeof(req->reserved); i++) {
		if (req->reserved[i] != 0) {
			return EINVAL;
		}
	}
	for (unsigned i = 0; i < req->length; i++) {
		if (req->pin[i] < '0' || req->pin[i] > '9') {
			return EINVAL;
		}
	}

	/* Primary GW, empty AID. TLV 2 carries PIN1 and its byte count. */
	uint8_t tlvs[10 + sizeof(req->pin)] = { 1, 2, 0, 0, 0, 2, (uint8_t)(2 + req->length), 0, 1, req->length };
	memcpy(tlvs + 10, req->pin, req->length);
	modem_pin.status = (struct annibale_modem_pin_status){ .state = ANNIBALE_MODEM_PIN_PENDING };
	int error = modem_qmi_send(SLOT_UIM, QMI_UIM_VERIFY_PIN, tlvs, (uint16_t)(10u + req->length));
	(void)memset_s(tlvs, sizeof(tlvs), 0, sizeof(tlvs));
	if (error != 0) {
		modem_pin.status.state = ANNIBALE_MODEM_PIN_UNKNOWN;
		return error;
	}
	modem_pin.txn = qmi_slots[SLOT_UIM].next_txn;
	clock_interval_to_deadline(15u, NSEC_PER_SEC, &modem_pin.deadline);
	return 0;
}

static void
modem_pin_receive(bool current, uint8_t flags, uint16_t txn, const uint8_t *tlvs, uint16_t len)
{
	if (!current || flags != 2u || !modem_pin.txn || txn != modem_pin.txn) {
		return;
	}
	modem_pin_expire();
	if (!modem_pin.txn) {
		return;
	}
	modem_pin.txn = 0;
	modem_pin.status.state = ANNIBALE_MODEM_PIN_UNKNOWN;
	uint16_t result = UINT16_MAX, error = 0;
	for (unsigned off = 0; off < len;) {
		if (len - off < 3u) {
			return;
		}
		uint8_t type = tlvs[off];
		unsigned size = tlvs[off + 1u] | ((unsigned)tlvs[off + 2u] << 8);
		const uint8_t *value = tlvs + off + 3u;
		if (size > len - off - 3u || type == 0x12u) {
			return;
		}
		if (type == 2u) {
			if (result != UINT16_MAX || size != 4u) {
				return;
			}
			result = (uint16_t)(value[0] | ((uint16_t)value[1] << 8));
			error = (uint16_t)(value[2] | ((uint16_t)value[3] << 8));
			if (result > 1u || ((result == 0u) != (error == 0u))) {
				return;
			}
		}
		off += 3u + size;
	}
	if (result == 1u) {
		modem_pin.status.state = ANNIBALE_MODEM_PIN_REJECTED;
	} else if (result == 0u) {
		modem_pin.status.state = ANNIBALE_MODEM_PIN_ACCEPTED;
		modem_pin.refresh_on_notice = modem_pin.need_nas = true;
		(void)modem_uim_query_status();
	}
}

static bool
modem_pin_matches_target(uint16_t app, uint8_t physical)
{
	return modem_pin.app == app && modem_pin.physical == physical;
}

static void
modem_pin_card_indication(void)
{
	if (modem_pin.refresh_on_notice) {
		modem_pin.refresh_on_notice = false;
		if (modem_uim_query_status() == 0) {
			modem_pin.refresh_txn = qmi_slots[SLOT_UIM].next_txn;
		}
	}
}

static void
modem_pin_ready(uint16_t app, uint8_t physical)
{
	if (modem_pin.need_nas && modem_pin_matches_target(app, physical) &&
	    qmi_slots[SLOT_NAS].online && qmi_slots[SLOT_NAS].node == QRTR_NODE_MPSS) {
		modem_pin.need_nas = modem_pin.refresh_on_notice = false;
		/* Manual WDS schedules NAS after this UIM reply has completed. */
		if (!modem_pin_wds_enabled()) {
			(void)modem_qmi_send(SLOT_NAS, QMI_NAS_GET_SERVING_SYSTEM, NULL, 0);
		}
	}
}
