/*
 * Changes to complete HCI frames where 23G90 bluetoothd and the WCN7850 disagree about what a command asks for.
 * Included by annibale_bt_ios.c; bt_hci_adapt is protected by bt_ring_lock. A command is changed only when one
 * write holds exactly one complete command, as bt_answer_vendor() requires for its local replies.
 *
 * LE_Set_Event_Mask (0x2001): bluetoothd sets bit 40, LE Enhanced Connection Complete [v2]. That event belongs to
 * Periodic Advertising with Responses (LE features bits 43 and 44). On WCN7860, a controller of the same family
 * without those features, the bit stopped all LE ACL data to the host (onepluspad-2pro-macos ErhaiBtHciShim.h);
 * Linux hci_sync.c never sets it. Unless LE_Read_Local_Supported_Features reported one of the two features, the
 * bit is cleared and bit 9 (the v1 event, same fields without the v2 additions) is set in its place.
 *
 * Setup/Accept_Synchronous_Connection (0x0428/0x0429): bluetoothd's command table has no enhanced synchronous
 * commands, and it exchanges voice samples over HCI (SCO packets). The legacy commands leave the data path to the
 * controller's own configuration. When the controller lists both enhanced commands (Read_Local_Supported_Commands
 * octet 29 bits 3 and 4), a legacy command whose Voice_Setting is 16-bit two's complement linear PCM over CVSD
 * (0x0060) or uses transparent air coding becomes the enhanced command with the values of Linux hci_conn.c
 * hci_enhanced_setup_sync() and data path 0 (HCI). Its Command Status goes back to the host under the opcode the
 * host sent. Other voice settings pass unchanged.
 */

#define HCI_OP_RESET            0x0c03
#define HCI_OP_SETUP_SCO        0x0428
#define HCI_OP_ACCEPT_SCO       0x0429
#define HCI_OP_ENH_SETUP_SCO    0x043d
#define HCI_OP_ENH_ACCEPT_SCO   0x043e
#define HCI_OP_LE_EVENT_MASK    0x2001
#define HCI_OP_LOCAL_COMMANDS   0x1002
#define HCI_OP_LE_FEATURES      0x2003
#define HCI_EV_SYNC_COMPLETE    0x2c

struct bt_hci_adapt {
	uint8_t le_features[8];
	bool le_features_known;
	bool enhanced_sco;              /* both enhanced synchronous commands listed by the controller */
	uint8_t pending_setup, pending_accept;  /* rewritten commands whose Command Status has not come back */
	uint64_t le_mask_edits, sco_rewrites;
};

static struct bt_hci_adapt bt_hci_adapt;

static void
bt_put_le16(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)(v >> 8);
}

static void
bt_put_le32(uint8_t *p, uint32_t v)
{
	bt_put_le16(p, v);
	bt_put_le16(p + 2, v >> 16);
}

/* LE_Set_Event_Mask in cmd (12 bytes); true when it changed */
static bool
bt_hci_adapt_le_mask(struct bt_hci_adapt *a, uint8_t *cmd)
{
	uint8_t *mask = cmd + 4;
	bool pawr = a->le_features_known && (a->le_features[5] & 0x18) != 0;

	if (pawr || (mask[5] & 0x01) == 0) {
		return false;
	}
	mask[5] &= (uint8_t)~0x01;
	mask[1] |= 0x02;
	a->le_mask_edits++;
	return true;
}

/*
 * A legacy synchronous command in cmd rewritten in place as the enhanced one; returns its new length, 0 when it
 * stays as it is. cmd has room for 4 + 255 bytes.
 */
