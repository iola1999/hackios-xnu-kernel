#define PDC_SERVICE                   0x24u
#define PDC_GET_SELECTED_CONFIG       0x0022u
#define PDC_GET_CONFIG_INFO           0x0028u
#define PDC_CONFIG_MODEM_SW           1u
#define PDC_CONFIG_ID_MAX             124u
#define PDC_TIMEOUT_SECS              5u

struct modem_pdc_id {
	uint8_t len, bytes[PDC_CONFIG_ID_MAX];
	bool pending_only;
};

static struct {
	struct annibale_qrtr_port *client;
	uint64_t deadline;
	uint32_t port, restart;
	uint16_t txn;
	bool announced, waiting, acked, indicated, done;
	uint16_t error;
	bool pending, description, cmcc, version_valid;
	uint32_t version;
	struct modem_pdc_id selected[2];
} pdc;

static unsigned
modem_pdc_subscription(void)
{
	return (pdc.txn - 1u) & 1u;
}

static const char *
modem_pdc_role(void)
{
	return modem_pdc_subscription() == 0 ? "primary" : "secondary";
}

static uint16_t
modem_pdc_message(void)
{
	return pdc.txn <= 2 ? PDC_GET_SELECTED_CONFIG : PDC_GET_CONFIG_INFO;
}

static bool
modem_pdc_current(void)
{
	uint32_t node, port;
	return modem_subscription_card_current() && pdc.restart == mpss_restart_count &&
	       annibale_qrtr_mpss_server_find(PDC_SERVICE, &node, &port) && port == pdc.port;
}

static void
modem_pdc_invalidate(const char *reason)
{
	if (pdc.client != NULL && !pdc.done) {
		pdc.done = true;
		printf("annibale-modem: PDC stopped after %s\n", reason);
	}
}

static void
modem_pdc_server(__unused void *arg, bool arrived, uint32_t service,
    __unused uint32_t version, __unused uint32_t instance, uint32_t node, uint32_t port)
{
	if (service != PDC_SERVICE || node != QRTR_NODE_MPSS) {
		return;
	}
	lck_mtx_lock(&modem_lock);
	if ((!arrived && port == pdc.port) || (arrived && !modem_pdc_current())) {
		modem_pdc_invalidate("PDC endpoint change");
	} else if (arrived && port == pdc.port && pdc.client != NULL && !pdc.done && !pdc.announced) {
		if (mach_absolute_time() >= pdc.deadline) {
			modem_pdc_invalidate("PDC announcement timeout");
		} else {
			pdc.announced = true;
		}
	}
	lck_mtx_unlock(&modem_lock);
}

static bool
modem_pdc_cmcc(const uint8_t *description, size_t size)
{
	for (size_t i = 0; i < size; i++) {
		const char *text = (const char *)description + i;
		size_t left = size - i;
		if ((left >= 4 && strncasecmp(text, "CMCC", 4) == 0) ||
		    (left >= 12 && strncasecmp(text, "China Mobile", 12) == 0) ||
		    (left >= 11 && strncasecmp(text, "ChinaMobile", 11) == 0)) {
			return true;
		}
	}
	return false;
}

