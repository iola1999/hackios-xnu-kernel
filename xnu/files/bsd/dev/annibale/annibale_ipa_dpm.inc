#ifndef _ANNIBALE_IPA_DPM_INC_
#define _ANNIBALE_IPA_DPM_INC_

/*
 * DPM (Data Port Mapper, QMI service 0x2f) Open Port client for the IPA WAN data path.
 *
 * The modem announces DPM on MPSS node 0 with a per-boot port; the port must be taken from the
 * current boot's announcement (retained rounds saw 90/92/88). Open Port (0x0020) TLV 0x11 carries
 * one hardware data port: endpoint type Embedded (4), interface 1, and the two IPA pipe numbers in
 * modem direction — RX endpoint = AP transmit pipe (2), TX endpoint = AP receive pipe (24), matching
 * ModemManager mm-port-qmi.c and libqmi qmi-service-dpm.json. The reply is the common Operation
 * Result TLV 0x02. This file is pure wire/state logic; the bring-up owns the QRTR port and the wait.
 */

#define QMI_SVC_DPM                     0x2fu
#define QMI_DPM_OPEN_PORT               0x0020u
#define QMI_DPM_CLOSE_PORT              0x0021u
#define QMI_DPM_TLV_HW_DATA_PORTS       0x11u
#define QMI_DPM_TLV_RESULT              0x02u
#define QMI_DATA_ENDPOINT_TYPE_EMBEDDED 4u
#define IPA_DPM_INTERFACE_NUMBER        1u
#define IPA_DPM_WAN_TX_EP               2u      /* APPS_WAN_PROD, AP transmit */
#define IPA_DPM_WAN_RX_EP               24u     /* APPS_WAN_CONS, AP receive */

static void
ipa_dpm_put16(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)(v & 0xff);
	p[1] = (uint8_t)(v >> 8);
}

static void
ipa_dpm_put32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v & 0xff);
	p[1] = (uint8_t)((v >> 8) & 0xff);
	p[2] = (uint8_t)((v >> 16) & 0xff);
	p[3] = (uint8_t)((v >> 24) & 0xff);
}

static uint16_t
ipa_dpm_get16(const uint8_t *p)
{
	return (uint16_t)(p[0] | ((uint16_t)p[1] << 8));
}

/*
 * Build the Open Port request: QMI header (type 0, txn, msg 0x0020) plus TLV 0x11 with a single
 * hardware data port element. Returns the message length, or 0 when the buffer is too small.
 */
static size_t
ipa_dpm_build_open_port(uint8_t *buf, size_t cap, uint16_t txn,
    uint32_t endpoint_type, uint32_t iface, uint32_t rx_ep, uint32_t tx_ep)
{
	uint8_t tlv[3 + 1 + 16];

	if (buf == NULL || cap < 7 + sizeof(tlv)) {
		return 0;
	}
	tlv[0] = QMI_DPM_TLV_HW_DATA_PORTS;
	ipa_dpm_put16(tlv + 1, (uint16_t)(1 + 16));
	tlv[3] = 1;                             /* one hardware data port */
	ipa_dpm_put32(tlv + 4, endpoint_type);
	ipa_dpm_put32(tlv + 8, iface);
	ipa_dpm_put32(tlv + 12, rx_ep);
	ipa_dpm_put32(tlv + 16, tx_ep);
	buf[0] = 0x00;                          /* QMI request */
	ipa_dpm_put16(buf + 1, txn);
	ipa_dpm_put16(buf + 3, QMI_DPM_OPEN_PORT);
	ipa_dpm_put16(buf + 5, (uint16_t)sizeof(tlv));
	memcpy(buf + 7, tlv, sizeof(tlv));
	return 7 + sizeof(tlv);
}

/* Locate a TLV in a QMI payload; returns its value pointer and length, or NULL. */
static const uint8_t *
ipa_dpm_find_tlv(const uint8_t *tlvs, size_t len, uint8_t type, uint16_t *out_len)
{
	size_t off = 0;

	while (off + 3 <= len) {
		uint8_t t = tlvs[off];
		uint16_t l = ipa_dpm_get16(tlvs + off + 1);

		if (off + 3 + (size_t)l > len) {
			break;
		}
		if (t == type) {
			if (out_len != NULL) {
				*out_len = l;
			}
			return tlvs + off + 3;
		}
		off += 3 + (size_t)l;
	}
	return NULL;
}

