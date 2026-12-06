/* One standalone diagnostic query per boot. The worker and RX hold modem_lock. */
static void
modem_uim_config_poll(void)
{
	const struct qmi_svc_slot *uim = &qmi_slots[SLOT_UIM];
	if ((modem_uim_config_arg != 1 && modem_uim_config_arg != 2) || modem_boot_arg != 3 || modem_bb_arg != 0 ||
	    (modem_no_wds_arg != 1 && modem_wds_manual_arg != 1) || modem_uim_config_attempted || !uim->online ||
	    !uim->queried || uim->node != QRTR_NODE_MPSS) {
		return;
	}
	/* Automatic Selection and Halt Subscription Publication. */
	static const uint8_t mask[] = { 0x10, 4, 0, 5, 0, 0, 0 };
	modem_uim_config_attempted = true;
	if (modem_qmi_send(SLOT_UIM, QMI_UIM_GET_CONFIGURATION, mask, sizeof(mask)) == 0) {
		modem_uim_config_txn = uim->next_txn;
	} else {
		printf("annibale-modem: UIM config automatic=unknown halt=unknown\n");
	}
}

static const char *
modem_uim_config_flag(const uint8_t *tlvs, uint16_t len, uint8_t type)
{
	uint16_t size;
	const uint8_t *value = annibale_qmi_find_tlv(tlvs, len, type, &size);
	if (value == NULL) {
		return "missing";
	}
	return size != 1u || value[0] > 1u ? "unknown" : value[0] == 1u ? "1" : "0";
}

static void
modem_uim_config_receive(bool current, uint8_t flags, uint16_t txn, const uint8_t *tlvs, uint16_t len)
{
	if (!current || flags != 0x02u || modem_uim_config_txn == 0 || modem_uim_config_txn != txn) {
		return;
	}
	modem_uim_config_txn = 0;
	bool valid = modem_uim_status_tlvs(tlvs, len, true);
	printf("annibale-modem: UIM config automatic=%s halt=%s\n",
	    valid ? modem_uim_config_flag(tlvs, len, 0x10u) : "unknown",
	    valid ? modem_uim_config_flag(tlvs, len, 0x12u) : "unknown");
}