static bool
modem_pdc_indication(uint16_t message, const uint8_t *tlvs, size_t len)
{
	const uint8_t *active = NULL, *pending = NULL, *description = NULL;
	unsigned fields_seen = 0;
	uint16_t error = 0;
	size_t active_len = 0, pending_len = 0, description_len = 0;
	uint32_t profile_version = 0;
	bool version_valid = false;

	while (len >= 3u) {
		unsigned tag = tlvs[0], size = tlvs[1] | ((unsigned)tlvs[2] << 8);
		const uint8_t *value = tlvs + 3;
		if (size > len - 3u) {
			return false;
		}
		unsigned bit = tag == 1 ? 1u : (tag >= 0x10 && tag <= 0x13 ? 2u << (tag - 0x10) : 0);
		if (fields_seen & bit) {
			return false;
		}
		fields_seen |= bit;
		switch (tag) {
		case 1:
			if (size != 2) {
				return false;
			}
			error = (uint16_t)(value[0] | ((unsigned)value[1] << 8));
			break;
		case 0x10:
			if (size != 4 || value[0] != pdc.txn || value[1] || value[2] || value[3]) {
				return false;
			}
			break;
		case 0x11:
		case 0x12:
			if (message == PDC_GET_SELECTED_CONFIG) {
				if (size == 0 || value[0] > PDC_CONFIG_ID_MAX || size != 1u + value[0]) {
					return false;
				}
				if (tag == 0x11) {
					active_len = value[0];
					active = value + 1;
				} else {
					pending_len = value[0];
					pending = value + 1;
				}
			} else if (tag == 0x12) {
				if (size == 0 || size != 1u + value[0]) {
					return false;
				}
				description_len = value[0];
				description = value + 1;
			}
			break;
		case 0x13:
			if (message == PDC_GET_CONFIG_INFO) {
				if (size != 4) {
					return false;
				}
				profile_version = value[0] | ((uint32_t)value[1] << 8) |
				    ((uint32_t)value[2] << 16) | ((uint32_t)value[3] << 24);
				version_valid = true;
			}
			break;
		}
		tlvs += 3u + size;
		len -= 3u + size;
	}
	if (len != 0 || (fields_seen & 3u) != 3u) {
		return false;
	}
	pdc.error = error;
	if (message == PDC_GET_SELECTED_CONFIG) {
		struct modem_pdc_id *id = &pdc.selected[modem_pdc_subscription()];
		id->pending_only = error == 0 && active_len == 0 && pending_len != 0;
		id->len = error == 0 ? (uint8_t)(id->pending_only ? pending_len : active_len) : 0;
		pdc.pending = error == 0 && pending_len != 0;
		if (id->len != 0) {
			memcpy(id->bytes, id->pending_only ? pending : active, id->len);
		}
	} else {
		pdc.description = error == 0 && description_len != 0;
		pdc.cmcc = pdc.description && modem_pdc_cmcc(description, description_len);
		pdc.version_valid = error == 0 && version_valid;
		pdc.version = pdc.version_valid ? profile_version : 0;
	}
	return true;
}

static void
modem_pdc_rx(__unused void *context, uint32_t node, uint32_t port, const void *data, size_t size)
{
	const uint8_t *msg = data;
	if (node != QRTR_NODE_MPSS || size < QMI_HEADER_SIZE ||
	    (msg[0] != QMI_RESPONSE && msg[0] != QMI_INDICATION)) {
		return;
	}
	uint16_t message = (uint16_t)(msg[3] | ((unsigned)msg[4] << 8));
	uint16_t length = (uint16_t)(msg[5] | ((unsigned)msg[6] << 8));
	if (size != QMI_HEADER_SIZE + (size_t)length) {
		return;
	}
	const uint8_t *tlvs = msg + QMI_HEADER_SIZE;
	lck_mtx_lock(&modem_lock);
	if (pdc.done || !pdc.waiting || message != modem_pdc_message() || port != pdc.port ||
	    !modem_pdc_current() || mach_absolute_time() >= pdc.deadline) {
		goto out;
	}
	const char *role = modem_pdc_role();
	struct modem_pdc_id *id = &pdc.selected[modem_pdc_subscription()];
	if (msg[0] == QMI_RESPONSE) {
		uint16_t result, error, txn = (uint16_t)(msg[1] | ((unsigned)msg[2] << 8));
		if (pdc.acked || txn != pdc.txn || !svc_qmi_read_exact_result(tlvs, length, &result, &error)) {
			goto out;
		}
		if (result != 0) {
			printf("annibale-modem: PDC %s msg=%#x request error=%u\n", role, message, error);
			if (message == PDC_GET_SELECTED_CONFIG) {
				id->len = 0;
			}
			pdc.waiting = false;
			goto out;
		}
		pdc.acked = true;
	} else if (!pdc.indicated) {
		pdc.indicated = modem_pdc_indication(message, tlvs, length);
	}
	if (pdc.acked && pdc.indicated) {
		if (message == PDC_GET_SELECTED_CONFIG) {
			const struct modem_pdc_id *primary = &pdc.selected[0];
			bool active = id->len != 0 && !id->pending_only;
			int match = pdc.txn != 2 || primary->len == 0 || primary->pending_only || !active ? -1 :
			    primary->len == id->len && memcmp(primary->bytes, id->bytes, id->len) == 0;
			printf("annibale-modem: PDC %s selected error=%u active=%u pending=%u matches_primary=%d\n",
			    role, pdc.error, active, pdc.pending, match);
		} else {
			printf("annibale-modem: PDC %s info error=%u description=%u cmcc=%d version_valid=%u version=%#x source=%s\n",
			    role, pdc.error, pdc.description, pdc.description ? (int)pdc.cmcc : -1,
			    pdc.version_valid, pdc.version, id->pending_only ? "pending" : "active");
		}
		pdc.waiting = false;
	}
out:
	lck_mtx_unlock(&modem_lock);
}

