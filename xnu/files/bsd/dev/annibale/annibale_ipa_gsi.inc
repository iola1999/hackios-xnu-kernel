#ifndef _ANNIBALE_IPA_GSI_INC_
#define _ANNIBALE_IPA_GSI_INC_

/*
 * GSI 5.5 register transport for the IPA AP execution environment (EE 0).
 *
 * Offsets and field layouts are the GSI_VER_5_5 entries of the vendor gsihal register table
 * (drivers/platform/msm/gsi/gsihal/gsihal_reg.c, LA.VENDOR.15.4.0.r1-15000-pakala.0), resolved for
 * EE 0. Channel/event allocation follows gsi_alloc_ap_channel()/gsi_alloc_evt_ring(): write the
 * ALLOCATE command, wait for the hardware to raise the channel/event state to ALLOCATED, then program
 * the context and prime the ring. The AP WAN pipes use GPI protocol, 16-byte elements, direct
 * doorbell mode (ipa_gsi_setup_transfer_ring(), ipa_dp.c). This file is the register/state layer; DMA
 * ring storage and the IPA endpoint/modem handshake that actually steer packets are owned above it.
 */

#define GSI_REG_CFG                     0x0000u
#define GSI_REG_MCS_CFG                 0xb000u
#define GSI_REG_CH_CMD                  0x25008u
#define GSI_REG_EV_CH_CMD               0x25010u
#define GSI_REG_CNTXT_TYPE_IRQ          0x25080u
#define GSI_REG_SRC_GSI_CH_IRQ          0x12090u
#define GSI_REG_SRC_EV_CH_IRQ           0x12094u
#define GSI_REG_SRC_GSI_CH_IRQ_CLR      0x120a0u
#define GSI_REG_SRC_EV_CH_IRQ_CLR       0x120a4u
#define GSI_REG_CNTXT_SCRATCH_0         0x25400u
#define GSI_REG_CH_CNTXT_0(k)           (0x14000u + 0x80u * (k))
#define GSI_REG_CH_CNTXT_1(k)           (0x14004u + 0x80u * (k))
#define GSI_REG_CH_CNTXT_2(k)           (0x14008u + 0x80u * (k))
#define GSI_REG_CH_CNTXT_3(k)           (0x1400cu + 0x80u * (k))
#define GSI_REG_CH_QOS(k)               (0x14048u + 0x80u * (k))
#define GSI_REG_EV_CNTXT_0(k)           (0x1c000u + 0x80u * (k))
#define GSI_REG_EV_CNTXT_1(k)           (0x1c004u + 0x80u * (k))
#define GSI_REG_EV_CNTXT_2(k)           (0x1c008u + 0x80u * (k))
#define GSI_REG_EV_CNTXT_3(k)           (0x1c00cu + 0x80u * (k))
#define GSI_REG_EV_CNTXT_4(k)           (0x1c010u + 0x80u * (k))
#define GSI_REG_EV_CNTXT_5(k)           (0x1c014u + 0x80u * (k))
#define GSI_REG_EV_CNTXT_8(k)           (0x1c020u + 0x80u * (k))
#define GSI_REG_CH_DOORBELL_0(k)        (0x24000u + 0x8u * (k))
#define GSI_REG_CH_DOORBELL_1(k)        (0x24004u + 0x8u * (k))
#define GSI_REG_EV_DOORBELL_0(k)        (0x24800u + 0x8u * (k))
#define GSI_REG_EV_DOORBELL_1(k)        (0x24804u + 0x8u * (k))

/* GSI_GSI_CFG fields (gsi_enable_fw(): enable + double MCS clock, MCS off on >= 1.2). */
#define GSI_CFG_GSI_ENABLE              (1u << 0)
#define GSI_CFG_DOUBLE_MCS_CLK_FREQ     (1u << 2)
/* CH_CMD / EV_CH_CMD: opcode in bits 31:24, channel id in bits 7:0. */
#define GSI_CMD_ALLOCATE                0x00u
#define GSI_CMD_START                   0x01u
#define GSI_CMD(op, ch)                 (((uint32_t)(op) << 24) | ((ch) & 0xffu))
/* CNTXT_0 chstate (bits 23:20); ALLOCATED=1, STARTED=2. */
#define GSI_CHSTATE_SHIFT               20u
#define GSI_CHSTATE_MASK                0xfu
#define GSI_STATE_ALLOCATED             1u
#define GSI_STATE_STARTED               2u
/* CH_k_CNTXT_0 (v3.0+): protocol bits 6:0, direction bit 7, EE bits 11:8, chid bits 19:12. */
#define GSI_CH0_PROT_GPI                0x2u
#define GSI_CH0_DIR_TO_GSI              (1u << 7)
#define GSI_CH0_ELEMENT_16B             (16u << 24)
/* CH_k_CNTXT_1 (v3.0+): ring length bits 23:0, erindex bits 31:24. */
#define GSI_CH1_ERINDEX_SHIFT           24u
/* EV_CH_k_CNTXT_0 (v3.0+): chtype bits 6:0, intype bit 7, element size bits 31:24. */
#define GSI_EV0_CHTYPE_GPI_EV           0x2u
#define GSI_EV0_INTYPE_IRQ              (1u << 7)
#define GSI_EV0_ELEMENT_16B             (16u << 24)
/* QOS: use_db_eng direct mode (0), max_prefetch one segment (0), db_in_bytes bit 24 (v2.9+). */
#define GSI_QOS_DB_IN_BYTES             (1u << 24)

