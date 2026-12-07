#ifndef _ANNIBALE_IPA_DATA_INC_
#define _ANNIBALE_IPA_DATA_INC_

#include "annibale_apps_smmu_private.h"

/*
 * Device wiring for the IPA/GSI data path: the bring-up ops, the runtime preflight gather, the
 * receive ring, and the entry point. Included after the PAS staging so annibale_load_mdt_image()
 * is available, and after the GSI/DPM/RX-poll layers it drives.
 *
 * The AP SID 0x4a0 S1 bypass uses the shared apps_smmu route lock, and DPM Open Port waits for
 * the current MPSS DPM announcement. Until the SMMU domain ownership and AP EE GSI state are
 * confirmed on device the preflight stops the sequence before any power is committed. The IPA
 * endpoint init register mechanics (annibale_ipa_ep.inc) are ready and host-tested; the WAN
 * endpoint configuration values, filter/routing tables and the modem IPA-QMI handshake that steer
 * packets between the Q6 and AP WAN pipes still require a usable register mapping and the
 * negotiated RX format.
 */

#define IPA_GSI_REG_SIZE        0x000fc000ULL
#define IPA_GSI_RING_MEM_SIZE   0x00020000u     /* shared event ring + TX/RX transfer rings + pools */
#define IPA_GSI_EVT_RING_LEN    0x00001000u
#define IPA_GSI_XFER_RING_LEN   0x00004000u
#define IPA_GSI_WAN_EVT_RING    0u              /* first free AP ring; reserved ranges confirmed at runtime */
#define IPA_GSI_EVT_RING_OFF    0x0000u
#define IPA_GSI_RX_RING_OFF     0x1000u
#define IPA_GSI_TX_RING_OFF     0x5000u
#define IPA_GSI_RX_POOL_OFF     0x9000u
#define IPA_GSI_TX_POOL_OFF     0x10000u
#define IPA_RX_BUF_COUNT        8u
#define IPA_RX_BUF_CAP          (IPA_FRAME_MAX + IPA_WAN_STATUS_55_LEN)
#define IPA_RX_BUF_STRIDE       0x840u          /* 2112: 64-byte aligned, >= IPA_RX_BUF_CAP */
#define IPA_TX_BUF_COUNT        16u
#define IPA_TX_BUF_CAP          (IPA_FRAME_MAX + QMAP_HDR_LEN + 4u)
#define IPA_TX_BUF_STRIDE       0x840u

static struct ipa_bringup ipa_bringup_state;
static vm_offset_t ipa_gsi_ring_va;
static uint64_t ipa_gsi_ring_pa;

/* WAN receive framing state and the GSI receive ring (storage lives in the contiguous region). */
static struct ipa_wan_rx ipa_wan_rx;
static uint8_t ipa_wan_rx_frame[IPA_FRAME_MAX];
static struct ipa_rx_ring ipa_rx_ring;
static uint16_t ipa_rx_slot_buf[IPA_GSI_XFER_RING_LEN / IPA_RX_ELEM];
static bool ipa_rx_buf_busy[IPA_RX_BUF_COUNT];
static struct ipa_tx_ring ipa_tx_ring;
static uint16_t ipa_tx_slot_buf[IPA_GSI_XFER_RING_LEN / IPA_TX_ELEM];
static bool ipa_tx_buf_busy[IPA_TX_BUF_COUNT];

static int
ipa_data_icc_acquire(void)
{
	return annibale_rpmh_ipa_icc_active(true) == ANNIBALE_RPMH_IPA_ICC_COMPLETED ? 0 : EIO;
}

/*
 * AP SID 0x4a0 S1 bypass. The mapping logic (ipa_smmu_map_sid) is ready and host-tested; it runs
 * under the shared apps_smmu route mutex and skips camera-retained banks. Preflight keeps
 * smmu_sid_owned false until the AP stream and its context ownership are verified on device.
 */
static const struct ipa_smmu_ops *ipa_smmu_ops;

void
annibale_ipa_smmu_set_ops(const struct ipa_smmu_ops *ops)
{
	ipa_smmu_ops = ops;
}