static uint32_t
bt_hci_adapt_sco(struct bt_hci_adapt *a, uint8_t *cmd, uint16_t op)
{
	bool accept = op == HCI_OP_ACCEPT_SCO;
	uint32_t link = accept ? 6u : 2u;       /* BD_ADDR, or Connection_Handle */
	uint8_t legacy[21];
	const uint8_t *f = legacy + link;       /* bandwidths 0..7, Max_Latency 8, Voice_Setting 10, effort 12, Packet_Type 13 */
	uint32_t voice, plen = link + 57u;
	uint8_t air, host, unit;
	uint32_t host_bandwidth;

	if (!a->enhanced_sco || cmd[3] != link + 15u) {
		return 0;
	}
	memcpy(legacy, cmd + 4, link + 15u);
	voice = f[10] | (uint32_t)f[11] << 8;
	if ((voice & 0x3ff) == 0x060) {
		air = 0x02;                     /* CVSD on the controller, 16-bit linear PCM over HCI */
		host = 0x04;
		host_bandwidth = 16000;
		unit = 16;
	} else if ((voice & 0x3) == 0x3) {
		air = 0x03;                     /* transparent: the host codes, the controller carries */
		host = 0x03;
		host_bandwidth = 8000;
		unit = 1;
	} else {
		return 0;
	}

	uint8_t *e = cmd + 4 + link;
	memset(cmd + 4, 0, plen);
	memcpy(cmd + 4, legacy, link);
	cmd[1] = accept ? (uint8_t)HCI_OP_ENH_ACCEPT_SCO : (uint8_t)HCI_OP_ENH_SETUP_SCO;
	cmd[2] = HCI_OP_ENH_SETUP_SCO >> 8;
	cmd[3] = (uint8_t)plen;
	memcpy(e, f, 8);                        /* Transmit/Receive_Bandwidth */
	e[8] = e[13] = air;                     /* Transmit/Receive_Coding_Format */
	bt_put_le16(e + 18, 60);                /* Transmit/Receive_Codec_Frame_Size */
	bt_put_le16(e + 20, 60);
	bt_put_le32(e + 22, host_bandwidth);    /* Input/Output_Bandwidth */
	bt_put_le32(e + 26, host_bandwidth);
	e[30] = e[35] = host;                   /* Input/Output_Coding_Format */
	bt_put_le16(e + 40, 16);                /* Input/Output_Coded_Data_Size */
	bt_put_le16(e + 42, 16);
	e[44] = e[45] = 2;                      /* Input/Output_PCM_Data_Format: two's complement */
	e[48] = e[49] = 0;                      /* Input/Output_Data_Path: HCI */
	e[50] = e[51] = unit;                   /* Input/Output_Transport_Unit_Size */
	e[52] = f[8];                           /* Max_Latency */
	e[53] = f[9];
	e[54] = f[13];                          /* Packet_Type */
	e[55] = f[14];
	e[56] = f[12];                          /* Retransmission_Effort */
	if (accept && a->pending_accept != UINT8_MAX) {
		a->pending_accept++;
	} else if (!accept && a->pending_setup != UINT8_MAX) {
		a->pending_setup++;
	}
	a->sco_rewrites++;
	return 4u + plen;
}

/* One complete host command in cmd[0, n), n == 4 + cmd[3]; returns the length to send from cmd, 0 when unchanged. */
static uint32_t
bt_hci_adapt_command(struct bt_hci_adapt *a, uint8_t *cmd, uint32_t n)
{
	uint16_t op = (uint16_t)(cmd[1] | cmd[2] << 8);

	if (op == HCI_OP_RESET) {
		a->pending_setup = a->pending_accept = 0;
	} else if (op == HCI_OP_LE_EVENT_MASK && n == 12) {
		return bt_hci_adapt_le_mask(a, cmd) ? n : 0;
	} else if (op == HCI_OP_SETUP_SCO || op == HCI_OP_ACCEPT_SCO) {
		return bt_hci_adapt_sco(a, cmd, op);
	}
	return 0;
}

