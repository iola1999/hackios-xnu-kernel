/*
 * annibale_nfc_ce.inc - Minimal SN220U NCI 2.x silent-tap eSE card emulation engine,
 * panel screen-state worker thread, and graceful loader-return quiesce.
 *
 * Included by annibale_nfc.c to keep every file well under 1200 lines.
 *
 * NCI 2.x sequence (docs/analysis/2026-12-25-nfc-access-card-feasibility.md §5.1-5.2):
 *   1. CORE_RESET_CMD(0x00) -- ALWAYS Keep Config, NEVER 0x01; abort on 0xA4 / download mode
 *   2. CORE_INIT_CMD (20 01 02 00 00)
 *   3. RF_GET_LISTEN_MODE_ROUTING_CMD (21 02 00)
 *   4. Dynamic NFCEE_DISCOVER_CMD (22 00 00), skipping 0x01 (HCI) and 0x10 (T4T)
 *   5. NFCEE_MODE_SET_CMD (22 01 02 <ese_id> 01) waiting for BOTH 42 01 01 00 AND 62 01 01 00 + draining 61 0A
 *   6. RF_SET_LISTEN_MODE_ROUTING_CMD (0x3B + prefix-match empty AID 0x12)
 *   7. Listen-only RF_DISCOVER_CMD (21 03 07 03 80 01 81 01 82 01; zero Poll)
 *   8. CORE_SET_POWER_SUB_STATE_CMD (20 09 01 00 on / 20 09 01 03 off) driven asynchronously by panel hook
 */

#ifndef _ANNIBALE_NFC_CE_INC_
#define _ANNIBALE_NFC_CE_INC_

#define NFC_NCI_MT_SHIFT            5u
#define NFC_NCI_MT_DATA             0u
#define NFC_NCI_MT_CMD              1u
#define NFC_NCI_MT_RSP              2u
#define NFC_NCI_MT_NTF              3u
#define NFC_NCI_GID_MASK            0x0fu
#define NFC_NCI_OID_MASK            0x3fu

#define NFC_NCI_GID_CORE            0x00u
#define NFC_NCI_GID_RF              0x01u
#define NFC_NCI_GID_NFCEE           0x02u

#define NFC_NCI_OID_CORE_RESET      0x00u
#define NFC_NCI_OID_CORE_INIT       0x01u
#define NFC_NCI_OID_CORE_PWR_SUB    0x09u

#define NFC_NCI_OID_RF_SET_ROUTE    0x01u
#define NFC_NCI_OID_RF_GET_ROUTE    0x02u
#define NFC_NCI_OID_RF_DISCOVER     0x03u
#define NFC_NCI_OID_RF_DEACTIVATE   0x06u
#define NFC_NCI_OID_RF_NFCEE_ACT    0x09u
#define NFC_NCI_OID_RF_NFCEE_REQ    0x0au

#define NFC_NCI_OID_NFCEE_DISCOVER  0x00u
#define NFC_NCI_OID_NFCEE_MODE_SET  0x01u

#define NFC_NCI_RESET_KEEP_CFG      0x00u /* NEVER 0x01: preserves SN220U RF/PLL calibration & flash routing */
#define NFC_NCI_RESET_REASON_CMD    0x02u
#define NFC_NCI_RESET_REASON_CLK    0xa4u /* NXP INPUT_CLOCK_LOST */

#define NFC_NFCEE_ID_DH             0x00u
#define NFC_NFCEE_ID_HCI            0x01u
#define NFC_NFCEE_ID_T4T            0x10u

#define NFC_NFCEE_STATUS_ENABLED    0x00u
#define NFC_NFCEE_STATUS_DISABLED   0x01u
#define NFC_NFCEE_STATUS_UNRECOV    0x02u

#define NFC_TECH_MASK_LISTEN_A      (1u << 0)
#define NFC_TECH_MASK_LISTEN_B      (1u << 1)
#define NFC_TECH_MASK_LISTEN_F      (1u << 2)
#define NFC_TECH_MASK_ISO_DEP       (1u << 3)

#define NFC_CE_STEP_TIMEOUT_MS      1000u
#define NFC_CE_DRAIN_MAX_PKTS       16u

static uint32_t nfc_worker_event;
static uint32_t nfc_worker_stopped;
static bool nfc_worker_started;
static bool nfc_worker_running;
static bool nfc_worker_busy;
static bool nfc_worker_stop;
static uint32_t nfc_panel_target = ANNIBALE_NFC_SCREEN_ON_UNLOCKED;
static uint32_t nfc_panel_dirty;

static inline uint8_t
nfc_nci_mt(const uint8_t *pkt)
{
	return (uint8_t)((pkt[0] >> NFC_NCI_MT_SHIFT) & 0x7u);
}

static inline uint8_t
nfc_nci_gid(const uint8_t *pkt)
{
	return (uint8_t)(pkt[0] & NFC_NCI_GID_MASK);
}

