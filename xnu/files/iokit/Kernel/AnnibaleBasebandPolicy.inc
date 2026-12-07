/*
 * What the baseband bridge decides on its own, included by AnnibaleBaseband.cpp before the host side: the requests it answers
 * itself (PDC configuration, Apple's COEX extensions, NAS subscriptions on the shared port), the requests the modem leaves
 * unanswered, and the NAS usage preference after each registration. bb_lock is held
 * except in the *_poll functions. tools/tests/test-annibale-bb-mux.py runs them against a fake QRTR router.
 */

/*
 * PDC (0x24) requests that change the modem's active configuration: Set Selected Config 0x23, Delete Config 0x25 and Activate
 * Config 0x27. Once the carrier bundle is set up CommCenter sends Activate Config; on this modem it restarts the subscription,
 * the GW session is lost (UIM answers NOT_PROVISIONED) and the modem leaves the network. Apple's carrier configuration does not
 * apply to this modem (P13: its built-in configuration stays), so these are answered here: success, and the indication of the
 * same id with result 0 (TLV 0x02) and the request's token (TLV 0x10), as libqmi's qmi-service-pdc defines them.
 */
static bool
bb_pdc_local(uint32_t channel, const struct bbq_result &r, const uint8_t *sdu)
{
	static uint32_t logged;
	uint8_t status[3 + 2 + 3 + 4];
	uint32_t vlen = 0, st, n, message = r.len >= BBQ_SDU_HDR ? bbq_rd16(sdu + 3) : 0;
	const uint8_t *token;
	const uint8_t ok[2] = { 0, 0 };

	if (r.service != 0x24u || r.len < BBQ_SDU_HDR || sdu[0] != BBQ_REQUEST || BBQ_SDU_HDR + bbq_rd16(sdu + 5) > r.len ||
	    (message != 0x23u && message != 0x25u && message != 0x27u)) {
		return false;
	}
	n = bbq_service_message(BBQ_RESPONSE, bbq_rd16(sdu + 1), message, r.service, r.cid, 0, NULL, 0, bb_out, sizeof(bb_out));
	if (n != 0) {
		bb_push(channel, bb_out, n);
	}
	st = bb_tlv(status, 0x02, ok, 2);
	token = bbq_tlv(sdu + BBQ_SDU_HDR, bbq_rd16(sdu + 5), 0x10, &vlen);
	if (token != NULL && vlen == 4u) {
		st += bb_tlv(status + st, 0x10, token, 4);
	}
	n = bbq_service_message(BBQ_INDICATION, 0, message, r.service, r.cid, 0, status, st, bb_out, sizeof(bb_out));
	if (n != 0) {
		bb_push(channel, bb_out, n);
	}
	if (logged++ < 16u) {
		IOLog("annibale-bb: PDC message 0x%x from cid %u answered here, not sent to the modem\n", message, r.cid);
	}
	return true;
}

/*
 * Apple's coexistence extensions of COEX (0x22): Set Tx Antenna Map 0x4b, Set CC1 0x4d, Set CC2 0x4e, the transparent message 0x55
 * and Set Client Antenna Blocking Extended 0x58. They configure the coexistence of Apple's modem with Apple's Wi-Fi and Bluetooth
 * chips; this MPSS answers them NOT_SUPPORTED (0x55 now and then not at all). CommCenter's coex module then fails its push and
 * resets the baseband with DMS Set Operating Mode 4, which this modem does not come back from without a restart (P13 9.22.5), so
 * they are answered here: success, no TLV beyond the result.
 */
static bool
bb_coex_local(uint32_t channel, const struct bbq_result &r, const uint8_t *sdu)
{
	static uint32_t logged;
	uint32_t n, message = r.len >= BBQ_SDU_HDR ? bbq_rd16(sdu + 3) : 0;

	if (r.service != 0x22u || r.len < BBQ_SDU_HDR || sdu[0] != BBQ_REQUEST ||
	    (message != 0x4bu && message != 0x4du && message != 0x4eu && message != 0x55u && message != 0x58u)) {
		return false;
	}
	n = bbq_service_message(BBQ_RESPONSE, bbq_rd16(sdu + 1), message, r.service, r.cid, 0, NULL, 0, bb_out, sizeof(bb_out));
	if (n != 0) {
		bb_push(channel, bb_out, n);
	}
	if (logged++ < 16u) {
		IOLog("annibale-bb: COEX message 0x%x from cid %u answered here, not sent to the modem\n", message, r.cid);
	}
	return true;
}

