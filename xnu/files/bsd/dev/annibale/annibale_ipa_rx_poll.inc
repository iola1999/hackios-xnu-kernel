#ifndef _ANNIBALE_IPA_RX_POLL_INC_
#define _ANNIBALE_IPA_RX_POLL_INC_

/*
 * GSI WAN receive transport: post DMA buffers into the AP receive transfer ring, consume GPI
 * completion events from the shared event ring, and hand each completed buffer to the IPA 5.5
 * status + QMAP v5 parser (ipa_wan_rx_feed). Wire layouts are the vendor gsi_tre /
 * gsi_xfer_compl_evt (drivers/platform/msm/gsi/gsi.h, LA.VENDOR.15.4.0.r1-15000-pakala.0):
 *   TRE (16B): buffer_ptr u64@0, buf_len u16@8, flags u16@12 (EOB bit8, EOT bit9), re_type u8@14
 *              (GSI_RE_XFER=2 for a data element).
 *   completion (16B): xfer_ptr u64@0 (ring address of the completed TRE), len u16@8, code u8@11,
 *              type u8@14, chid u8@15.
 * The event-ring produce boundary is read from EV_CH_k_CNTXT_4/5: this driver allocates the event
 * ring without a DDR rp_update region, so the register RP path applies (gsi_read_event_ring_rp_reg).
 * slot->buffer association mirrors the vendor user_data[] so a completion resolves to the buffer
 * posted at that TRE slot regardless of order. Actual packet steering still depends on the IPA
 * endpoint/filter/routing and modem IPA-QMI handshake above this transport; until those land the
 * ring is supplied but idle. The shared event-ring poll also dispatches AP transmit
 * completions to the TX transport (annibale_ipa_tx.inc) via ipa_evt_dispatch.
 */

#define IPA_GSI_RE_XFER         0x2u
#define IPA_GSI_TRE_FLAGS_RX    0x300u  /* EOT | EOB: one completion event per received buffer */
#define IPA_GSI_COMPL_TYPE_GCI  0x28u
#define IPA_GSI_EVT_SUCCESS     0x1u
#define IPA_GSI_EVT_EOT         0x2u
#define IPA_GSI_EVT_EOB         0x4u
#define IPA_RX_ELEM             16u
#define IPA_RX_POLL_MAX         256u    /* bound one poll round */

struct ipa_rx_ring {
	uint8_t *evt_va;                /* shared event ring storage */
	uint64_t evt_pa;
	uint32_t evt_len;
	unsigned evt_id;
	uint64_t evt_rp;                /* software consume position (absolute ring address) */
	uint64_t evt_wp;                /* software recycle position (absolute ring address) */
	uint8_t *xfer_va;               /* receive transfer ring storage */
	uint64_t xfer_pa;
	uint32_t xfer_len;
	unsigned ch_id;
	uint64_t xfer_wp;               /* software post position (absolute ring address) */
	uint8_t *pool_va;               /* DMA buffer pool */
	uint64_t pool_pa;
	uint32_t buf_stride;
	uint32_t buf_cap;
	unsigned buf_count;
	uint16_t *slot_buf;             /* [xfer_len / 16] TRE slot -> pool buffer index */
	bool *buf_busy;                 /* [buf_count] buffer currently owned by hardware */
	unsigned posted;
};

/* Read barrier / cache invalidate for non-coherent DMA; no-ops on the host fixture. */
static void
ipa_rx_dma_rmb(void)
{
#ifndef IPA_GSI_HOST_TEST
	__builtin_arm_dsb(0xf);
#endif
}

static void
ipa_rx_invalidate(uintptr_t start, size_t len)
{
#ifndef IPA_GSI_HOST_TEST
	__builtin_arm_dsb(0xf);
	for (uintptr_t line = start & ~(uintptr_t)63; line < start + len; line += 64) {
		__asm__ volatile("dc ivac, %0" :: "r"(line) : "memory");
	}
	__builtin_arm_dsb(0xf);
#else
	(void)start; (void)len;
#endif
}

/* Reset the dynamic ring state after the geometry is filled in by the owner. */
static int
ipa_rx_ring_reset(struct ipa_rx_ring *r)
{
	if (r->evt_va == NULL || r->xfer_va == NULL || r->pool_va == NULL ||
	    r->slot_buf == NULL || r->buf_busy == NULL || r->evt_len == 0 ||
	    r->xfer_len == 0 || (r->evt_len & 15u) != 0 || (r->xfer_len & 15u) != 0 ||
	    r->buf_count == 0 || r->buf_stride < r->buf_cap || r->buf_cap == 0) {
		return EINVAL;
	}
	r->evt_rp = r->evt_pa;
	r->evt_wp = r->evt_pa + r->evt_len - IPA_RX_ELEM;
	r->xfer_wp = r->xfer_pa;
	r->posted = 0;
	for (uint32_t i = 0; i < r->xfer_len / IPA_RX_ELEM; i++) {
		r->slot_buf[i] = 0;
	}
	for (unsigned i = 0; i < r->buf_count; i++) {
		r->buf_busy[i] = false;
	}
	return 0;
}