static inline uint8_t
nfc_nci_oid(const uint8_t *pkt)
{
	return (uint8_t)(pkt[1] & NFC_NCI_OID_MASK);
}

static bool
nfc_pkt_is_ctrl(const uint8_t *pkt, size_t len, uint8_t mt, uint8_t gid, uint8_t oid)
{
	return len >= ANNIBALE_NFC_NCI_HDR_LEN &&
	    nfc_nci_mt(pkt) == mt &&
	    nfc_nci_gid(pkt) == gid &&
	    nfc_nci_oid(pkt) == oid;
}

/*
 * Check a received control-plane frame for NXP download mode or fatal CORE_RESET_NTF (0xA4).
 * Returns 0 if safe to process, EPROTO on download mode, EIO on 0xA4 clock loss.
 */
static int
nfc_check_fatal_frame_locked(const uint8_t *pkt, size_t len, bool allow_reset_ntf)
{
	if (len < ANNIBALE_NFC_NCI_HDR_LEN) {
		nfc_info.state = ANNIBALE_NFC_STATE_FAULT;
		return EPROTO;
	}
	uint8_t mt = nfc_nci_mt(pkt);
	if (mt == NFC_NCI_MT_DATA) {
		/* Download-mode frames start with 0x00 (MT == 0) when expecting NCI control traffic. */
		printf("annibale-nfc: unexpected MT=0/download-mode frame (%02x %02x %02x)\n",
		    pkt[0], pkt[1], pkt[2]);
		nfc_info.state = ANNIBALE_NFC_STATE_FAULT;
		return EPROTO;
	}
	if (nfc_pkt_is_ctrl(pkt, len, NFC_NCI_MT_NTF, NFC_NCI_GID_CORE, NFC_NCI_OID_CORE_RESET)) {
		uint8_t reason = len >= 4u ? pkt[3] : 0u;
		if (reason == NFC_NCI_RESET_REASON_CLK) {
			nfc_info.ce_clock_lost_count++;
			nfc_info.state = ANNIBALE_NFC_STATE_FAULT;
			printf("annibale-nfc: CORE_RESET_NTF 0xA4 INPUT_CLOCK_LOST (count=%u)\n",
			    nfc_info.ce_clock_lost_count);
			return EIO;
		}
		if (!allow_reset_ntf) {
			printf("annibale-nfc: unexpected CORE_RESET_NTF reason=%#04x\n", reason);
			nfc_info.state = ANNIBALE_NFC_STATE_FAULT;
			return EIO;
		}
	}
	return 0;
}

static void
nfc_parse_discovery_req_ntf(const uint8_t *pkt, size_t len, uint8_t ese_id, uint32_t *tech_mask)
{
	if (len < 4u) {
		return;
	}
	uint8_t count = pkt[3];
	size_t off = 4u;
	for (uint8_t i = 0; i < count && off + 2u <= len; i++) {
		uint8_t type = pkt[off];
		uint8_t elen = pkt[off + 1u];
		off += 2u;
		if (off + elen > len) {
			break;
		}
		if (elen >= 3u && pkt[off] == ese_id) {
			uint8_t mode = pkt[off + 1u];
			uint8_t proto = pkt[off + 2u];
			uint32_t bit = 0;
			if (mode == 0x80u) {
				bit |= NFC_TECH_MASK_LISTEN_A;
			} else if (mode == 0x81u) {
				bit |= NFC_TECH_MASK_LISTEN_B;
			} else if (mode == 0x82u) {
				bit |= NFC_TECH_MASK_LISTEN_F;
			}
			if (proto == 0x04u) {
				bit |= NFC_TECH_MASK_ISO_DEP;
			}
			if (type == 0x00u) {
				*tech_mask |= bit;
			} else if (type == 0x01u) {
				*tech_mask &= ~bit;
			}
		}
		off += elen;
	}
}

/* Drain pending NTFs while IRQ is high (bounded), checking for 0xA4 clock-lost and optional 61 0A. */
static int
nfc_drain_pending_ntfs_locked(uint8_t ese_id, uint32_t *tech_mask, bool allow_reset_ntf, uint32_t max_pkts)
{
	uint8_t rx[ANNIBALE_NFC_NCI_MAX_PACKET];
	size_t rlen = 0;

	for (uint32_t i = 0; i < max_pkts && nfc_irq_high(); i++) {
		int err = nfc_i2c_read_packet_locked(rx, sizeof(rx), &rlen, 0, true, false);
		if (err == EAGAIN) {
			break;
		}
		if (err != 0) {
			return err;
		}
		err = nfc_check_fatal_frame_locked(rx, rlen, allow_reset_ntf);
		if (err != 0) {
			return err;
		}
		if (tech_mask != NULL &&
		    nfc_pkt_is_ctrl(rx, rlen, NFC_NCI_MT_NTF, NFC_NCI_GID_RF, NFC_NCI_OID_RF_NFCEE_REQ)) {
			nfc_parse_discovery_req_ntf(rx, rlen, ese_id, tech_mask);
		}
	}
	return 0;
}

