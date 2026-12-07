/* Operator-authorized primary GW activation, serialized by modem_lock. */
#define QMI_UIM_CHANGE_PROVISIONING_SESSION 0x0038u

static uint32_t modem_enroll_arg;
static struct {
	enum { ENROLL_UNUSED, ENROLL_REPLY, ENROLL_REREAD, ENROLL_FINISHED, ENROLL_CONFIRMED } phase;
	uint64_t deadline;
	int generation, token;
	uint16_t txn, app;
	uint8_t aid[32], aid_len;
} modem_enroll;

static bool
modem_enroll_enabled(void)
{
	return (modem_enroll_arg == 1 || modem_enroll_arg == 2) && modem_boot_arg == 3 && modem_bb_arg == 0 &&
	       modem_no_wds_arg == 1 && modem_pin_verify_arg == 0 && modem_wds_manual_arg == 0 && modem_nas_trace_enabled();
}

static void
modem_enroll_finish(const char *outcome)
{
	printf("annibale-modem: UIM primary GW enrollment %s\n", outcome);
	modem_enroll.phase = ENROLL_FINISHED;
	modem_enroll.txn = 0;
	bzero(modem_enroll.aid, sizeof(modem_enroll.aid));
}

static void
modem_enroll_invalidate(bool session)
{
	modem_enroll.token = 0;
	if (session && (modem_enroll.phase == ENROLL_REPLY || modem_enroll.phase == ENROLL_REREAD ||
	    modem_enroll.phase == ENROLL_CONFIRMED)) {
		modem_enroll_finish("session lost");
	}
}

static void
modem_enroll_observe(const uint8_t *entry, unsigned app, uint8_t upin)
{
	if (!modem_enroll_enabled() || modem_enroll.phase != ENROLL_UNUSED ||
	    modem_enroll.generation == INT32_MAX) {
		return;
	}
	const uint8_t *pin = entry + 7u + entry[6];
	uint8_t effective = pin[0] == 0 ? pin[1] : pin[0] == 1 ? upin : UINT8_MAX;
	/* A DETECTED app can have no PIN state until it is selected. Never submit a PIN. */
	if (effective != 3u && !(entry[1] == 1u && effective == 0u)) {
		printf("annibale-modem: UIM primary GW enrollment unavailable: effective PIN=%u\n", effective);
		return;
	}
	modem_enroll.app = (uint16_t)app; /* Preflight limits the target to logical slot 1. */
	modem_enroll.aid_len = entry[6];
	memcpy(modem_enroll.aid, entry + 7, entry[6]);
	modem_enroll.token = ++modem_enroll.generation;
	clock_interval_to_deadline(15u, NSEC_PER_SEC, &modem_enroll.deadline);
}

static void
modem_enroll_expire(void)
{
	if ((modem_enroll.token != 0 || modem_enroll.phase == ENROLL_REPLY ||
	    modem_enroll.phase == ENROLL_REREAD) &&
	    mach_absolute_time() >= modem_enroll.deadline) {
		modem_enroll.token = 0;
		if (modem_enroll.phase == ENROLL_REPLY || modem_enroll.phase == ENROLL_REREAD) {
			modem_enroll_finish("timed out");
		}
	}
}

static int modem_enroll_submit(int token);

static void
modem_enroll_poll(void)
{
	modem_enroll_expire();
	/* modem_enroll=2 activates the observed session at boot, as QCRIL does on Android. */
	if (modem_enroll_arg == 2 && modem_enroll.phase == ENROLL_UNUSED && modem_enroll.token != 0) {
		(void)modem_enroll_submit(modem_enroll.token);
	}
	if (modem_enroll.phase == ENROLL_REREAD && modem_enroll.txn == 0) {
		if (!modem_nas_trace_dms_online() || !qmi_slots[SLOT_UIM].online ||
		    modem_uim_query_status() != 0) {
			modem_enroll_finish("card reread failed");
		} else {
			modem_enroll.txn = qmi_slots[SLOT_UIM].next_txn;
		}
	}
}