#define IPA_GSI_AP_EE                   0u
#define IPA_GSI_WAN_TX_CH               11u
#define IPA_GSI_WAN_RX_CH               1u
#define IPA_GSI_RING_ALLOC_POLLS        2000u

/* Register accessors; the host fixture substitutes a simulated register file. */
#ifndef IPA_GSI_HOST_TEST
static vm_offset_t ipa_gsi_vbase;
static uint32_t
ipa_gsi_rd(uint32_t off)
{
	uint32_t v = *(volatile uint32_t *)(ipa_gsi_vbase + off);
	__builtin_arm_dsb(0xf);
	return v;
}
static void
ipa_gsi_wr(uint32_t off, uint32_t v)
{
	__builtin_arm_dsb(0xf);
	*(volatile uint32_t *)(ipa_gsi_vbase + off) = v;
	__builtin_arm_dsb(0xf);
}
#else
uint32_t ipa_gsi_host_rd(uint32_t off);
void ipa_gsi_host_wr(uint32_t off, uint32_t v);
static uint32_t ipa_gsi_rd(uint32_t off) { return ipa_gsi_host_rd(off); }
static void ipa_gsi_wr(uint32_t off, uint32_t v) { ipa_gsi_host_wr(off, v); }
#endif

/* Enable the GSI block and its MCS clock after IPA power and firmware are up. */
static void
annibale_gsi_enable(void)
{
	ipa_gsi_wr(GSI_REG_MCS_CFG, 1u);
	ipa_gsi_wr(GSI_REG_CFG, GSI_CFG_GSI_ENABLE | GSI_CFG_DOUBLE_MCS_CLK_FREQ);
}

static uint32_t
annibale_gsi_chstate(uint32_t cntxt0_off)
{
	return (ipa_gsi_rd(cntxt0_off) >> GSI_CHSTATE_SHIFT) & GSI_CHSTATE_MASK;
}

/*
 * Allocate an event ring: ALLOCATE command, wait for ALLOCATED, then program the context and prime
 * the write pointer to the last element. Returns 0 on success, EBUSY on timeout, EINVAL on bad id.
 */
static int
annibale_gsi_evt_ring_alloc(unsigned ring, uint64_t base_pa, uint32_t ring_len)
{
	uint32_t cntxt0 = GSI_REG_EV_CNTXT_0(ring);

	if (ring >= 31u || ring_len == 0 || (ring_len & 15u) != 0) {
		return EINVAL;
	}
	ipa_gsi_wr(GSI_REG_EV_CH_CMD, GSI_CMD(GSI_CMD_ALLOCATE, ring));
	for (unsigned i = 0; i < IPA_GSI_RING_ALLOC_POLLS; i++) {
		if (annibale_gsi_chstate(cntxt0) == GSI_STATE_ALLOCATED) {
			break;
		}
		if (i + 1u == IPA_GSI_RING_ALLOC_POLLS) {
			return EBUSY;
		}
	}
	ipa_gsi_wr(cntxt0, GSI_EV0_CHTYPE_GPI_EV | GSI_EV0_INTYPE_IRQ | GSI_EV0_ELEMENT_16B);
	ipa_gsi_wr(GSI_REG_EV_CNTXT_1(ring), ring_len);
	ipa_gsi_wr(GSI_REG_EV_CNTXT_2(ring), (uint32_t)(base_pa & 0xffffffffu));
	ipa_gsi_wr(GSI_REG_EV_CNTXT_3(ring), (uint32_t)(base_pa >> 32));
	/* int_modt/int_modc left 0: no moderation for the first observation round. */
	ipa_gsi_wr(GSI_REG_EV_CNTXT_8(ring), 0);
	/* Prime: write pointer to the last element, MSB before LSB (gsi_prime_evt_ring()). */
	uint64_t wp = base_pa + (ring_len - 16u);
	ipa_gsi_wr(GSI_REG_EV_DOORBELL_1(ring), (uint32_t)(wp >> 32));
	ipa_gsi_wr(GSI_REG_EV_DOORBELL_0(ring), (uint32_t)(wp & 0xffffffffu));
	return 0;
}