/* Send an NCI command and wait for its matching RSP (draining intervening benign NTFs). */
static int
nfc_nci_cmd_rsp_locked(const uint8_t *cmd, size_t cmd_len, uint8_t *rsp, size_t rsp_cap, size_t *rsp_len_out,
    uint32_t timeout_ms, uint32_t post_tx_ms, uint8_t ese_id, uint32_t *tech_mask)
{
	int err = nfc_i2c_write_packet_locked(cmd, cmd_len);
	if (err != 0) {
		return err;
	}
	if (post_tx_ms > 0) {
		nfc_sleep_ms(post_tx_ms);
	}
	uint8_t want_gid = nfc_nci_gid(cmd);
	uint8_t want_oid = nfc_nci_oid(cmd);
	bool allow_reset_ntf = (want_gid == NFC_NCI_GID_CORE && want_oid == NFC_NCI_OID_CORE_RESET);

	for (uint32_t tries = 0; tries < NFC_CE_DRAIN_MAX_PKTS; tries++) {
		size_t rlen = 0;
		err = nfc_i2c_read_packet_locked(rsp, rsp_cap, &rlen, timeout_ms, false, false);
		if (err != 0) {
			return err;
		}
		err = nfc_check_fatal_frame_locked(rsp, rlen, allow_reset_ntf);
		if (err != 0) {
			return err;
		}
		if (nfc_pkt_is_ctrl(rsp, rlen, NFC_NCI_MT_RSP, want_gid, want_oid)) {
			if (rsp_len_out != NULL) {
				*rsp_len_out = rlen;
			}
			return 0;
		}
		if (tech_mask != NULL &&
		    nfc_pkt_is_ctrl(rsp, rlen, NFC_NCI_MT_NTF, NFC_NCI_GID_RF, NFC_NCI_OID_RF_NFCEE_REQ)) {
			nfc_parse_discovery_req_ntf(rsp, rlen, ese_id, tech_mask);
		}
	}
	return EPROTO;
}

/* VEN high(10ms) -> low(20ms) -> high(10ms) with readback verification and spontaneous 60 00 drain. */
static int
nfc_hw_reset_locked(void)
{
	uint32_t egpio = nfc_read_egpio_mask();
	if (egpio != 0) {
		nfc_note_egpio_fault_locked();
		return EACCES;
	}

	nfc_info.generation++;
	wakeup(&nfc_rx_wait_chan);
	nfc_info.ce_screen_state = ANNIBALE_NFC_SCREEN_UNKNOWN;

	annibale_busy(ANNIBALE_BUSY_NFC, true);
	int err = nfc_ven_set_locked(true);
	if (err == 0) {
		err = nfc_ven_set_locked(false);
	}
	if (err == 0) {
		err = nfc_ven_set_locked(true);
	}
	annibale_busy(ANNIBALE_BUSY_NFC, false);
	if (err != 0) {
		return err;
	}

	/* Drain any spontaneous CORE_RESET_NTF (60 00) while checking for 0xA4 / download mode. */
	err = nfc_drain_pending_ntfs_locked(0, NULL, true, 4u);
	if (err != 0) {
		return err;
	}
	nfc_info.state = ANNIBALE_NFC_STATE_READY;
	nfc_info.last_errno = 0;
	return 0;
}

static int
nfc_ce_send_power_sub_state_locked(uint32_t screen_state)
{
	uint8_t cmd[4] = { 0x20u, 0x09u, 0x01u, (uint8_t)(screen_state & 0xffu) };
	uint8_t rsp[ANNIBALE_NFC_NCI_MAX_PACKET];
	size_t rlen = 0;

	int err = nfc_nci_cmd_rsp_locked(cmd, sizeof(cmd), rsp, sizeof(rsp), &rlen,
	    NFC_CE_STEP_TIMEOUT_MS, 0, 0, NULL);
	if (err != 0) {
		nfc_info.ce_errors++;
		return err;
	}
	if (rlen < 4u || rsp[3] != 0x00u) {
		nfc_info.ce_errors++;
		printf("annibale-nfc: CORE_SET_POWER_SUB_STATE(%#04x) failed status=%#04x\n",
		    screen_state, rlen >= 4u ? rsp[3] : 0xffu);
		return EIO;
	}
	nfc_info.ce_screen_state = screen_state;
	nfc_info.ce_power_updates++;
	return 0;
}

static bool
nfc_ese_id_is_preferred(uint8_t id)
{
	return id == 0xc0u || id == 0x82u || id == 0x86u;
}