/* Post one pool buffer as a data TRE at the current write pointer; caller rings the doorbell. */
static int
ipa_rx_post(struct ipa_rx_ring *r, unsigned buf_idx)
{
	if (buf_idx >= r->buf_count || r->buf_busy[buf_idx] || r->posted >= r->buf_count) {
		return EBUSY;
	}
	uint32_t slot = (uint32_t)((r->xfer_wp - r->xfer_pa) / IPA_RX_ELEM);
	uint8_t *tre = r->xfer_va + (size_t)slot * IPA_RX_ELEM;
	uint64_t buf_pa = r->pool_pa + (uint64_t)buf_idx * r->buf_stride;
	uint16_t flags = IPA_GSI_TRE_FLAGS_RX;
	uint16_t cap = (uint16_t)r->buf_cap;

	memset(tre, 0, IPA_RX_ELEM);
	memcpy(tre + 0, &buf_pa, 8);
	memcpy(tre + 8, &cap, 2);
	memcpy(tre + 12, &flags, 2);
	tre[14] = IPA_GSI_RE_XFER;
	r->slot_buf[slot] = (uint16_t)buf_idx;
	r->buf_busy[buf_idx] = true;
	r->posted++;
	r->xfer_wp += IPA_RX_ELEM;
	if (r->xfer_wp == r->xfer_pa + r->xfer_len) {
		r->xfer_wp = r->xfer_pa;
	}
	return 0;
}

/* Supply the pipe with every free buffer, then ring the channel doorbell once. */
static unsigned
ipa_rx_post_initial(struct ipa_rx_ring *r)
{
	unsigned n = 0;

	for (unsigned i = 0; i < r->buf_count; i++) {
		if (ipa_rx_post(r, i) == 0) {
			n++;
		}
	}
	if (n != 0) {
		annibale_gsi_ch_doorbell(r->ch_id, r->xfer_wp);
	}
	return n;
}

/*
 * Consume completed receive events up to the hardware produce boundary. Each GPI data completion
 * resolves to its posted buffer, synchronizes DMA, and feeds the parser; the buffer is then
 * re-posted so the pipe stays supplied. Returns the number of buffers delivered. The event-ring
 * recycle doorbell and the channel doorbell are each rung once per round.
 */
/*
 * Completion dispatch for the shared event ring. The AP transmit and receive channels bind the
 * same event ring; a TX completion recycles its transport buffer instead of feeding the parser.
 * disp may be NULL for a receive-only ring.
 */
struct ipa_evt_dispatch {
	unsigned tx_chid;
	void (*tx_complete)(void *ctx, uint64_t xfer_ptr);
	void *tx_ctx;
};

static unsigned
ipa_gsi_evt_poll(struct ipa_rx_ring *r, int (*feed)(const uint8_t *, size_t),
    const struct ipa_evt_dispatch *disp)
{
	uint64_t boundary = ipa_gsi_rd(GSI_REG_EV_CNTXT_4(r->evt_id)) |
	    ((uint64_t)ipa_gsi_rd(GSI_REG_EV_CNTXT_5(r->evt_id)) << 32);
	unsigned consumed = 0;
	bool recycled = false, reposted = false;

	if (boundary < r->evt_pa || boundary >= r->evt_pa + r->evt_len ||
	    (boundary & 15u) != 0) {
		return 0;
	}
	while (r->evt_rp != boundary && consumed < IPA_RX_POLL_MAX) {
		uint8_t *evt = r->evt_va + (size_t)(r->evt_rp - r->evt_pa);
		uint64_t xfer_ptr;
		uint16_t len;
		uint8_t code, type, chid;

		ipa_rx_dma_rmb();
		memcpy(&xfer_ptr, evt + 0, 8);
		memcpy(&len, evt + 8, 2);
		code = evt[11];
		type = evt[14];
		chid = evt[15];
		/* Recycle this event element regardless of whether it carries a WAN buffer. */
		r->evt_rp += IPA_RX_ELEM;
		if (r->evt_rp == r->evt_pa + r->evt_len) {
			r->evt_rp = r->evt_pa;
		}
		r->evt_wp += IPA_RX_ELEM;
		if (r->evt_wp == r->evt_pa + r->evt_len) {
			r->evt_wp = r->evt_pa;
		}
		recycled = true;

		if (type == IPA_GSI_COMPL_TYPE_GCI) {
			continue;
		}
		if (disp != NULL && chid == disp->tx_chid) {
			if (disp->tx_complete != NULL) {
				disp->tx_complete(disp->tx_ctx, xfer_ptr);
			}
			continue;
		}
		if (chid != r->ch_id) {
			continue;
		}
		if (code != IPA_GSI_EVT_SUCCESS && code != IPA_GSI_EVT_EOT && code != IPA_GSI_EVT_EOB) {
			continue;
		}
		if (xfer_ptr < r->xfer_pa || xfer_ptr >= r->xfer_pa + r->xfer_len ||
		    (xfer_ptr & 15u) != 0 || len == 0 || len > r->buf_cap) {
			continue;
		}
		uint32_t slot = (uint32_t)((xfer_ptr - r->xfer_pa) / IPA_RX_ELEM);
		unsigned buf_idx = r->slot_buf[slot];
		if (buf_idx >= r->buf_count || !r->buf_busy[buf_idx]) {
			continue;
		}
		uint8_t *buf = r->pool_va + (size_t)buf_idx * r->buf_stride;
		ipa_rx_invalidate((uintptr_t)buf, len);
		(void)feed(buf, len);
		r->buf_busy[buf_idx] = false;
		r->posted--;
		consumed++;
		if (ipa_rx_post(r, buf_idx) == 0) {
			reposted = true;
		}
	}
	if (reposted) {
		annibale_gsi_ch_doorbell(r->ch_id, r->xfer_wp);
	}
	if (recycled) {
		annibale_gsi_ev_doorbell(r->evt_id, r->evt_wp);
	}
	return consumed;
}

#endif /* _ANNIBALE_IPA_RX_POLL_INC_ */
