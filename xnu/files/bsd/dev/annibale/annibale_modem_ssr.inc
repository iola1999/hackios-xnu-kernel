#ifndef _ANNIBALE_MODEM_SSR_INC_
#define _ANNIBALE_MODEM_SSR_INC_

/*
 * MPSS handover and crash handling, in the order of Linux remoteproc (remoteproc_core.c: rproc_crash_handler_work,
 * rproc_trigger_recovery, rproc_stop with crashed=true) and of qcom_q6v5_pas.c for the SM8750 MPSS
 * (sm8750_mpss_resource: proxy power domains cx and mss, decrypt_shutdown, smem_host_id 1). Recovery is on, as
 * remoteproc's default, and bounded per boot.
 *
 * The proxy votes are those of annibale_modem_proxy.inc.
 *
 * Included by bsd/dev/annibale/annibale_modem.c; runs on the modem worker thread.
 */

#define MPSS_SSR_MAX_RESTARTS           3u      /* per boot */
#define MPSS_PAS_SHUTDOWN_TRIES         50u     /* qcom_pas_shutdown_poll_decrypt() */
#define MPSS_PAS_SHUTDOWN_RETRY_MS      100u    /* QCOM_PAS_DECRYPT_SHUTDOWN_DELAY_MS */
#define MPSS_SMEM_HWLOCK_OWNER          (SMEM_HOST_MPSS + 1u)   /* smem.c SMEM_HOST_ID_TO_HWSPINLOCK_ID() */
#define MPSS_QRTR_VERSION               1u
#define MPSS_QRTR_TYPE_BYE              3u
#define MPSS_QRTR_CONTROL_PORT          0xfffffffeu
#define MPSS_QRTR_OUR_NODE              1u
#define MPSS_QRTR_CONTROL_SIZE          20u     /* struct qrtr_ctrl_pkt: command and four words */

static uint32_t mpss_crash_count, mpss_restart_count;

/* qrtr_endpoint_unregister() (net/qrtr/af_qrtr.c): when a node's link goes, the router's own control port hears a BYE
 * from that node, and every lookup is told that the node's services are gone. */
static void
mpss_qrtr_said_bye(void)
{
	const uint32_t bye[8u + MPSS_QRTR_CONTROL_SIZE / 4u] = {
		MPSS_QRTR_VERSION, MPSS_QRTR_TYPE_BYE, QRTR_NODE_MPSS, MPSS_QRTR_CONTROL_PORT,
		0u, MPSS_QRTR_CONTROL_SIZE, MPSS_QRTR_OUR_NODE, MPSS_QRTR_CONTROL_PORT,
		MPSS_QRTR_TYPE_BYE,
	};

	annibale_qrtr_input(bye, sizeof(bye));
}

/* What the kernel's QMI clients and the rmtfs server knew of the stopped MPSS; a restarted one opens and asks again. */
static void
modem_ssr_forget_clients(void)
{
	lck_mtx_lock(&modem_lock);
	if (modem_nas_trace_enabled()) {
		modem_nas_trace_ssr();
	}
	modem_wds_diag_cancel("mpss-ssr");
	modem_wds_diag_dms_mode(false);
	modem_uim_config_txn = 0;
	modem_pin_invalidate(true);
	modem_uim_status_txn = 0;
	modem_uim_events_reset();
	nas_serving_txn = 0;
	modem_voice_call_id = -1;
	modem_wms_forget_endpoint();
	for (unsigned i = 0; i < SLOT_COUNT; i++) {
		qmi_slots[i].queried = false;
	}
	loc_rev_done = loc_reg_sent = loc_reg_ok = loc_min_retried = loc_probe_started = loc_probe_stopped = false;
	dms_retry_count = 0;
	dms_retry_at_tick = 0;
	dms_pending_txn = 0;
	uim_requeried_online = false;
	modem_wds_route_clear();
	wds_pkt_handle = 0;
	wds_pending_txn = 0;
	wds_refresh = WDS_REFRESH_NONE;
	if (modem_wds_manual_arg == 1 && modem_no_wds_arg != 1 && modem_bb_arg == 0) {
		wds_data_wanted = false;
		wds_refresh = WDS_REFRESH_UIM;
	}
	modem_status.state = MODEM_STATE_OFF;
	modem_status.sim_state = modem_status.reg_state = modem_status.signal_bars = modem_status.call_state = 0;
	modem_status.mcc = modem_status.mnc = 0;
	modem_status.rsrp_dbm = -140;
	modem_status.ipv4_addr = modem_status.ipv4_gw = modem_status.ipv4_dns1 = modem_status.ipv4_dns2 = 0;
	strlcpy(modem_status.rat, "None", sizeof(modem_status.rat));
	modem_status.operator_name[0] = '\0';
	modem_sync_sysctls();
	rmtfs_diag_reset();
	lck_mtx_unlock(&modem_lock);
	bzero(rmtfs_callers, sizeof(rmtfs_callers));
}