/* Full §5.1 NCI 2.x silent-tap eSE initialization sequence. Caller holds nfc_lock. */
static int
nfc_ce_start_locked(struct annibale_nfc_ce_cfg *cfg)
{
	if (cfg == NULL || cfg->flags != 0 || cfg->reserved != 0) {
		return EINVAL;
	}
	if (cfg->ese_id != 0 &&
	    (cfg->ese_id == NFC_NFCEE_ID_HCI || cfg->ese_id == NFC_NFCEE_ID_T4T || cfg->ese_id > 0xfeu)) {
		return EINVAL;
	}
	uint8_t power_state = (cfg->power_state == 0) ? (uint8_t)ANNIBALE_NFC_DEFAULT_POWER_STATE : (uint8_t)cfg->power_state;
	if (cfg->power_state > 0x3fu) {
		return EINVAL;
	}

	int err = nfc_hw_reset_locked();
	if (err != 0) {
		return err;
	}

	uint8_t rx[ANNIBALE_NFC_NCI_MAX_PACKET];
	size_t rlen = 0;

	/* 1. CORE_RESET_CMD(0x00) -- Keep Config ONLY, never 0x01. */
	static const uint8_t cmd_reset[4] = { 0x20u, 0x00u, 0x01u, NFC_NCI_RESET_KEEP_CFG };
	err = nfc_nci_cmd_rsp_locked(cmd_reset, sizeof(cmd_reset), rx, sizeof(rx), &rlen,
	    NFC_CE_STEP_TIMEOUT_MS, 10u, 0, NULL);
	if (err != 0 || rlen < 4u || rx[3] != 0x00u) {
		printf("annibale-nfc: CORE_RESET failed err=%d len=%zu status=%#04x\n",
		    err, rlen, rlen >= 4u ? rx[3] : 0xffu);
		nfc_info.ce_errors++;
		return err != 0 ? err : EIO;
	}

	/* Expect CORE_RESET_NTF (60 00 <len> 02 <cfg_status> <nci_ver> <mfr_id> <mfr_len> ...). */
	err = nfc_i2c_read_packet_locked(rx, sizeof(rx), &rlen, NFC_CE_STEP_TIMEOUT_MS, false, false);
	if (err != 0) {
		nfc_info.ce_errors++;
		return err;
	}
	err = nfc_check_fatal_frame_locked(rx, rlen, true);
	if (err != 0) {
		nfc_info.ce_errors++;
		return err;
	}
	if (!nfc_pkt_is_ctrl(rx, rlen, NFC_NCI_MT_NTF, NFC_NCI_GID_CORE, NFC_NCI_OID_CORE_RESET) ||
	    rlen < 8u || rx[3] != NFC_NCI_RESET_REASON_CMD || (rx[5] & 0xf0u) != 0x20u ||
	    5u + (size_t)rx[7] > (size_t)rx[2]) {
		printf("annibale-nfc: bad CORE_RESET_NTF len=%zu rsn=%#04x ver=%#04x\n",
		    rlen, rlen >= 4u ? rx[3] : 0u, rlen >= 6u ? rx[5] : 0u);
		nfc_info.ce_errors++;
		nfc_info.state = ANNIBALE_NFC_STATE_FAULT;
		return EPROTO;
	}
	printf("annibale-nfc: SN220U NCI ver=%#04x cfg_stat=%u mfr=%#04x mfr_len=%u\n",
	    rx[5], rx[4], rx[6], rx[7]);

	/* 2. CORE_INIT_CMD (20 01 02 00 00). */
	static const uint8_t cmd_init[5] = { 0x20u, 0x01u, 0x02u, 0x00u, 0x00u };
	err = nfc_nci_cmd_rsp_locked(cmd_init, sizeof(cmd_init), rx, sizeof(rx), &rlen,
	    NFC_CE_STEP_TIMEOUT_MS, 0, 0, NULL);
	if (err != 0 || rlen < 4u || rx[3] != 0x00u) {
		printf("annibale-nfc: CORE_INIT failed err=%d len=%zu status=%#04x\n",
		    err, rlen, rlen >= 4u ? rx[3] : 0xffu);
		nfc_info.ce_errors++;
		return err != 0 ? err : EIO;
	}

	/* 3. RF_GET_LISTEN_MODE_ROUTING_CMD (21 02 00) -> 41 02 01 00 + 61 02 NTF(s). */
	static const uint8_t cmd_get_route[3] = { 0x21u, 0x02u, 0x00u };
	err = nfc_nci_cmd_rsp_locked(cmd_get_route, sizeof(cmd_get_route), rx, sizeof(rx), &rlen,
	    NFC_CE_STEP_TIMEOUT_MS, 0, 0, NULL);
	if (err != 0 || rlen < 4u || rx[3] != 0x00u) {
		printf("annibale-nfc: RF_GET_LISTEN_MODE_ROUTING failed err=%d len=%zu status=%#04x\n",
		    err, rlen, rlen >= 4u ? rx[3] : 0xffu);
		nfc_info.ce_errors++;
		return err != 0 ? err : EIO;
	}
	uint32_t nv_entries = 0;
	for (uint32_t frag = 0; frag < NFC_CE_DRAIN_MAX_PKTS; frag++) {
		err = nfc_i2c_read_packet_locked(rx, sizeof(rx), &rlen, NFC_CE_STEP_TIMEOUT_MS, false, false);
		if (err != 0) {
			nfc_info.ce_errors++;
			return err;
		}
		err = nfc_check_fatal_frame_locked(rx, rlen, false);
		if (err != 0) {
			nfc_info.ce_errors++;
			return err;
		}
		if (!nfc_pkt_is_ctrl(rx, rlen, NFC_NCI_MT_NTF, NFC_NCI_GID_RF, NFC_NCI_OID_RF_GET_ROUTE)) {
			continue;
		}
		if (rlen < 5u) {
			nfc_info.ce_errors++;
			return EPROTO;
		}
		nv_entries += rx[4];
		if (rx[3] == 0x00u) {
			break; /* More == 0 */
		}
	}
	nfc_info.ce_routing_entries = nv_entries;

	/* 4. Dynamic NFCEE_DISCOVER_CMD (22 00 00) -> 42 00 02 00 <num> + <num> x 62 00. */
	static const uint8_t cmd_nfcee_disc[3] = { 0x22u, 0x00u, 0x00u };
	err = nfc_nci_cmd_rsp_locked(cmd_nfcee_disc, sizeof(cmd_nfcee_disc), rx, sizeof(rx), &rlen,
	    NFC_CE_STEP_TIMEOUT_MS, 0, 0, NULL);
	if (err != 0 || rlen < 5u || rx[3] != 0x00u) {
		printf("annibale-nfc: NFCEE_DISCOVER failed err=%d len=%zu status=%#04x\n",
		    err, rlen, rlen >= 4u ? rx[3] : 0xffu);
		nfc_info.ce_errors++;
		return err != 0 ? err : EIO;
	}
	uint8_t num_nfcee = rx[4];
	nfc_info.ce_nfcee_count = num_nfcee;

	uint8_t chosen_id = 0;
	uint8_t chosen_status = NFC_NFCEE_STATUS_UNRECOV;
	uint32_t seen_nfcee = 0;
	for (uint32_t guard = 0; seen_nfcee < num_nfcee && guard < NFC_CE_DRAIN_MAX_PKTS; guard++) {
		err = nfc_i2c_read_packet_locked(rx, sizeof(rx), &rlen, NFC_CE_STEP_TIMEOUT_MS, false, false);
		if (err != 0) {
			nfc_info.ce_errors++;
			return err;
		}
		err = nfc_check_fatal_frame_locked(rx, rlen, false);
		if (err != 0) {
			nfc_info.ce_errors++;
			return err;
		}
		if (!nfc_pkt_is_ctrl(rx, rlen, NFC_NCI_MT_NTF, NFC_NCI_GID_NFCEE, NFC_NCI_OID_NFCEE_DISCOVER) ||
		    rlen < 6u) {
			continue;
		}
		seen_nfcee++;
		uint8_t id = rx[3];
		uint8_t st = rx[4];
		uint8_t nproto = rx[5];
		printf("annibale-nfc: nfcee id=%#04x status=%u nproto=%u\n", id, st, nproto);

		if (cfg->ese_id != 0) {
			if (id == (uint8_t)cfg->ese_id && st != NFC_NFCEE_STATUS_UNRECOV) {
				chosen_id = id;
				chosen_status = st;
			}
			continue;
		}
		if (id == NFC_NFCEE_ID_DH || id == NFC_NFCEE_ID_HCI || id == NFC_NFCEE_ID_T4T ||
		    st == NFC_NFCEE_STATUS_UNRECOV) {
			continue;
		}
		if (chosen_id == 0 || (!nfc_ese_id_is_preferred(chosen_id) && nfc_ese_id_is_preferred(id))) {
			chosen_id = id;
			chosen_status = st;
		}
	}
	if (chosen_id == 0) {
		printf("annibale-nfc: no usable eSE NFCEE found (num_nfcee=%u)\n", num_nfcee);
		nfc_info.ce_errors++;
		return ENODEV;
	}

	/* 5. NFCEE_MODE_SET_CMD (22 01 02 <ese_id> 01), wait for BOTH 42 01 01 00 AND 62 01 01 00 + drain 61 0A. */
	uint32_t tech_mask = 0;
	if (chosen_status != NFC_NFCEE_STATUS_ENABLED) {
		uint8_t cmd_mode[5] = { 0x22u, 0x01u, 0x02u, chosen_id, 0x01u };
		err = nfc_i2c_write_packet_locked(cmd_mode, sizeof(cmd_mode));
		if (err != 0) {
			nfc_info.ce_errors++;
			return err;
		}
		bool got_rsp = false, got_ntf = false;
		for (uint32_t tries = 0; (!got_rsp || !got_ntf) && tries < NFC_CE_DRAIN_MAX_PKTS; tries++) {
			err = nfc_i2c_read_packet_locked(rx, sizeof(rx), &rlen, NFC_CE_STEP_TIMEOUT_MS, false, false);
			if (err != 0) {
				nfc_info.ce_errors++;
				return err;
			}
			err = nfc_check_fatal_frame_locked(rx, rlen, false);
			if (err != 0) {
				nfc_info.ce_errors++;
				return err;
			}
			if (nfc_pkt_is_ctrl(rx, rlen, NFC_NCI_MT_RSP, NFC_NCI_GID_NFCEE, NFC_NCI_OID_NFCEE_MODE_SET)) {
				if (rlen < 4u || rx[3] != 0x00u) {
					printf("annibale-nfc: NFCEE_MODE_SET(%#04x) RSP status=%#04x\n",
					    chosen_id, rlen >= 4u ? rx[3] : 0xffu);
					nfc_info.ce_errors++;
					return EIO;
				}
				got_rsp = true;
			} else if (nfc_pkt_is_ctrl(rx, rlen, NFC_NCI_MT_NTF, NFC_NCI_GID_NFCEE, NFC_NCI_OID_NFCEE_MODE_SET)) {
				if (rlen < 4u || rx[3] != 0x00u) {
					printf("annibale-nfc: NFCEE_MODE_SET(%#04x) NTF status=%#04x\n",
					    chosen_id, rlen >= 4u ? rx[3] : 0xffu);
					nfc_info.ce_errors++;
					return EIO;
				}
				got_ntf = true;
			} else if (nfc_pkt_is_ctrl(rx, rlen, NFC_NCI_MT_NTF, NFC_NCI_GID_RF, NFC_NCI_OID_RF_NFCEE_REQ)) {
				nfc_parse_discovery_req_ntf(rx, rlen, chosen_id, &tech_mask);
			}
		}
		if (!got_rsp || !got_ntf) {
			nfc_info.ce_errors++;
			return ETIMEDOUT;
		}
		/* Allow a brief window for SN220U to assert trailing RF_NFCEE_DISCOVERY_REQ_NTF (61 0A). */
		if (tech_mask == 0 && !nfc_irq_high()) {
			nfc_sleep_ms(20u);
		}
	}
	err = nfc_drain_pending_ntfs_locked(chosen_id, &tech_mask, false, NFC_CE_DRAIN_MAX_PKTS);
	if (err != 0) {
		nfc_info.ce_errors++;
		return err;
	}

	/*
	 * 6. RF_SET_LISTEN_MODE_ROUTING_CMD in strict NCI 2.0 / SN220U precedence order:
	 *    AID (0x12 prefix empty fallback) -> PROTO (ISO-DEP 0x04) -> TECH (A/B/F), power 0x3B.
	 *    SN220U rejects TECH-before-AID/PROTO with 41 01 01 03 (STATUS_FAILED).
	 */
	uint8_t route_cmd[32];
	uint8_t nentries = 0;
	size_t roff = 5u;
	uint32_t use_mask = (tech_mask != 0) ? tech_mask :
	    (NFC_TECH_MASK_LISTEN_A | NFC_TECH_MASK_LISTEN_B | NFC_TECH_MASK_LISTEN_F | NFC_TECH_MASK_ISO_DEP);

	/* 1) Prefix-match empty AID fallback: tag 0x12 (AID 0x02 | LONG_SELECT 0x10), len 2, route, pwr. */
	route_cmd[roff++] = 0x12u; route_cmd[roff++] = 0x02u;
	route_cmd[roff++] = chosen_id; route_cmd[roff++] = power_state;
	nentries++;

	/* 2) Protocol ISO-DEP (0x04). */
	if (use_mask & NFC_TECH_MASK_ISO_DEP) {
		route_cmd[roff++] = 0x01u; route_cmd[roff++] = 0x03u;
		route_cmd[roff++] = chosen_id; route_cmd[roff++] = power_state; route_cmd[roff++] = 0x04u;
		nentries++;
	}

	/* 3) Technologies A (0x00), B (0x01), F (0x02). */
	if (use_mask & NFC_TECH_MASK_LISTEN_A) {
		route_cmd[roff++] = 0x00u; route_cmd[roff++] = 0x03u;
		route_cmd[roff++] = chosen_id; route_cmd[roff++] = power_state; route_cmd[roff++] = 0x00u;
		nentries++;
	}
	if (use_mask & NFC_TECH_MASK_LISTEN_B) {
		route_cmd[roff++] = 0x00u; route_cmd[roff++] = 0x03u;
		route_cmd[roff++] = chosen_id; route_cmd[roff++] = power_state; route_cmd[roff++] = 0x01u;
		nentries++;
	}
	if (use_mask & NFC_TECH_MASK_LISTEN_F) {
		route_cmd[roff++] = 0x00u; route_cmd[roff++] = 0x03u;
		route_cmd[roff++] = chosen_id; route_cmd[roff++] = power_state; route_cmd[roff++] = 0x02u;
		nentries++;
	}

	route_cmd[0] = 0x21u;
	route_cmd[1] = 0x01u;
	route_cmd[2] = (uint8_t)(roff - 3u);
	route_cmd[3] = 0x00u; /* More = 0 */
	route_cmd[4] = nentries;

	err = nfc_nci_cmd_rsp_locked(route_cmd, roff, rx, sizeof(rx), &rlen,
	    NFC_CE_STEP_TIMEOUT_MS, 0, chosen_id, NULL);
	if (err != 0 || rlen < 4u || rx[3] != 0x00u) {
		printf("annibale-nfc: RF_SET_LISTEN_MODE_ROUTING failed err=%d len=%zu status=%#04x\n",
		    err, rlen, rlen >= 4u ? rx[3] : 0xffu);
		nfc_info.ce_errors++;
		return err != 0 ? err : EIO;
	}
	nfc_info.ce_routing_entries = nentries;

	/* 7. Listen-only RF_DISCOVER_CMD (Listen A 0x80, B 0x81, F 0x82; ZERO Poll). */
	static const uint8_t cmd_discover[10] = {
		0x21u, 0x03u, 0x07u, 0x03u, 0x80u, 0x01u, 0x81u, 0x01u, 0x82u, 0x01u
	};
	err = nfc_nci_cmd_rsp_locked(cmd_discover, sizeof(cmd_discover), rx, sizeof(rx), &rlen,
	    NFC_CE_STEP_TIMEOUT_MS, 0, chosen_id, NULL);
	if (err != 0 || rlen < 4u || rx[3] != 0x00u) {
		printf("annibale-nfc: RF_DISCOVER failed err=%d len=%zu status=%#04x\n",
		    err, rlen, rlen >= 4u ? rx[3] : 0xffu);
		nfc_info.ce_errors++;
		return err != 0 ? err : EIO;
	}

	/* 8. Sync initial power sub-state to current panel state. */
	uint32_t init_screen = annibale_panel_is_off() ?
	    ANNIBALE_NFC_SCREEN_OFF_LOCKED : ANNIBALE_NFC_SCREEN_ON_UNLOCKED;
	os_atomic_store(&nfc_panel_target, init_screen, release);
	os_atomic_store(&nfc_panel_dirty, 0u, seq_cst);
	err = nfc_ce_send_power_sub_state_locked(init_screen);
	if (err != 0) {
		return err;
	}

	nfc_info.ce_ese_id = chosen_id;
	nfc_info.state = ANNIBALE_NFC_STATE_CE_ACTIVE;
	nfc_info.last_errno = 0;
	cfg->ese_id = chosen_id;
	cfg->power_state = power_state;
	printf("annibale-nfc: silent CE active (ese=%#04x pwr=%#04x entries=%u screen=%u)\n",
	    chosen_id, power_state, nentries, init_screen);
	return 0;
}