/* Parse the Operation Result TLV 0x02 from a response payload. */
static int
ipa_dpm_parse_result(const uint8_t *tlvs, size_t len, uint16_t *result, uint16_t *error)
{
	uint16_t rlen = 0;
	const uint8_t *r = ipa_dpm_find_tlv(tlvs, len, QMI_DPM_TLV_RESULT, &rlen);

	if (r == NULL || rlen != 4) {
		return EPROTO;
	}
	*result = ipa_dpm_get16(r);
	*error = ipa_dpm_get16(r + 2);
	return 0;
}

/*
 * Per-boot DPM client state. The QRTR server callback records the announced endpoint; the receive
 * callback matches a response against the pending transaction. The bring-up serializes access.
 */
struct ipa_dpm_client {
	bool server_present;
	uint32_t node, remote_port;
	uint16_t next_txn;
	uint16_t pending_txn;                 /* 0: no request in flight */
	bool pending_done;
	uint16_t pending_result, pending_error;
	bool opened;
};

static void
ipa_dpm_client_init(struct ipa_dpm_client *c)
{
	*c = (struct ipa_dpm_client){ 0 };
}

/* QRTR server announcement for service 0x2f. A repeated announcement keeps the selected endpoint. */
static void
ipa_dpm_server_cb(struct ipa_dpm_client *c, bool arrived, uint32_t service,
    uint32_t node, uint32_t port)
{
	if (service != QMI_SVC_DPM) {
		return;
	}
	if (!arrived) {
		if (c->server_present && c->node == node && c->remote_port == port) {
			c->server_present = false;
			c->opened = false;
		}
		return;
	}
	if (!c->server_present) {
		c->server_present = true;
		c->node = node;
		c->remote_port = port;
	}
}

/* Allocate the next transaction and build the Open Port request for the WAN pipe pair. */
static size_t
ipa_dpm_open_port_request(struct ipa_dpm_client *c, uint8_t *buf, size_t cap)
{
	uint16_t txn;
	size_t n;

	if (!c->server_present || c->pending_txn != 0) {
		return 0;
	}
	txn = (uint16_t)(c->next_txn + 1u);
	if (txn == 0) {
		txn = 1;
	}
	n = ipa_dpm_build_open_port(buf, cap, txn, QMI_DATA_ENDPOINT_TYPE_EMBEDDED,
	    IPA_DPM_INTERFACE_NUMBER, IPA_DPM_WAN_TX_EP, IPA_DPM_WAN_RX_EP);
	if (n != 0) {
		c->next_txn = txn;
		c->pending_txn = txn;
		c->pending_done = false;
	}
	return n;
}

/*
 * Feed a received QMI message. Only a response from the selected endpoint that matches the pending
 * transaction completes it; anything else is ignored. Returns 1 when the pending request completed.
 */
static int
ipa_dpm_rx(struct ipa_dpm_client *c, uint32_t node, uint32_t port,
    const uint8_t *data, size_t len)
{
	uint16_t txn, msg, tlv_len, result = 0, error = 0;

	if (len < 7 || data[0] != 0x02) {
		return 0;
	}
	if (!c->server_present || node != c->node || port != c->remote_port) {
		return 0;
	}
	txn = ipa_dpm_get16(data + 1);
	msg = ipa_dpm_get16(data + 3);
	tlv_len = ipa_dpm_get16(data + 5);
	if (c->pending_txn == 0 || txn != c->pending_txn || msg != QMI_DPM_OPEN_PORT ||
	    (size_t)7 + tlv_len != len) {
		return 0;
	}
	if (ipa_dpm_parse_result(data + 7, tlv_len, &result, &error) != 0) {
		return 0;
	}
	c->pending_result = result;
	c->pending_error = error;
	c->pending_done = true;
	c->pending_txn = 0;
	c->opened = (result == 0 && error == 0);
	return 1;
}

#endif /* _ANNIBALE_IPA_DPM_INC_ */