static void
modem_ssr_handle_crash(void)
{
	int64_t fw_rc = 0, dtb_rc = 0;
	uint64_t fw_res1 = 0, dtb_res1 = 0;
	unsigned fw_tries = 0;
	uint32_t lock_owner = 0, glink_rx, glink_tx;
	bool was_running = mpss_running, restart, load_state_off = false, votes_dropped = false;
	const char *outcome;

	mpss_crashed = false;
	mpss_running = false;
	mpss_crash_count++;

	/* rproc_stop(): subdevices first, the last registered first. The SSR notifier's listener here is the baseband
	 * bridge; then the GLINK edge goes. */
	annibale_bb_modem_reset();
	lck_mtx_lock(&mpss_glink_lock);
	glink_rx = mpss_glink.rx_count;
	glink_tx = mpss_glink.tx_count;
	mpss_glink.ipcrtr_open = false;
	mpss_glink.ready = false;
	lck_mtx_unlock(&mpss_glink_lock);
	mpss_qrtr_said_bye();
	annibale_qrtr_attach_node(QRTR_NODE_MPSS, NULL);
	modem_ssr_forget_clients();
	modem_wds_route_remove();

	/* qcom_pas_stop(): a crashed MPSS gets no stop request (qcom_q6v5_request_stop() returns when it is not running);
	 * PAS_SHUTDOWN of the image is retried while TrustZone may still be decrypting it. */
	bool claimed = modem_pas_claim();
	bool terminal = claimed;
	while (terminal && mpss_pas_fw_authed) {
		fw_res1 = 0;
		fw_rc = annibale_tz_pas_shutdown(MPSS_FW_PAS_ID, &fw_res1, &terminal);
		mpss_pas_fw_authed = (!terminal || fw_rc != 0 || fw_res1 != 0);
		if (++fw_tries == MPSS_PAS_SHUTDOWN_TRIES || !terminal || !mpss_pas_fw_authed) {
			break;
		}
		modem_sleep_ms(MPSS_PAS_SHUTDOWN_RETRY_MS);
	}
	if (terminal && mpss_pas_dtb_authed) {
		dtb_rc = annibale_tz_pas_shutdown(MPSS_DTB_PAS_ID, &dtb_res1, &terminal);
		mpss_pas_dtb_authed = (!terminal || dtb_rc != 0 || dtb_res1 != 0);
	}
	/* qcom_q6v5_unprepare(): load state off, and the proxy votes if handover never came. */
	if (terminal) {
		load_state_off = annibale_aoss_send_msg("{class: image, res: load_state, name: modem, val: off}");
		votes_dropped = mpss_drop_proxy_votes();
	}
	/* qcom_smem_bust_hwspin_lock_by_host(): the SMEM lock (TCSR mutex 3) is freed if the crashed MPSS held it. */
	if (terminal && tcsr_lock_base != 0) {
		lock_owner = *(volatile uint32_t *)tcsr_lock_base;
		if (lock_owner == MPSS_SMEM_HWLOCK_OWNER) {
			mmio_wr(tcsr_lock_base, 0u);
		}
	}
	if (claimed) {
		modem_pas_finish(terminal);
	}

	/* rproc_crash_handler_work() recovers a processor that was running; a failed start is not retried. */
	restart = false;
	if (!terminal) {
		outcome = "left off: PAS transaction not settled";
	} else if (!was_running) {
		outcome = "left off: it had not reached READY";
	} else if (mpss_pas_fw_authed || mpss_pas_dtb_authed) {
		outcome = "left off: PAS_SHUTDOWN failed";
	} else if (mpss_stopping) {
		outcome = "left off: stop requested";
	} else if (mpss_restart_count >= MPSS_SSR_MAX_RESTARTS) {
		outcome = "left off: restart limit reached";
	} else {
		restart = true;
		mpss_restart_count++;
		outcome = "restarting";
	}
	mpss_offline = !restart;
	printf("annibale-modem: MPSS crash #%u handled: GLINK rx=%u tx=%u, PAS_SHUTDOWN modem=(%lld,%#llx) tries=%u "
	    "dtb=(%lld,%#llx), load_state off=%d, proxy votes dropped=%d, SMEM lock owner=%#x; %s (restart %u of %u)\n",
	    mpss_crash_count, glink_rx, glink_tx, fw_rc, fw_res1, fw_tries, dtb_rc, dtb_res1, load_state_off ? 1 : 0,
	    votes_dropped ? 1 : 0, lock_owner, outcome, mpss_restart_count, MPSS_SSR_MAX_RESTARTS);
	if (!restart) {
		return;
	}
	modem_bringup_sequence();
	if (!mpss_pas_fw_authed) {
		/* qcom_pas_start() unwinding: the votes of the failed start go back. */
		if (os_atomic_load(&modem_pas_metadata, seq_cst) == MODEM_PAS_IDLE) {
			(void)annibale_aoss_send_msg("{class: image, res: load_state, name: modem, val: off}");
			(void)mpss_drop_proxy_votes();
		}
		mpss_offline = true;
		printf("annibale-modem: MPSS restart %u did not start the image; left off\n", mpss_restart_count);
	}
}