static int
nfc_ce_stop_locked(void)
{
	if (nfc_info.state != ANNIBALE_NFC_STATE_CE_ACTIVE) {
		return 0;
	}
	if (nfc_info.owner != ANNIBALE_NFC_OWNER_AP || nfc_info.egpio_blocked_mask != 0 || nfc_info.se0_clk_seen_on != 0) {
		nfc_info.state = ANNIBALE_NFC_STATE_OFF;
		nfc_info.ce_screen_state = ANNIBALE_NFC_SCREEN_UNKNOWN;
		return 0;
	}

	static const uint8_t cmd_deact[4] = { 0x21u, 0x06u, 0x01u, 0x00u };
	uint8_t rx[ANNIBALE_NFC_NCI_MAX_PACKET];
	size_t rlen = 0;
	int err = nfc_nci_cmd_rsp_locked(cmd_deact, sizeof(cmd_deact), rx, sizeof(rx), &rlen,
	    NFC_CE_STEP_TIMEOUT_MS, 0, 0, NULL);
	if (err == 0) {
		(void)nfc_drain_pending_ntfs_locked(0, NULL, false, 4u);
		nfc_info.state = ANNIBALE_NFC_STATE_READY;
		nfc_info.ce_screen_state = ANNIBALE_NFC_SCREEN_UNKNOWN;
	}
	return err;
}