static void
modem_pdc_poll(void)
{
	if (!modem_nas_subscription_enabled() || pdc.done) {
		return;
	}
	if (pdc.client == NULL) {
		uint32_t node;
		/* PDC reads the modem's selected profile, even before a USIM is ready. */
		if (!modem_subscription_card_current() || !annibale_qrtr_mpss_server_find(PDC_SERVICE, &node, &pdc.port)) {
			return;
		}
		pdc.client = annibale_qrtr.open(modem_pdc_rx, modem_pdc_server, NULL);
		if (pdc.client == NULL) {
			pdc.done = true;
			printf("annibale-modem: PDC no QRTR client\n");
			return;
		}
		pdc.restart = mpss_restart_count;
		if (annibale_qrtr.lookup(pdc.client, PDC_SERVICE, 0, 0) != 0) {
			modem_pdc_invalidate("PDC lookup failed");
			return;
		}
		clock_interval_to_deadline(PDC_TIMEOUT_SECS, NSEC_PER_SEC, &pdc.deadline);
	}
	if (!modem_pdc_current()) {
		modem_pdc_invalidate("endpoint or SIM change");
		return;
	}
	/* A fresh QRTR lookup receives withdrawals only after its initial announcements. */
	if (!pdc.announced) {
		if (mach_absolute_time() >= pdc.deadline) {
			modem_pdc_invalidate("PDC announcement timeout");
		}
		return;
	}
	if (pdc.waiting) {
		if (mach_absolute_time() < pdc.deadline) {
			return;
		}
		printf("annibale-modem: PDC %s msg=%#x timeout ack=%u indication=%u\n",
		    modem_pdc_role(), modem_pdc_message(), pdc.acked, pdc.indicated);
		if (pdc.txn <= 2) {
			pdc.selected[modem_pdc_subscription()].len = 0;
		}
		pdc.waiting = false;
	}
	/* Prefer the active profile; a completed selection can return only a pending one. */
	do {
		pdc.txn++;
	} while (pdc.txn >= 3 && pdc.txn <= 4 && pdc.selected[modem_pdc_subscription()].len == 0);
	if (pdc.txn > 4) {
		pdc.done = true;
		return;
	}
	const uint8_t token[] = {0x10, 4, 0, (uint8_t)pdc.txn, 0, 0, 0};
	uint8_t query[3 + 5 + PDC_CONFIG_ID_MAX + sizeof(token)] = {0x01, 4, 0, PDC_CONFIG_MODEM_SW, 0, 0, 0};
	size_t query_len = 7;
	unsigned subscription = modem_pdc_subscription();
	uint16_t message = modem_pdc_message();
	if (message == PDC_GET_CONFIG_INFO) {
		const struct modem_pdc_id *id = &pdc.selected[subscription];
		query[1] = 5u + id->len;
		query[query_len++] = id->len;
		memcpy(query + query_len, id->bytes, id->len);
		query_len += id->len;
	}
	memcpy(query + query_len, token, sizeof(token));
	query_len += sizeof(token);
	if (message == PDC_GET_SELECTED_CONFIG) {
		const uint8_t selector[] = {0x11, 4, 0, (uint8_t)subscription, 0, 0, 0};
		memcpy(query + query_len, selector, sizeof(selector));
		query_len += sizeof(selector);
	}
	uint8_t msg[QMI_HEADER_SIZE + sizeof(query)];
	size_t length = annibale_qmi_encode_msg(msg, sizeof(msg), QMI_REQUEST, pdc.txn,
	    message, query, (uint16_t)query_len);
	pdc.acked = pdc.indicated = false;
	int error = annibale_qrtr.send(pdc.client, QRTR_NODE_MPSS, pdc.port, msg, length);
	if (error != 0) {
		printf("annibale-modem: PDC send failed error=%d\n", error);
		pdc.done = true;
		return;
	}
	pdc.waiting = true;
	clock_interval_to_deadline(PDC_TIMEOUT_SECS, NSEC_PER_SEC, &pdc.deadline);
}

/* QRTR close may wait for a receive callback that needs modem_lock. */
static void
modem_pdc_close(bool stopping)
{
	if (pdc.client == NULL) {
		return;
	}
	struct annibale_qrtr_port *client = NULL;
	lck_mtx_lock(&modem_lock);
	if (pdc.done || stopping) {
		client = pdc.client;
		pdc.client = NULL;
		pdc.waiting = false;
		memset(pdc.selected, 0, sizeof(pdc.selected));
	}
	lck_mtx_unlock(&modem_lock);
	if (client != NULL) {
		annibale_qrtr.close(client);
	}
}
