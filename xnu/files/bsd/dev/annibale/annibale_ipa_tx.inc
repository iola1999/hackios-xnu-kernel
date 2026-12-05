#ifndef _ANNIBALE_IPA_TX_INC_
#define _ANNIBALE_IPA_TX_INC_

/*
 * GSI WAN transmit transport. The QMAP tx callback borrows the caller's frame only until it
 * returns, so submit copies the frame into a transport-owned DMA buffer, posts a data TRE on the
 * AP transmit channel (APPS_WAN_PROD, ep 2 / ch 11) and rings the doorbell. Hardware owns the
 * buffer until its GPI completion event arrives; the shared event-ring poll calls ipa_tx_complete()
 * to recycle it. Stop forbids new submit and reports the outstanding DMA count so the caller can
 * wait for completion before tearing the transport down. TRE layout is the vendor gsi_tre
 * (buffer_ptr@0, buf_len@8, flags@12 EOB|EOT, re_type@14 = GSI_RE_XFER).
 */

#define IPA_TX_ELEM             16u
#define IPA_TX_TRE_FLAGS        0x300u  /* EOT | EOB: one completion event per transmitted buffer */
#define IPA_TX_RE_XFER          0x2u

struct ipa_tx_ring {
	uint8_t *xfer_va;               /* transmit transfer ring storage */
	uint64_t xfer_pa;
	uint32_t xfer_len;
	unsigned ch_id;
	uint64_t xfer_wp;               /* software post position (absolute ring address) */
	uint8_t *pool_va;               /* transport-owned DMA buffer pool */
	uint64_t pool_pa;
	uint32_t buf_stride;
	uint32_t buf_cap;
	unsigned buf_count;
	uint16_t *slot_buf;             /* [xfer_len / 16] TRE slot -> pool buffer index */
	bool *buf_busy;                 /* [buf_count] buffer owned by hardware */
	unsigned inflight;              /* buffers posted but not yet completed */
	bool stopped;                   /* set on teardown: refuse new submit */
};

static int
ipa_tx_ring_reset(struct ipa_tx_ring *t)
{
	if (t->xfer_va == NULL || t->pool_va == NULL || t->slot_buf == NULL ||
	    t->buf_busy == NULL || t->xfer_len == 0 || (t->xfer_len & 15u) != 0 ||
	    t->buf_count == 0 || t->buf_stride < t->buf_cap || t->buf_cap == 0) {
		return EINVAL;
	}
	t->xfer_wp = t->xfer_pa;
	t->inflight = 0;
	t->stopped = false;
	for (uint32_t i = 0; i < t->xfer_len / IPA_TX_ELEM; i++) {
		t->slot_buf[i] = 0;
	}
	for (unsigned i = 0; i < t->buf_count; i++) {
		t->buf_busy[i] = false;
	}
	return 0;
}

/*
 * Copy one QMAP frame into a free transport buffer and post it. Returns 0 once hardware owns the
 * copy (the caller may free its frame), EPIPE after stop, EMSGSIZE when over capacity, EBUSY when
 * every buffer is still in flight. The doorbell is rung once per submit.
 */
static int
ipa_tx_submit(struct ipa_tx_ring *t, const uint8_t *frame, size_t len)
{
	if (t->stopped) {
		return EPIPE;
	}
	if (frame == NULL || len == 0 || len > t->buf_cap) {
		return EMSGSIZE;
	}
	unsigned buf = t->buf_count;
	for (unsigned i = 0; i < t->buf_count; i++) {
		if (!t->buf_busy[i]) {
			buf = i;
			break;
		}
	}
	if (buf == t->buf_count) {
		return EBUSY;
	}
	uint8_t *dst = t->pool_va + (size_t)buf * t->buf_stride;
	memcpy(dst, frame, len);
#ifndef IPA_GSI_HOST_TEST
	/* Clean the copied frame to the point of coherency before hardware reads it. */
	__builtin_arm_dsb(0xf);
	for (uintptr_t line = (uintptr_t)dst & ~(uintptr_t)63; line < (uintptr_t)dst + len; line += 64) {
		__asm__ volatile("dc cvac, %0" :: "r"(line) : "memory");
	}
	__builtin_arm_dsb(0xf);
#endif
	uint32_t slot = (uint32_t)((t->xfer_wp - t->xfer_pa) / IPA_TX_ELEM);
	uint8_t *tre = t->xfer_va + (size_t)slot * IPA_TX_ELEM;
	uint64_t buf_pa = t->pool_pa + (uint64_t)buf * t->buf_stride;
	uint16_t tlen = (uint16_t)len;
	uint16_t flags = IPA_TX_TRE_FLAGS;

	memset(tre, 0, IPA_TX_ELEM);
	memcpy(tre + 0, &buf_pa, 8);
	memcpy(tre + 8, &tlen, 2);
	memcpy(tre + 12, &flags, 2);
	tre[14] = IPA_TX_RE_XFER;
	t->slot_buf[slot] = (uint16_t)buf;
	t->buf_busy[buf] = true;
	t->inflight++;
	t->xfer_wp += IPA_TX_ELEM;
	if (t->xfer_wp == t->xfer_pa + t->xfer_len) {
		t->xfer_wp = t->xfer_pa;
	}
	annibale_gsi_ch_doorbell(t->ch_id, t->xfer_wp);
	return 0;
}

/* Recycle the buffer whose TRE completed at xfer_ptr (a ring address). Returns 1 if one freed. */
static unsigned
ipa_tx_complete(struct ipa_tx_ring *t, uint64_t xfer_ptr)
{
	if (xfer_ptr < t->xfer_pa || xfer_ptr >= t->xfer_pa + t->xfer_len ||
	    (xfer_ptr & 15u) != 0) {
		return 0;
	}
	uint32_t slot = (uint32_t)((xfer_ptr - t->xfer_pa) / IPA_TX_ELEM);
	unsigned buf = t->slot_buf[slot];
	if (buf >= t->buf_count || !t->buf_busy[buf]) {
		return 0;
	}
	t->buf_busy[buf] = false;
	if (t->inflight != 0) {
		t->inflight--;
	}
	return 1;
}

/* Forbid new submit; returns the DMA count still outstanding so the caller can wait it out. */
static unsigned
ipa_tx_stop(struct ipa_tx_ring *t)
{
	t->stopped = true;
	return t->inflight;
}

#endif /* _ANNIBALE_IPA_TX_INC_ */