/* Single service iteration for async NFC worker thread. Caller holds nfc_lock. */
static void
nfc_worker_service_once_locked(void)
{
	if (nfc_user_open || nfc_stopping || nfc_info.state != ANNIBALE_NFC_STATE_CE_ACTIVE ||
	    nfc_info.owner != ANNIBALE_NFC_OWNER_AP) {
		return;
	}
	if (os_atomic_xchg(&nfc_panel_dirty, 0u, seq_cst) == 0u) {
		return;
	}
	uint32_t target = os_atomic_load(&nfc_panel_target, acquire);
	nfc_worker_busy = true;

	/* While awake, drain pending RF_NFCEE_ACTION_NTF (61 09) notifications before/after updating state. */
	if (target == ANNIBALE_NFC_SCREEN_ON_UNLOCKED) {
		if (nfc_drain_pending_ntfs_locked(0, NULL, false, NFC_CE_DRAIN_MAX_PKTS) != 0) {
			nfc_info.ce_errors++;
			goto done;
		}
	}
	if (target != nfc_info.ce_screen_state) {
		if (nfc_ce_send_power_sub_state_locked(target) != 0) {
			goto done;
		}
	}
	if (target == ANNIBALE_NFC_SCREEN_ON_UNLOCKED) {
		if (nfc_drain_pending_ntfs_locked(0, NULL, false, NFC_CE_DRAIN_MAX_PKTS) != 0) {
			nfc_info.ce_errors++;
		}
	}
done:
	nfc_worker_busy = false;
	wakeup(&nfc_worker_busy);
}

