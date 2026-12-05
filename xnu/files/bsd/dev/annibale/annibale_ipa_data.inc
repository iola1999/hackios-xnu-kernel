#ifndef _ANNIBALE_IPA_DATA_INC_
#define _ANNIBALE_IPA_DATA_INC_

/*
 * Device wiring for the IPA/GSI data path: the bring-up ops, the runtime preflight gather, the
 * receive ring, and the entry point. Included after the PAS staging so annibale_load_mdt_image()
 * is available, and after the GSI/DPM/RX-poll layers it drives.
 *
 * Contract gaps are gated, not assumed: the AP SID 0x4a0 apps_smmu S1 bypass depends on the shared
 * apps_smmu routing serialization (not yet in this tree), and the DPM Open Port needs the MPSS DPM
 * announcement plus a QRTR client wait. Until the SMMU domain ownership and AP EE GSI state are
 * confirmed on device the preflight stops the sequence before any power is committed. The IPA
 * endpoint/filter/routing configuration and the modem IPA-QMI handshake that steer packets between
 * the Q6 and AP WAN pipes are a further stage beyond this transport bring-up.
 */

#define IPA_GSI_REG_SIZE        0x000fc000ULL
#define IPA_GSI_RING_MEM_SIZE   0x00010000u     /* event ring + TX/RX transfer rings + RX pool */
#define IPA_GSI_EVT_RING_LEN    0x00001000u
#define IPA_GSI_XFER_RING_LEN   0x00004000u
#define IPA_GSI_WAN_EVT_RING    0u              /* first free AP ring; reserved ranges confirmed at runtime */
#define IPA_GSI_EVT_RING_OFF    0x0000u
#define IPA_GSI_TX_RING_OFF     0x1000u
#define IPA_GSI_RX_RING_OFF     0x5000u
#define IPA_GSI_RX_POOL_OFF     0x9000u
#define IPA_RX_BUF_COUNT        8u
#define IPA_RX_BUF_CAP          (IPA_FRAME_MAX + IPA_WAN_STATUS_55_LEN)
#define IPA_RX_BUF_STRIDE       0x840u          /* 2112: 64-byte aligned, >= IPA_RX_BUF_CAP */

static struct ipa_bringup ipa_bringup_state;
static vm_offset_t ipa_gsi_ring_va;
static uint64_t ipa_gsi_ring_pa;

/* WAN receive framing state and the GSI receive ring (storage lives in the contiguous region). */
static struct ipa_wan_rx ipa_wan_rx;
static uint8_t ipa_wan_rx_frame[IPA_FRAME_MAX];
static struct ipa_rx_ring ipa_rx_ring;
static uint16_t ipa_rx_slot_buf[IPA_GSI_XFER_RING_LEN / IPA_RX_ELEM];
static bool ipa_rx_buf_busy[IPA_RX_BUF_COUNT];

static int
ipa_data_icc_acquire(void)
{
	return annibale_rpmh_ipa_icc_active(true) == ANNIBALE_RPMH_IPA_ICC_COMPLETED ? 0 : EIO;
}

/* AP SID 0x4a0 S1 bypass: pending the shared apps_smmu routing lock and domain-ownership confirmation. */
static int
ipa_data_smmu_map(void)
{
	return EIO;
}

static int
ipa_data_pas_load(void)
{
	uint32_t initialized = 0;

	if (!annibale_load_mdt_image("ipa_fws", IPA_PAS_ID, 0, IPA_GSI_MEM_PHYS, IPA_GSI_MEM_SIZE,
	    &initialized)) {
		return EIO;
	}
	return 0;
}