static int
ipa_data_smmu_map(void)
{
	struct ipa_smmu_map m;

	if (ipa_smmu_ops == NULL) {
		return EIO;
	}
	int rc = ipa_smmu_map_sid(ipa_smmu_ops, IPA_SMMU_AP_SID, &m);
	if (rc == 0) {
		printf("annibale-ipa: AP SID %#x SMMU S1 bypass slot=%u bank=%u matched=%d\n",
		    IPA_SMMU_AP_SID, m.slot, m.bank, m.already_matched);
	}
	return rc;
}

/*
 * Register the apps_smmu route ops for the IPA AP SID mapping. lock/unlock and the camera
 * bank-retained query come from the apps_smmu routing-serialization candidate; rd/wr access the
 * apps SMMU window mapped here outside the route mutex (ml_io_map is a page mapping, no register
 * access). On map failure the ops stay NULL and ipa_data_smmu_map returns EIO. Registration only
 * readies the mapping mechanism: ipa_data_preflight still holds smmu_sid_owned false until AP SID
 * 0x4a0 is device-confirmed, so the bring-up stops at IPA_STOP_SMMU_SID before any SMMU write.
 */
extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
static vm_offset_t ipa_smmu_vbase;

static uint32_t
ipa_smmu_rd(uint32_t off)
{
	return *(volatile uint32_t *)(ipa_smmu_vbase + off);
}

static void
ipa_smmu_wr(uint32_t off, uint32_t val)
{
	*(volatile uint32_t *)(ipa_smmu_vbase + off) = val;
	__builtin_arm_dsb(0xf);
}

void
annibale_ipa_smmu_register(void)
{
	if (ipa_smmu_vbase == 0) {
		ipa_smmu_vbase = ml_io_map(IPA_SMMU_PHYS, IPA_SMMU_SIZE);
	}
	if (ipa_smmu_vbase == 0) {
		return;
	}
	static const struct ipa_smmu_ops ops = {
		.lock = annibale_apps_smmu_lock,
		.unlock = annibale_apps_smmu_unlock,
		.bank_retained = annibale_camera_smmu_bank_retained,
		.rd = ipa_smmu_rd,
		.wr = ipa_smmu_wr,
	};
	annibale_ipa_smmu_set_ops(&ops);
}

/*
 * IPA endpoint init integration point. The register mechanics (ipa_ep_apply) are ready and
 * host-tested; the device op stays gated until the IPA register base (ipa_mem_base +
 * ipa_reg_base_ofst, distinct from the GSI base) is confirmed and the modem IPA-QMI handshake
 * supplies the WAN endpoint configuration (mode destination, QMAP header format, routing/filter).
 * The QMI/format stage supplies these configs after confirming routing and the receive format.
 * Both WAN pipes must be configured before the data path can reach READY.
 */
#define IPA_EP_WAN_CFG_MAX 4u
static const struct ipa_ep_ops *ipa_ep_ops;
static struct ipa_ep_cfg ipa_ep_wan_cfg[IPA_EP_WAN_CFG_MAX];
static unsigned ipa_ep_wan_cfg_n;

void
annibale_ipa_ep_set_ops(const struct ipa_ep_ops *ops, const struct ipa_ep_cfg *cfgs, unsigned n)
{
	ipa_ep_ops = ops;
	ipa_ep_wan_cfg_n = 0;
	if (ops == NULL || cfgs == NULL || n > IPA_EP_WAN_CFG_MAX) {
		return;
	}
	for (unsigned i = 0; i < n; i++) {
		ipa_ep_wan_cfg[i] = cfgs[i];
		ipa_ep_wan_cfg_n++;
	}
}

static int
ipa_data_ep_validate(void)
{
	uint32_t configured = 0, enabled = 0;
	const uint32_t wan = (1u << IPA_EP_WAN_TX) | (1u << IPA_EP_WAN_RX);

	if (ipa_ep_ops == NULL || ipa_ep_ops->wr == NULL) {
		return ENOTSUP;
	}
	for (unsigned i = 0; i < ipa_ep_wan_cfg_n; i++) {
		const struct ipa_ep_cfg *cfg = &ipa_ep_wan_cfg[i];
		if (cfg->ep >= IPA_EP_MAX) {
			return EINVAL;
		}
		uint32_t bit = 1u << cfg->ep;
		if (configured & bit) {
			return EINVAL;
		}
		configured |= bit;
		if (cfg->enable) {
			enabled |= bit;
		}
	}
	return (enabled & wan) == wan ? 0 : ENOTSUP;
}