static void
nfc_worker_thread(__unused void *param, __unused wait_result_t wr)
{
	lck_mtx_lock(&nfc_lock);
	nfc_worker_running = true;
	while (!nfc_worker_stop) {
		if (!nfc_user_open && nfc_info.state == ANNIBALE_NFC_STATE_CE_ACTIVE &&
		    os_atomic_load(&nfc_panel_dirty, seq_cst) != 0u) {
			nfc_worker_service_once_locked();
			continue;
		}
		/*
		 * Register on waitq before re-checking dirty/stop (same ordering as annibale_rest.c)
		 * so a lockless annibale_nfc_panel() wakeup can never be lost, with zero idle timers.
		 */
		assert_wait((event_t)&nfc_worker_event, THREAD_UNINT);
		if (nfc_worker_stop ||
		    (!nfc_user_open && nfc_info.state == ANNIBALE_NFC_STATE_CE_ACTIVE &&
		     os_atomic_load(&nfc_panel_dirty, seq_cst) != 0u)) {
			clear_wait(current_thread(), THREAD_AWAKENED);
			continue;
		}
		lck_mtx_unlock(&nfc_lock);
		thread_block(THREAD_CONTINUE_NULL);
		lck_mtx_lock(&nfc_lock);
	}
	nfc_worker_running = false;
	wakeup(&nfc_worker_stopped);
	lck_mtx_unlock(&nfc_lock);
	thread_terminate(current_thread());
}