/* Each worker tick: handover once MPSS is up, and the crash handler when err-fatal has risen. */
static void
modem_ssr_tick(uint32_t *smp2p_last_val)
{
	uint32_t val = 0;

	if (mpss_running && mpss_proxy_held != 0 && smp2p_mpss_read_slave(&val, NULL) &&
	    (val & (SMP2P_MPSS_HANDOVER | SMP2P_MPSS_FATAL)) == SMP2P_MPSS_HANDOVER) {
		uint32_t held = mpss_proxy_held;

		(void)mpss_drop_proxy_votes();
		if (held != mpss_proxy_held) {
			printf("annibale-modem: MPSS handover, proxy votes dropped: cx.lvl=%d mss.lvl=%d CE0=%d SH0=%d MC0=%d\n",
			    (held & ~mpss_proxy_held) & 1u, ((held & ~mpss_proxy_held) >> 1) & 1u,
			    ((held & ~mpss_proxy_held) >> 2) & 1u, ((held & ~mpss_proxy_held) >> 3) & 1u,
			    ((held & ~mpss_proxy_held) >> 4) & 1u);
		}
	}
	if (mpss_crashed) {
		modem_ssr_handle_crash();
		if (mpss_running && !mpss_crashed) {
			/* Bringup saw READY with FATAL clear between worker samples. */
			*smp2p_last_val &= ~SMP2P_MPSS_FATAL;
		}
	}
}

#endif /* _ANNIBALE_MODEM_SSR_INC_ */