static int
ipa_data_ep_setup(void)
{
	int rc = ipa_data_ep_validate();
	if (rc != 0) {
		return rc;
	}
	for (unsigned i = 0; i < ipa_ep_wan_cfg_n; i++) {
		rc = ipa_ep_apply(ipa_ep_ops, &ipa_ep_wan_cfg[i]);
		if (rc != 0) {
			printf("annibale-ipa: endpoint %u init failed rc=%d\n",
			    ipa_ep_wan_cfg[i].ep, rc);
			return rc;
		}
	}
	return 0;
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
	ipa_tx_ring = (struct ipa_tx_ring){
		.xfer_va = (uint8_t *)ipa_gsi_ring_va + IPA_GSI_TX_RING_OFF,
		.xfer_pa = ipa_gsi_ring_pa + IPA_GSI_TX_RING_OFF,
		.xfer_len = IPA_GSI_XFER_RING_LEN, .ch_id = IPA_GSI_WAN_TX_CH,
		.pool_va = (uint8_t *)ipa_gsi_ring_va + IPA_GSI_TX_POOL_OFF,
		.pool_pa = ipa_gsi_ring_pa + IPA_GSI_TX_POOL_OFF,
		.buf_stride = IPA_TX_BUF_STRIDE, .buf_cap = IPA_TX_BUF_CAP,
		.buf_count = IPA_TX_BUF_COUNT,
		.slot_buf = ipa_tx_slot_buf, .buf_busy = ipa_tx_buf_busy,
	};
	if (ipa_tx_ring_reset(&ipa_tx_ring) != 0) {
		return EIO;
	}
	return 0;
}

/* DPM QRTR client: the per-boot announcement selects the endpoint; Open Port is matched by txn. */
static LCK_MTX_DECLARE(ipa_dpm_lock, &ipa_lck_grp);
static struct ipa_dpm_client ipa_dpm_client;
static struct annibale_qrtr_port *ipa_dpm_qrtr_port;

static void
ipa_dpm_qrtr_server(void *context, bool arrived, uint32_t service, uint32_t svc_version,
    uint32_t instance, uint32_t node, uint32_t port)
{
	(void)context; (void)svc_version; (void)instance;
	lck_mtx_lock(&ipa_dpm_lock);
	ipa_dpm_server_cb(&ipa_dpm_client, arrived, service, node, port);
	lck_mtx_unlock(&ipa_dpm_lock);
}

static void
ipa_dpm_qrtr_receive(void *context, uint32_t node, uint32_t port, const void *data, size_t length)
{
	(void)context;
	lck_mtx_lock(&ipa_dpm_lock);
	ipa_dpm_rx(&ipa_dpm_client, node, port, data, length);
	lck_mtx_unlock(&ipa_dpm_lock);
}

static int
ipa_data_dpm_open(void)
{
	uint8_t buf[64];
	size_t n = 0;
	uint32_t node = 0, remote_port = 0;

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
	for (unsigned i = 0; i < 2000u; i++) {
		lck_mtx_lock(&ipa_dpm_lock);
		bool present = ipa_dpm_client.server_present;
		if (present) {
			n = ipa_dpm_open_port_request(&ipa_dpm_client, buf, sizeof(buf));
			node = ipa_dpm_client.node;
			remote_port = ipa_dpm_client.remote_port;
		}
		lck_mtx_unlock(&ipa_dpm_lock);
		if (present) {
			break;
		}
		delay_for_interval(1, NSEC_PER_MSEC);
	}
	if (n == 0 || annibale_qrtr.send(ipa_dpm_qrtr_port, node, remote_port, buf, n) != 0) {
		return EIO;
	}
	for (unsigned i = 0; i < 2000u; i++) {
		lck_mtx_lock(&ipa_dpm_lock);
		bool done = ipa_dpm_client.pending_done;
		bool opened = ipa_dpm_client.opened;
		lck_mtx_unlock(&ipa_dpm_lock);
		if (done) {
			return opened ? 0 : EIO;
		}
		delay_for_interval(1, NSEC_PER_MSEC);
	}
	return EIO;
}