/*
 * Allocate a WAN channel: ALLOCATE command, wait for ALLOCATED, then program the context. dir_to_gsi
 * selects the AP transmit direction; erindex binds the completion event ring.
 */
static int
annibale_gsi_channel_alloc(unsigned ch, bool dir_to_gsi, unsigned erindex,
    uint64_t base_pa, uint32_t ring_len)
{
	uint32_t cntxt0 = GSI_REG_CH_CNTXT_0(ch);
	uint32_t ch0;

	if (ch >= 36u || ring_len == 0 || (ring_len & 15u) != 0 || erindex >= 31u) {
		return EINVAL;
	}
	ipa_gsi_wr(GSI_REG_CH_CMD, GSI_CMD(GSI_CMD_ALLOCATE, ch));
	for (unsigned i = 0; i < IPA_GSI_RING_ALLOC_POLLS; i++) {
		if (annibale_gsi_chstate(cntxt0) == GSI_STATE_ALLOCATED) {
			break;
		}
		if (i + 1u == IPA_GSI_RING_ALLOC_POLLS) {
			return EBUSY;
		}
	}
	ch0 = GSI_CH0_PROT_GPI | GSI_CH0_ELEMENT_16B | (IPA_GSI_AP_EE << 8) | (ch << 12);
	if (dir_to_gsi) {
		ch0 |= GSI_CH0_DIR_TO_GSI;
	}
	ipa_gsi_wr(cntxt0, ch0);
	ipa_gsi_wr(GSI_REG_CH_CNTXT_1(ch), (ring_len & 0xffffffu) | (erindex << GSI_CH1_ERINDEX_SHIFT));
	ipa_gsi_wr(GSI_REG_CH_CNTXT_2(ch), (uint32_t)(base_pa & 0xffffffffu));
	ipa_gsi_wr(GSI_REG_CH_CNTXT_3(ch), (uint32_t)(base_pa >> 32));
	ipa_gsi_wr(GSI_REG_CH_QOS(ch), GSI_QOS_DB_IN_BYTES);
	return 0;
}

/* Ring the channel doorbell with a new write pointer (MSB then LSB). */
static void
annibale_gsi_ch_doorbell(unsigned ch, uint64_t wp)
{
	ipa_gsi_wr(GSI_REG_CH_DOORBELL_1(ch), (uint32_t)(wp >> 32));
	ipa_gsi_wr(GSI_REG_CH_DOORBELL_0(ch), (uint32_t)(wp & 0xffffffffu));
}

/* Ring the event-ring doorbell to return consumed elements (MSB then LSB). */
static void
annibale_gsi_ev_doorbell(unsigned ring, uint64_t wp)
{
	ipa_gsi_wr(GSI_REG_EV_DOORBELL_1(ring), (uint32_t)(wp >> 32));
	ipa_gsi_wr(GSI_REG_EV_DOORBELL_0(ring), (uint32_t)(wp & 0xffffffffu));
}

/*
 * Start an allocated WAN channel: START command, wait for STARTED, then prime the doorbell write
 * pointer to the ring base (gsi_start_channel()). Hardware only consumes TREs once STARTED.
 */
static int
annibale_gsi_channel_start(unsigned ch, uint64_t base_pa)
{
	if (ch >= 36u) {
		return EINVAL;
	}
	ipa_gsi_wr(GSI_REG_CH_CMD, GSI_CMD(GSI_CMD_START, ch));
	for (unsigned i = 0; i < IPA_GSI_RING_ALLOC_POLLS; i++) {
		if (annibale_gsi_chstate(GSI_REG_CH_CNTXT_0(ch)) == GSI_STATE_STARTED) {
			break;
		}
		if (i + 1u == IPA_GSI_RING_ALLOC_POLLS) {
			return EBUSY;
		}
	}
	annibale_gsi_ch_doorbell(ch, base_pa);
	return 0;
}

#endif /* _ANNIBALE_IPA_GSI_INC_ */