static void
nfc_worker_ensure_started_locked(void)
{
	if (nfc_worker_started) {
		return;
	}
	thread_t th = THREAD_NULL;
	if (kernel_thread_start(nfc_worker_thread, NULL, &th) == KERN_SUCCESS) {
		thread_set_thread_name(th, "annibale-nfc");
		thread_deallocate(th);
		nfc_worker_started = true;
	}
}

/* Preserve Switched-Off CE before leaving XNU (graceful loader_return / stop path). */
static void
nfc_preserve_switched_off_ce_locked(void)
{
	if (nfc_info.owner != ANNIBALE_NFC_OWNER_AP || nfc_info.egpio_blocked_mask != 0 ||
	    nfc_info.se0_clk_seen_on != 0) {
		return;
	}
	if (nfc_info.state != ANNIBALE_NFC_STATE_CE_ACTIVE && nfc_info.state != ANNIBALE_NFC_STATE_READY) {
		return;
	}
	static const uint8_t cmd_deact[4] = { 0x21u, 0x06u, 0x01u, 0x00u };
	static const uint8_t cmd_disc[10] = {
		0x21u, 0x03u, 0x07u, 0x03u, 0x80u, 0x01u, 0x81u, 0x01u, 0x82u, 0x01u
	};
	static const uint8_t cmd_reset[4] = { 0x20u, 0x00u, 0x01u, NFC_NCI_RESET_KEEP_CFG };
	uint8_t rx[ANNIBALE_NFC_NCI_MAX_PACKET];
	size_t rlen = 0;

	(void)nfc_nci_cmd_rsp_locked(cmd_deact, sizeof(cmd_deact), rx, sizeof(rx), &rlen, 200u, 0, 0, NULL);
	int err = nfc_nci_cmd_rsp_locked(cmd_disc, sizeof(cmd_disc), rx, sizeof(rx), &rlen, 200u, 0, 0, NULL);
	if (err != 0 || rlen < 4u || rx[3] != 0x00u) {
		(void)nfc_i2c_write_packet_locked(cmd_reset, sizeof(cmd_reset));
	}
}

#endif /* _ANNIBALE_NFC_CE_INC_ */