static int
ipa_data_gsi_setup(void)
{
	ppnum_t max_pnum_4g = (ppnum_t)(0xffffffffULL >> PAGE_SHIFT);
	vm_offset_t va = 0;
	uint64_t pa = 0;

	if (ipa_gsi_vbase == 0) {
		ipa_gsi_vbase = ml_io_map_unmappable((vm_offset_t)IPA_GSI_PHYS,
		    (vm_size_t)IPA_GSI_REG_SIZE, VM_WIMG_IO);
		if (ipa_gsi_vbase == 0) {
			return EIO;
		}
	}
	if (ipa_gsi_ring_va == 0) {
		if (kmem_alloc_contig(kernel_map, &va, IPA_GSI_RING_MEM_SIZE, PAGE_MASK, max_pnum_4g,
		    0, KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
			return EIO;
		}
		pa = kvtophys(va);
		if (pa == 0 || (pa & 0xfffULL) != 0) {
			kmem_free(kernel_map, va, IPA_GSI_RING_MEM_SIZE);
			return EIO;
		}
		ipa_gsi_ring_va = va;
		ipa_gsi_ring_pa = pa;
	}
	annibale_gsi_enable();
	if (annibale_gsi_evt_ring_alloc(IPA_GSI_WAN_EVT_RING,
	    ipa_gsi_ring_pa + IPA_GSI_EVT_RING_OFF, IPA_GSI_EVT_RING_LEN) != 0) {
		return EIO;
	}
	if (annibale_gsi_channel_alloc(IPA_GSI_WAN_TX_CH, true, IPA_GSI_WAN_EVT_RING,
	    ipa_gsi_ring_pa + IPA_GSI_TX_RING_OFF, IPA_GSI_XFER_RING_LEN) != 0) {
		return EIO;
	}
	if (annibale_gsi_channel_alloc(IPA_GSI_WAN_RX_CH, false, IPA_GSI_WAN_EVT_RING,
	    ipa_gsi_ring_pa + IPA_GSI_RX_RING_OFF, IPA_GSI_XFER_RING_LEN) != 0) {
		return EIO;
	}
	if (annibale_gsi_channel_start(IPA_GSI_WAN_TX_CH,
	    ipa_gsi_ring_pa + IPA_GSI_TX_RING_OFF) != 0) {
		return EIO;
	}
	if (annibale_gsi_channel_start(IPA_GSI_WAN_RX_CH,
	    ipa_gsi_ring_pa + IPA_GSI_RX_RING_OFF) != 0) {
		return EIO;
	}
	if (ipa_wan_rx_init(&ipa_wan_rx, IPA_WAN_RX_STATUS_55_QMAP, ipa_wan_rx_frame,
	    sizeof(ipa_wan_rx_frame), IPA_DPM_WAN_RX_EP, 36u) != 0) {
		return EIO;
	}
	ipa_rx_ring = (struct ipa_rx_ring){
		.evt_va = (uint8_t *)ipa_gsi_ring_va + IPA_GSI_EVT_RING_OFF,
		.evt_pa = ipa_gsi_ring_pa + IPA_GSI_EVT_RING_OFF,
		.evt_len = IPA_GSI_EVT_RING_LEN, .evt_id = IPA_GSI_WAN_EVT_RING,
		.xfer_va = (uint8_t *)ipa_gsi_ring_va + IPA_GSI_RX_RING_OFF,
		.xfer_pa = ipa_gsi_ring_pa + IPA_GSI_RX_RING_OFF,
		.xfer_len = IPA_GSI_XFER_RING_LEN, .ch_id = IPA_GSI_WAN_RX_CH,
		.pool_va = (uint8_t *)ipa_gsi_ring_va + IPA_GSI_RX_POOL_OFF,
		.pool_pa = ipa_gsi_ring_pa + IPA_GSI_RX_POOL_OFF,
		.buf_stride = IPA_RX_BUF_STRIDE, .buf_cap = IPA_RX_BUF_CAP,
		.buf_count = IPA_RX_BUF_COUNT,
		.slot_buf = ipa_rx_slot_buf, .buf_busy = ipa_rx_buf_busy,
	};
	if (ipa_rx_ring_reset(&ipa_rx_ring) != 0) {
		return EIO;
	}
	ipa_rx_post_initial(&ipa_rx_ring);
	return 0;
}

/* DPM QRTR client: the per-boot announcement selects the endpoint; Open Port is matched by txn. */
static struct ipa_dpm_client ipa_dpm_client;
static struct annibale_qrtr_port *ipa_dpm_qrtr_port;

static void
ipa_dpm_qrtr_server(void *context, bool arrived, uint32_t service, uint32_t svc_version,
    uint32_t instance, uint32_t node, uint32_t port)
{
	(void)context; (void)svc_version; (void)instance;
	ipa_dpm_server_cb(&ipa_dpm_client, arrived, service, node, port);
}

static void
ipa_dpm_qrtr_receive(void *context, uint32_t node, uint32_t port, const void *data, size_t length)
{
	(void)context;
	ipa_dpm_rx(&ipa_dpm_client, node, port, data, length);
}

static int
ipa_data_dpm_open(void)
{
	uint8_t buf[64];
	size_t n;

	if (ipa_dpm_qrtr_port == NULL) {
		ipa_dpm_client_init(&ipa_dpm_client);
		ipa_dpm_qrtr_port = annibale_qrtr.open(ipa_dpm_qrtr_receive, ipa_dpm_qrtr_server, NULL);
		if (ipa_dpm_qrtr_port == NULL) {
			return EIO;
		}
		if (annibale_qrtr.lookup(ipa_dpm_qrtr_port, QMI_SVC_DPM, 0, 0) != 0) {
			return EIO;
		}
	}
	/* Wait for the current boot's DPM announcement, then send Open Port and await the match. */
	for (unsigned i = 0; i < 2000u && !ipa_dpm_client.server_present; i++) {
		delay_for_interval(1, NSEC_PER_MSEC);
	}
	if (!ipa_dpm_client.server_present) {
		return EIO;
	}
	n = ipa_dpm_open_port_request(&ipa_dpm_client, buf, sizeof(buf));
	if (n == 0) {
		return EIO;
	}
	if (annibale_qrtr.send(ipa_dpm_qrtr_port, ipa_dpm_client.node,
	    ipa_dpm_client.remote_port, buf, n) != 0) {
		return EIO;
	}
	for (unsigned i = 0; i < 2000u && !ipa_dpm_client.pending_done; i++) {
		delay_for_interval(1, NSEC_PER_MSEC);
	}
	return ipa_dpm_client.opened ? 0 : EIO;
}

/* WAN receive framing: a completed RX buffer is fed to the IPA 5.5 status + QMAP v5 parser. */
static int
ipa_data_rx_feed(const uint8_t *data, size_t len)
{
	return ipa_wan_rx_feed(&ipa_wan_rx, data, len);
}

/* One receive poll round; only runs once the transport bring-up reached READY. */
static unsigned
ipa_data_rx_poll(void)
{
	if (ipa_bringup_state.stage != IPA_BRINGUP_READY) {
		return 0;
	}
	return ipa_rx_poll(&ipa_rx_ring, ipa_data_rx_feed);
}

/* Stop the receive stream: discard any retained partial frame so it is not delivered after a stop. */
static void
ipa_data_rx_stop(void)
{
	if (ipa_wan_rx_finish(&ipa_wan_rx) != 0) {
		printf("annibale-ipa: rx stop discarded a retained fragment\n");
	}
}

static const struct ipa_bringup_ops ipa_data_ops = {
	ipa_data_icc_acquire, ipa_data_smmu_map, ipa_data_pas_load, ipa_data_gsi_setup,
	ipa_data_dpm_open,
};

/* Gather the pre-power checklist at runtime. Unconfirmed items stop the sequence before power. */
static void
ipa_data_preflight(struct ipa_bringup_preflight *p)
{
	const uint8_t *aux = NULL;
	uint32_t aux_len = 0, unit_khz = 0;
	uint32_t addr = annibale_cmd_db_lookup("IP0", &aux, &aux_len);

	*p = (struct ipa_bringup_preflight){ 0 };
	p->ip0_present = addr != 0;
	p->ip0_bcm = ((addr >> 16) & 7u) == 5u;
	if (p->ip0_bcm && aux_len == 8 && aux != NULL) {
		unit_khz = (uint32_t)aux[0] | ((uint32_t)aux[1] << 8) |
		    ((uint32_t)aux[2] << 16) | ((uint32_t)aux[3] << 24);
	}
	p->ip0_quantize_ok = unit_khz != 0 && unit_khz <= UINT32_MAX / 1000u &&
	    (120000u / unit_khz) != 0 && (120000u / unit_khz) <= 0x3fffu;
	/* AP SID 0x4a0 SMMU domain ownership and AP EE GSI reserved ranges are device-confirmation
	 * items (ipa-ap-smr round found no matching SMR); they gate the sequence until confirmed. */
	p->smmu_sid_owned = false;
	p->gsi_ee_confirmed = false;
}

/* Entry: run the bring-up sequencer to its first stopping point. Called once, gated by boot-arg. */
static void
ipa_data_bringup(void)
{
	struct ipa_bringup_preflight p;

	ipa_data_preflight(&p);
	for (unsigned i = 0; i < 16 && ipa_bringup_state.stage != IPA_BRINGUP_READY &&
	    ipa_bringup_state.stage != IPA_BRINGUP_FAILED; i++) {
		ipa_bringup_step(&ipa_bringup_state, &ipa_data_ops, &p);
	}
	printf("annibale-ipa: data bring-up stage=%d stop=%d icc=%d pas=%d gsi=%d dpm=%d\n",
	    (int)ipa_bringup_state.stage, (int)ipa_bringup_state.stop,
	    ipa_bringup_state.icc_acquired, ipa_bringup_state.pas_loaded,
	    ipa_bringup_state.gsi_ready, ipa_bringup_state.dpm_opened);
}

/*
 * The receive transport (buffer posting + event-ring poll) is wired above; ipa_data_rx_poll() is
 * exposed through a sysctl for the device observation round. The IPA endpoint/filter/routing and
 * modem IPA-QMI handshake that steer packets into the WAN pipe, and the transmit TRE submit path,
 * are the next stage; until they land the receive ring is supplied but carries no live frames.
 */

#endif /* _ANNIBALE_IPA_DATA_INC_ */