static int
modem_enroll_submit(int token)
{
	if (!modem_enroll_enabled()) {
		return ENOTSUP;
	}
	modem_enroll_expire();
	if (modem_enroll.phase != ENROLL_UNUSED) {
		return EALREADY;
	}
	const struct qmi_svc_slot *uim = &qmi_slots[SLOT_UIM];
	if (token <= 0 || token != modem_enroll.token || !modem_nas_trace_dms_online() ||
	    !uim->online || uim->node != QRTR_NODE_MPSS) {
		return EAGAIN;
	}

	/* Primary GW, activate; slot 1 and the AID from the matched card reply. */
	uint8_t tlvs[10 + sizeof(modem_enroll.aid)] = {
		0x01, 2, 0, 0, 1, 0x10, (uint8_t)(2 + modem_enroll.aid_len), 0, 1, modem_enroll.aid_len,
	};
	memcpy(tlvs + 10, modem_enroll.aid, modem_enroll.aid_len);
	modem_enroll.token = 0;
	modem_enroll.phase = ENROLL_REPLY;
	int error = modem_qmi_send(SLOT_UIM, QMI_UIM_CHANGE_PROVISIONING_SESSION, tlvs,
	    (uint16_t)(10 + modem_enroll.aid_len));
	if (error != 0) {
		modem_enroll_finish("send failed");
		return error;
	}
	modem_enroll.txn = uim->next_txn;
	clock_interval_to_deadline(10u, NSEC_PER_SEC, &modem_enroll.deadline);
	printf("annibale-modem: UIM primary GW enrollment request port=%u txn=%u\n", uim->port, modem_enroll.txn);
	return 0;
}

static void
modem_enroll_receive(uint8_t flags, uint16_t txn, const uint8_t *tlvs, uint16_t len)
{
	modem_enroll_expire();
	if (modem_enroll.phase != ENROLL_REPLY || txn == 0 || txn != modem_enroll.txn || flags != 0x02u) {
		return;
	}
	uint16_t result, error;
	if (!modem_nas_trace_dms_online() || !svc_qmi_read_exact_result(tlvs, len, &result, &error)) {
		modem_enroll_finish("invalid response");
		return;
	}
	printf("annibale-modem: UIM primary GW enrollment response port=%u txn=%u res=%u err=%u\n",
	    qmi_slots[SLOT_UIM].port, txn, result, error);
	if (result != 0) {
		modem_enroll_finish("rejected");
		return;
	}
	modem_enroll.phase = ENROLL_REREAD;
	modem_enroll.txn = 0;
	clock_interval_to_deadline(10u, NSEC_PER_SEC, &modem_enroll.deadline);
	modem_enroll_poll();
}

static bool
modem_enroll_same_application(uint16_t app, const uint8_t *entry)
{
	return entry != NULL && entry[0] == 2u && app == modem_enroll.app &&
	       entry[6] == modem_enroll.aid_len && memcmp(entry + 7, modem_enroll.aid, entry[6]) == 0;
}

static bool
modem_enroll_verify(uint16_t txn, bool target, uint16_t app, const uint8_t *entry, bool ready)
{
	modem_enroll_expire();
	if (modem_enroll.phase != ENROLL_REREAD || txn == 0 || txn != modem_enroll.txn) {
		return false;
	}
	bool same = target && modem_nas_trace_dms_online() && modem_enroll_same_application(app, entry);
	if (same && ready) {
		printf("annibale-modem: UIM primary GW enrollment USIM READY\n");
		modem_enroll.phase = ENROLL_CONFIRMED;
		modem_enroll.txn = 0;
		return true;
	}
	if (same && (entry[1] == 1u || entry[1] == 4u || entry[1] == 7u)) {
		/* The selected app can still be initializing or busy when the first reply arrives. */
		modem_enroll.txn = 0;
	} else {
		modem_enroll_finish("USIM READY not confirmed");
	}
	return false;
}

/* A positive write attests that the operator verified enablement for this observed card. */
static int
modem_enroll_sysctl SYSCTL_HANDLER_ARGS
{
	(void)oidp;
	(void)arg1;
	(void)arg2;
	int error = suser(kauth_cred_get(), NULL);
	if (error != 0 || !modem_enroll_enabled()) {
		return error != 0 ? error : ENOTSUP;
	}
	int token;
	if (req->newptr != USER_ADDR_NULL) {
		if (req->newlen != sizeof(token)) {
			return EINVAL;
		}
		error = SYSCTL_IN(req, &token, sizeof(token));
		if (error != 0) {
			return error;
		}
		lck_mtx_lock(&modem_lock);
		error = modem_enroll_submit(token);
		lck_mtx_unlock(&modem_lock);
		return error;
	}
	lck_mtx_lock(&modem_lock);
	modem_enroll_expire();
	token = modem_enroll.token;
	lck_mtx_unlock(&modem_lock);
	return SYSCTL_OUT(req, &token, sizeof(token));
}

SYSCTL_PROC(_kern_annibale, OID_AUTO, modem_enroll, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    NULL, 0, modem_enroll_sysctl, "I", "Authorize one primary GW activation for the current observation");