/* A complete controller event ev[0, n) (H4 type byte first); true when it changed. */
static bool
bt_hci_adapt_event(struct bt_hci_adapt *a, uint8_t *ev, uint32_t n)
{
	if (n < 7 || ev[0] != 0x04 || n != 3u + ev[2]) {
		return false;
	}
	if (ev[1] == 0x0e && ev[6] == 0) {
		uint16_t op = (uint16_t)(ev[4] | ev[5] << 8);

		if (op == HCI_OP_LOCAL_COMMANDS && n == 3 + 0x44) {
			a->enhanced_sco = (ev[7 + 29] & 0x18) == 0x18;
		} else if (op == HCI_OP_LE_FEATURES && n == 15) {
			memcpy(a->le_features, ev + 7, 8);
			a->le_features_known = true;
		}
	}
	/* Command Status, or a Command Complete that refuses, for a rewritten synchronous command */
	uint32_t at = ev[1] == 0x0f ? 5 : ev[1] == 0x0e ? 4 : 0;
	if (at != 0 && ev[at + 1] == HCI_OP_ENH_SETUP_SCO >> 8) {
		if (ev[at] == (uint8_t)HCI_OP_ENH_SETUP_SCO && a->pending_setup != 0) {
			a->pending_setup--;
			ev[at] = (uint8_t)HCI_OP_SETUP_SCO;
			return true;
		}
		if (ev[at] == (uint8_t)HCI_OP_ENH_ACCEPT_SCO && a->pending_accept != 0) {
			a->pending_accept--;
			ev[at] = (uint8_t)HCI_OP_ACCEPT_SCO;
			return true;
		}
	}
	if (ev[1] == HCI_EV_SYNC_COMPLETE && n == 20) {
		static uint32_t said;

		if (said++ < 16) {
			bt_say("bt: voice link: status %#x, handle %#x, link type %u, air mode %u\n", ev[3],
			    (ev[4] | ev[5] << 8) & 0xfff, ev[12], ev[19]);
		}
	}
	return false;
}

/* bt_finish_wire_frame(), with the ring lock: the frame [start, start + n) of bt_ring */
static void
bt_hci_adapt_rx(uint32_t start, uint32_t n)
{
	uint8_t ev[3 + 0x44];

	if (n < 7 || n > sizeof(ev) || bt_ring[start % BT_RING] != 0x04) {
		return;
	}
	for (uint32_t i = 0; i < n; i++) {
		ev[i] = bt_ring[(start + i) % BT_RING];
	}
	if (bt_hci_adapt_event(&bt_hci_adapt, ev, n)) {
		for (uint32_t i = 0; i < n; i++) {
			bt_ring[(start + i) % BT_RING] = ev[i];
		}
	}
}

/*
 * bt_ios_put(), without the ring lock: the host's bytes p[0, n) to send, copied into out (4 + 255 bytes) when they
 * change. Returns the length to send from out, 0 to send p as it is. The copy comes first: a Skywalk buflet stays
 * writable by the process while the kernel reads it.
 */
static uint32_t
bt_hci_adapt_tx(const uint8_t *p, uint32_t n, uint8_t *out)
{
	uint16_t op;
	uint32_t length;

	if (n < 4 || p[0] != 0x01 || n != 4u + p[3]) {
		return 0;
	}
	op = (uint16_t)(p[1] | p[2] << 8);
	if (op != HCI_OP_RESET && op != HCI_OP_LE_EVENT_MASK && op != HCI_OP_SETUP_SCO && op != HCI_OP_ACCEPT_SCO) {
		return 0;
	}
	memcpy(out, p, n);
	lck_mtx_lock(bt_ring_lock);
	length = bt_hci_adapt_command(&bt_hci_adapt, out, n);
	lck_mtx_unlock(bt_ring_lock);
	if (length != 0 && op != HCI_OP_LE_EVENT_MASK) {
		static uint32_t said;

		if (said++ < 16) {
			bt_say("bt: voice link command %#06x sent as %#06x with the HCI data path\n", op,
			    out[1] | out[2] << 8);
		}
	}
	return length;
}