/*
 * NAS subscriptions on the shared port. Each of CommCenter's NAS clients binds itself to a subscription (Bind Subscription 0x45, TLV
 * 0x01: 0 primary, 1 secondary) and sets that subscription's preferences (0x33). On the shared port they are one client of the modem,
 * so a secondary bind moved the primary card's clients to the empty slot two: the modem sent no serving system indications and the
 * card never registered, depending on which bind came last (rounds k27, k28, k30; P13 9.22.5). The bindings to another subscription
 * and the preferences of clients so bound are taken here and not sent; the shared client stays on the primary subscription.
 *
 * Preferences (0x33) that carry only Apple's TLVs (0xa0 and up) are taken here too. This modem does not know them and ignores
 * them, so such a request changes nothing; still it waits on the modem's call manager. In round k35 the first of them (TLVs 0xa5,
 * 0xa4, 0xa6) was never answered and no NAS request on the shared port was answered after it, again when CommCenter restarted on
 * a new port; in k34 the same request was answered.
 */
static struct {
	uint64_t generation;
	uint8_t subscription;
} bb_nas_sub[BBQ_MAX_CLIENTS];

/* Whether a request has TLVs and all of them are Apple's. */
static bool
bb_apple_tlvs_only(const uint8_t *tlvs, uint32_t n)
{
	uint32_t i = 0;

	while (n - i >= 3u) {
		uint32_t len = (uint32_t)tlvs[i + 1] | (uint32_t)tlvs[i + 2] << 8;
		if (tlvs[i] < 0xa0u || len > n - i - 3u) {
			return false;
		}
		i += 3u + len;
	}
	return n != 0 && i == n;
}

static bool
bb_nas_sub_local(uint32_t channel, const struct bbq_result &r, const uint8_t *sdu)
{
	static uint32_t logged, logged_apple;
	uint32_t n, vlen = 0, message = r.len >= BBQ_SDU_HDR ? bbq_rd16(sdu + 3) : 0;
	const uint8_t *v;
	bool apple = false;

	if (r.service != 0x03u || r.slot < 0 || bbq_mux_index(r.service) < 0 || r.len < BBQ_SDU_HDR || sdu[0] != BBQ_REQUEST ||
	    BBQ_SDU_HDR + bbq_rd16(sdu + 5) > r.len) {
		return false;
	}
	uint64_t generation = bb_qmux.client[r.slot].generation;
	if (message == 0x45u && (v = bbq_tlv(sdu + BBQ_SDU_HDR, bbq_rd16(sdu + 5), 0x01, &vlen)) != NULL && vlen >= 1u) {
		bb_nas_sub[r.slot].generation = generation;
		bb_nas_sub[r.slot].subscription = v[0];
		if (v[0] == 0) {
			return false;
		}
	} else if (message != 0x33u) {
		return false;
	} else if (bb_nas_sub[r.slot].generation != generation || bb_nas_sub[r.slot].subscription == 0) {
		apple = bb_apple_tlvs_only(sdu + BBQ_SDU_HDR, bbq_rd16(sdu + 5));
		if (!apple) {
			return false;
		}
	}
	n = bbq_service_message(BBQ_RESPONSE, bbq_rd16(sdu + 1), message, r.service, r.cid, 0, NULL, 0, bb_out, sizeof(bb_out));
	if (n != 0) {
		bb_push(channel, bb_out, n);
	}
	if (apple) {
		if (logged_apple++ < 16u) {
			IOLog("annibale-bb: NAS preferences of cid %u with Apple's TLVs only (first 0x%x) answered here\n", r.cid,
			    sdu[BBQ_SDU_HDR]);
		}
	} else if (logged++ < 16u) {
		IOLog("annibale-bb: NAS message 0x%x of cid %u (subscription %u) answered here, not sent to the shared port\n", message,
		    r.cid, bb_nas_sub[r.slot].subscription);
	}
	return true;
}

/*
 * Requests the modem has not answered. CommCenter gives a QMI request 25 seconds and then resets the baseband ("Reset requested
 * ...: ATCS_TIMEOUT on message for svc=34 client=1 (txid=9 msgid=0x55)"). The MPSS answers most of COEX's Apple message 0x55
 * NOT_SUPPORTED but leaves some unanswered, and on 2026-12-08 that reset the baseband about every 20 seconds (P13 9.22.4). A
 * request still unanswered after BB_ANSWER_SECONDS is answered here NOT_SUPPORTED; its answer, if it comes later, is dropped.
 * Indications and the requests answered here (CTL, Apple's private services, PDC) are not tracked. Under bb_lock.
 */