/* WAN receive framing: a completed RX buffer is fed to the IPA 5.5 status + QMAP v5 parser. */
static int
ipa_data_rx_feed(const uint8_t *data, size_t len)
{
	return ipa_wan_rx_feed(&ipa_wan_rx, data, len);
}

/* GSI transmit callback: copy the borrowed QMAP frame into transport DMA storage and post it. */
static int
ipa_gsi_tx_submit(const uint8_t *frame, size_t len)
{
	return ipa_tx_submit(&ipa_tx_ring, frame, len);
}

/* Shared event-ring dispatch: a TX completion recycles its transport buffer. */
static void
ipa_data_tx_complete(void *ctx, uint64_t xfer_ptr)
{
	(void)ctx;
	ipa_tx_complete(&ipa_tx_ring, xfer_ptr);
}

static const struct ipa_evt_dispatch ipa_data_dispatch = {
	IPA_GSI_WAN_TX_CH, ipa_data_tx_complete, NULL,
};

/* One event-ring poll round (RX delivery + TX recycle); only runs once bring-up reached READY. */
static unsigned
ipa_data_poll(void)
{
	if (ipa_bringup_state.stage != IPA_BRINGUP_READY) {
		return 0;
	}
	return ipa_gsi_evt_poll(&ipa_rx_ring, ipa_data_rx_feed, &ipa_data_dispatch);
}

/*
 * Stop the data path: unregister the transmit callback (draining in-flight callers), forbid new
 * submit, wait for outstanding TX DMA to complete, then discard any retained RX fragment.
 */
static void
ipa_data_stop(void)
{
	annibale_ipa_set_tx_handler(NULL, 0);
	unsigned left = ipa_tx_stop(&ipa_tx_ring);
	for (unsigned i = 0; i < 2000u && left != 0; i++) {
		ipa_gsi_evt_poll(&ipa_rx_ring, ipa_data_rx_feed, &ipa_data_dispatch);
		left = ipa_tx_ring.inflight;
		if (left != 0) {
			delay_for_interval(1, NSEC_PER_MSEC);
		}
	}
	if (left != 0) {
		printf("annibale-ipa: stop left %u TX buffers in flight\n", left);
	}
	if (ipa_wan_rx_finish(&ipa_wan_rx) != 0) {
		printf("annibale-ipa: rx stop discarded a retained fragment\n");
	}
}

static const struct ipa_bringup_ops ipa_data_ops = {
	ipa_data_icc_acquire, ipa_data_smmu_map, ipa_data_pas_load, ipa_data_gsi_setup,
	ipa_data_dpm_open, ipa_data_ep_setup,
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

	annibale_ipa_smmu_register();
	ipa_data_preflight(&p);
	p.endpoints_valid = ipa_data_ep_validate() == 0;
	for (unsigned i = 0; i < 16 && ipa_bringup_state.stage != IPA_BRINGUP_READY &&
	    ipa_bringup_state.stage != IPA_BRINGUP_FAILED; i++) {
		ipa_bringup_step(&ipa_bringup_state, &ipa_data_ops, &p);
	}
	printf("annibale-ipa: data bring-up stage=%d stop=%d icc=%d pas=%d gsi=%d dpm=%d\n",
	    (int)ipa_bringup_state.stage, (int)ipa_bringup_state.stop,
	    ipa_bringup_state.icc_acquired, ipa_bringup_state.pas_loaded,
	    ipa_bringup_state.gsi_ready, ipa_bringup_state.dpm_opened);
	if (ipa_bringup_state.stage == IPA_BRINGUP_READY) {
		annibale_ipa_set_tx_handler(ipa_gsi_tx_submit, 0);
	}
}

/*
 * The receive transport (buffer posting + event-ring poll) and the transmit transport (frame copy
 * into DMA storage, TRE submit, completion recycle, stop drain) are wired above; ipa_data_poll()
 * and ipa_data_stop() are exposed through a sysctl for the device observation round. The IPA
 * endpoint/filter/routing and modem IPA-QMI handshake that steer packets into the WAN pipe are the
 * next stage; until they land the rings are supplied but carry no live frames.
 */

#endif /* _ANNIBALE_IPA_DATA_INC_ */