#define BB_PENDING              128u
#define BB_ANSWER_SECONDS       20u
#define BB_LATE_SECONDS         120u    /* how long an answered-here entry waits for the late answer it drops */

static struct bb_pending {
	uint64_t generation;                    /* the client's when the request left; 0: the entry is free */
	uint64_t due;                           /* answer it here (or, once answered here, forget it) at this time */
	uint32_t slot;
	uint16_t txn, message;
	uint8_t service, cid;
	bool answered;
} bb_pending[BB_PENDING];
static uint32_t bb_answered_here;

/*
 * A request is about to leave for the modem: tracked until answered, from before the send so that an answer cannot overtake it.
 * With every entry in use, the one due first is given up. NULL for what is not a request.
 */
static struct bb_pending *
bb_pending_add(const bb_tx &tx)
{
	struct bb_pending *e = &bb_pending[0];

	if (tx.len < BBQ_SDU_HDR || tx.data[0] != BBQ_REQUEST) {
		return NULL;
	}
	for (unsigned i = 0; i < BB_PENDING; i++) {
		if (bb_pending[i].generation == 0) {
			e = &bb_pending[i];
			break;
		}
		if (bb_pending[i].due < e->due) {
			e = &bb_pending[i];
		}
	}
	clock_interval_to_deadline(BB_ANSWER_SECONDS, kSecondScale, &e->due);
	e->generation = tx.generation;
	e->slot = tx.slot;
	e->txn = (uint16_t)bbq_rd16(tx.data + 1);
	e->message = (uint16_t)bbq_rd16(tx.data + 3);
	e->service = tx.service;
	e->cid = tx.cid;
	e->answered = false;
	return e;
}

/* The modem answered client `slot`'s transaction `txn`: true if that request was answered here already, so this answer goes. */
static bool
bb_pending_answered(int slot, uint32_t txn)
{
	for (unsigned i = 0; slot >= 0 && i < BB_PENDING; i++) {
		struct bb_pending *e = &bb_pending[i];
		if (e->generation != 0 && e->slot == (uint32_t)slot && e->txn == txn &&
		    e->generation == bb_qmux.client[slot].generation) {
			bool late = e->answered;
			e->generation = 0;
			return late;
		}
	}
	return false;
}

static void
bb_pending_expire(void)
{
	uint64_t now = mach_absolute_time();

	for (unsigned i = 0; i < BB_PENDING; i++) {
		struct bb_pending *e = &bb_pending[i];
		uint32_t n;

		if (e->generation == 0 || now < e->due) {
			continue;
		}
		if (e->answered || !bbq_queued_client_current(&bb_qmux, e->slot, e->generation)) {
			e->generation = 0;
			continue;
		}
		n = bbq_service_message(BBQ_RESPONSE, e->txn, e->message, e->service, e->cid, BBQ_ERR_NOT_SUPPORTED, NULL, 0, bb_out,
		    sizeof(bb_out));
		if (n != 0) {
			bb_push(bb_qmux_channel(bb_qmux.client[e->slot].channel), bb_out, n, (int)e->slot);
		}
		if (bb_answered_here++ < 32u) {
			IOLog("annibale-bb: svc 0x%x msg 0x%x txn %u of cid %u unanswered by the modem for %u s; answered not supported\n",
			    e->service, e->message, e->txn, e->cid, BB_ANSWER_SECONDS);
		}
		e->answered = true;
		clock_interval_to_deadline(BB_LATE_SECONDS, kSecondScale, &e->due);
	}
}

/*
 * NAS serving system (indication 0x24, TLV 0x01: registration state, CS and PS attach, selected network, radio interfaces), logged
 * when it changes. With modem_nas_usage=2 each registration is followed by NAS Set System Selection Preference: usage preference 2
 * (data centric) until the modem power cycles, as the standalone driver does (P13 开机自动激活). A voice-centric modem without IMS
 * voice leaves 5G about 90 seconds after registering; with CommCenter attached that move ends in the MPSS assert of P13 9.22.4.
 * Activating the subscription loads the voice-centric setting again, hence after every registration.
 *
 * The request leaves on a QRTR port of its own, a NAS client the modem sees apart from CommCenter's shared one, like the standalone
 * driver's: sent on the shared port, the modem stopped answering CommCenter's NAS requests after it (round k24, P13 9.22.5).
 */
static uint32_t bb_usage_arg, bb_serving_changes, bb_usage_requests;
static struct {
	bool known, usage_sent;
	uint8_t reg, cs, ps, rat;
} bb_serving;
static struct {
	bool want, close;                       /* bb_lock: a request to send, the port to close (the MPSS stopped) */
	uint32_t node, port;                    /* the NAS server */
} bb_usage;
static struct annibale_qrtr_port *bb_usage_port;    /* the worker thread's only */

static void
bb_nas_serving(int slot, const uint8_t *sdu, uint32_t n)
{
	uint32_t vlen = 0;
	const uint8_t *v;

	if (slot < 0 || n < BBQ_SDU_HDR || sdu[0] != BBQ_INDICATION || bbq_rd16(sdu + 3) != 0x24u ||
	    BBQ_SDU_HDR + bbq_rd16(sdu + 5) > n || (v = bbq_tlv(sdu + BBQ_SDU_HDR, bbq_rd16(sdu + 5), 0x01, &vlen)) == NULL || vlen < 5u) {
		return;
	}
	uint8_t rat = vlen > 5u && v[4] != 0 ? v[5] : 0;
	if (!bb_serving.known || v[0] != bb_serving.reg || v[1] != bb_serving.cs || v[2] != bb_serving.ps || rat != bb_serving.rat) {
		IOLog("annibale-bb: NAS serving system: registration %u, CS %u, PS %u, radio %u\n", v[0], v[1], v[2], rat);
		bb_serving_changes++;
		bb_serving.known = true;
		bb_serving.reg = v[0];
		bb_serving.cs = v[1];
		bb_serving.ps = v[2];
		bb_serving.rat = rat;
	}
	if (v[0] != 1u) {
		bb_serving.usage_sent = false;
		return;
	}
	if (bb_usage_arg != 2u || bb_serving.usage_sent) {
		return;
	}
	bb_serving.usage_sent = true;
	bb_usage.want = true;
	bb_usage.node = bb_qmux.client[slot].node;
	bb_usage.port = bb_qmux.client[slot].port;
}

static void
bb_qrtr_usage_receive(void *, uint32_t, uint32_t, const void *data, size_t length)
{
	const uint8_t *sdu = static_cast<const uint8_t *>(data);
	uint32_t vlen = 0;
	const uint8_t *v;

	if (length < BBQ_SDU_HDR || sdu[0] != BBQ_RESPONSE || bbq_rd16(sdu + 3) != 0x33u || BBQ_SDU_HDR + bbq_rd16(sdu + 5) > length) {
		return;
	}
	v = bbq_tlv(sdu + BBQ_SDU_HDR, bbq_rd16(sdu + 5), 0x02, &vlen);
	IOLog("annibale-bb: NAS usage preference answer: error %u\n", v != NULL && vlen == 4u ? bbq_rd16(v + 2) : 0xffffu);
}

/* The worker thread, bb_lock not held: the usage request out, on the port of its own. */
static void
bb_usage_poll(void)
{
	/* Change Duration 0 (until power cycle), Usage Preference 2 */
	static const uint8_t req[] = { BBQ_REQUEST, 1, 0, 0x33, 0, 11, 0, 0x17, 1, 0, 0, 0x21, 4, 0, 2, 0, 0, 0 };
	bool want, close;
	uint32_t node, to;
	int error;

	IOLockLock(bb_lock);
	want = bb_usage.want;
	close = bb_usage.close;
	node = bb_usage.node;
	to = bb_usage.port;
	bb_usage.want = bb_usage.close = false;
	IOLockUnlock(bb_lock);
	if (close && bb_usage_port != NULL) {
		annibale_qrtr.close(bb_usage_port);
		bb_usage_port = NULL;
	}
	if (!want) {
		return;
	}
	if (bb_usage_port == NULL) {
		bb_usage_port = annibale_qrtr.open(bb_qrtr_usage_receive, NULL, NULL);
	}
	error = bb_usage_port == NULL ? ENOSPC : annibale_qrtr.send(bb_usage_port, node, to, req, sizeof(req));
	bb_usage_requests += error == 0;
	IOLog("annibale-bb: NAS usage preference data centric until the modem power cycles: sent to %u:%u, error %d\n", node, to, error);
}
