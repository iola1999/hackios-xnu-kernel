#ifndef _ANNIBALE_IPA_EP_INC_
#define _ANNIBALE_IPA_EP_INC_

/*
 * IPA 5.5 endpoint init register layer. Offsets and field layouts are the IPA_HW_v5_5 entries of the
 * vendor ipahal register table (drivers/platform/msm/ipa/ipa_v3/ipahal/ipahal_reg.c,
 * LA.VENDOR.15.4.0.r1-15000-pakala.0): per-endpoint block base 0x1000, stride 0x80, n = 0..30.
 * Field packing follows ipareg_construct_endp_init_{ctrl,mode,hdr,hdr_ext,aggr}_n_* and the masks in
 * ipahal_reg_i.h; IPA_SETFIELD_IN_REG ORs (val << shift) & mask into a zeroed word.
 *
 * This file is the register mechanics only: it packs a caller-supplied endpoint configuration and
 * writes it. The configuration values that steer WAN packets (mode destination, QMAP header format,
 * aggregation limits, routing/filter tables) come from the modem IPA-QMI handshake and the confirmed
 * RX format, and the IPA register base (ipa_mem_base + ipa_reg_base_ofst) is a device-confirmation
 * item distinct from the GSI base. The rd/wr ops are injected so the packing is host-testable now;
 * the device op stays gated until those contracts are confirmed (see annibale_ipa_data.inc).
 */

#define IPA_EP_CTRL(n)              (0x1000u + 0x80u * (n))
#define IPA_EP_CTRL_SCND(n)         (0x1004u + 0x80u * (n))
#define IPA_EP_HDR(n)               (0x1010u + 0x80u * (n))
#define IPA_EP_HDR_EXT(n)           (0x1014u + 0x80u * (n))
#define IPA_EP_HDR_METADATA_MASK(n) (0x1018u + 0x80u * (n))
#define IPA_EP_HDR_METADATA(n)      (0x101cu + 0x80u * (n))
#define IPA_EP_MODE(n)              (0x1020u + 0x80u * (n))
#define IPA_EP_AGGR(n)              (0x1024u + 0x80u * (n))
#define IPA_EP_MAX                  31u     /* IPAHAL reg table n_max = 30, count 31 */

/* WAN endpoint mapping: P13 §6, ipa_utils.c ipa3_ep_mapping[IPA_HW_v5_5 row 22]. */
#define IPA_EP_WAN_TX               2u      /* APPS_WAN_PROD,      GSI ch 11, EE 0 */
#define IPA_EP_WAN_RX               24u     /* APPS_WAN_CONS,      GSI ch 1,  EE 0 */
#define IPA_EP_WAN_COAL_RX          23u     /* APPS_WAN_COAL_CONS, GSI ch 4,  EE 0 */
#define IPA_EP_CMD_TX               14u     /* APPS_CMD_PROD,      GSI ch 12, EE 0 */

/* CTRL_n: ENDP_DELAY bit 1 (0 = run, 1 = delayed). ENDP_SUSPEND is not used by this path. */
#define IPA_EP_CTRL_DELAY_BMSK      0x2u
#define IPA_EP_CTRL_DELAY_SHFT      1u
/* MODE_n (v5_0 construct): mode bits 2:0, destination pipe index bits 11:4. */
#define IPA_EP_MODE_MODE_BMSK       0x7u
#define IPA_EP_MODE_MODE_SHFT       0u
#define IPA_EP_MODE_DST_BMSK        0xff0u
#define IPA_EP_MODE_DST_SHFT        4u
/* HDR_n (v4_5 masks): hdr_len and hdr_ofst_metadata each split into a 6-bit LSB and 2-bit MSB. */
#define IPA_EP_HDR_LEN_BMSK         0x3fu
#define IPA_EP_HDR_LEN_SHFT         0u
#define IPA_EP_HDR_LEN_MSB_BMSK     0x30000000u
#define IPA_EP_HDR_LEN_MSB_SHFT     28u
#define IPA_EP_HDR_META_VALID_BMSK  0x40u
#define IPA_EP_HDR_META_VALID_SHFT  6u
#define IPA_EP_HDR_META_BMSK        0x1f80u
#define IPA_EP_HDR_META_SHFT        7u
#define IPA_EP_HDR_META_MSB_BMSK    0xc0000000u
#define IPA_EP_HDR_META_MSB_SHFT    30u
#define IPA_EP_HDR_CONST_LEN_BMSK   0x7e000u
#define IPA_EP_HDR_CONST_LEN_SHFT   13u
#define IPA_EP_HDR_PKT_VALID_BMSK   0x80000u
#define IPA_EP_HDR_PKT_VALID_SHFT   19u
#define IPA_EP_HDR_PKT_BMSK         0x3f00000u
#define IPA_EP_HDR_PKT_SHFT         20u
#define IPA_EP_HDR_INC_DEAGG_BMSK   0x8000000u
#define IPA_EP_HDR_INC_DEAGG_SHFT   27u
/* AGGR_n (v4_5 masks + v5_5 coal_l2). */
#define IPA_EP_AGGR_EN_BMSK         0x3u
#define IPA_EP_AGGR_EN_SHFT         0u
#define IPA_EP_AGGR_TYPE_BMSK       0x1cu
#define IPA_EP_AGGR_TYPE_SHFT       2u
#define IPA_EP_AGGR_BYTE_BMSK       0x7e0u
#define IPA_EP_AGGR_BYTE_SHFT       5u
#define IPA_EP_AGGR_TIME_BMSK       0x1f000u
#define IPA_EP_AGGR_TIME_SHFT       12u
#define IPA_EP_AGGR_PKT_BMSK        0x7e0000u
#define IPA_EP_AGGR_PKT_SHFT        17u
#define IPA_EP_AGGR_SW_EOF_BMSK     0x800000u
#define IPA_EP_AGGR_SW_EOF_SHFT     23u
#define IPA_EP_AGGR_FORCE_BMSK      0x1000000u
#define IPA_EP_AGGR_FORCE_SHFT      24u
#define IPA_EP_AGGR_HARD_BYTE_BMSK  0x4000000u
#define IPA_EP_AGGR_HARD_BYTE_SHFT  26u
#define IPA_EP_AGGR_GRAN_BMSK       0x8000000u
#define IPA_EP_AGGR_GRAN_SHFT       27u
#define IPA_EP_AGGR_COAL_L2_BMSK    0x10000000u
#define IPA_EP_AGGR_COAL_L2_SHFT    28u

#define IPA_EP_SET(val, field, shft, bmsk) ((uint32_t)(val) | (((uint32_t)(field) << (shft)) & (bmsk)))

struct ipa_ep_ops {
	uint32_t (*rd)(uint32_t off);
	void (*wr)(uint32_t off, uint32_t val);
};

struct ipa_ep_hdr_cfg {
	uint16_t hdr_len;                 /* total header length, 8-bit split 6+2 */
	uint16_t hdr_ofst_metadata;       /* metadata offset in header, 8-bit split 6+2 */
	uint8_t hdr_additional_const_len;
	uint8_t hdr_ofst_pkt_size;
	bool hdr_ofst_metadata_valid;
	bool hdr_ofst_pkt_size_valid;
	bool hdr_len_inc_deagg_hdr;
};

struct ipa_ep_hdr_ext_cfg {
	uint8_t len_or_pad_offset;
	uint8_t pad_to_alignment;
	uint8_t bytes_to_remove;
	bool little_endian;
	bool len_or_pad_valid;
	bool total_len;                   /* false: field holds padding length */
	bool payload_len_inc_padding;
	bool bytes_to_remove_valid;
};

struct ipa_ep_aggr_cfg {
	uint8_t aggr_en;                  /* 0 disabled, 1 enabled, 2 bypass */
	uint8_t aggr_type;
	uint8_t byte_limit;
	uint8_t time_limit;
	uint8_t pkt_limit;
	bool sw_eof_active;
	bool force_close;
	bool hard_byte_limit_en;
	bool gran_sel;
	bool coal_l2;
};

struct ipa_ep_cfg {
	unsigned ep;
	uint8_t mode;
	uint8_t dst_pipe;
	struct ipa_ep_hdr_cfg hdr;
	struct ipa_ep_hdr_ext_cfg hdr_ext;
	uint32_t hdr_metadata;
	uint32_t hdr_metadata_mask;
	struct ipa_ep_aggr_cfg aggr;
	bool enable;                      /* true: CTRL delay 0 (run); false: delay 1 */
};

static uint32_t
ipa_ep_mode_val(uint8_t mode, uint8_t dst_pipe)
{
	uint32_t v = 0;
	v = IPA_EP_SET(v, mode, IPA_EP_MODE_MODE_SHFT, IPA_EP_MODE_MODE_BMSK);
	v = IPA_EP_SET(v, dst_pipe, IPA_EP_MODE_DST_SHFT, IPA_EP_MODE_DST_BMSK);
	return v;
}

static uint32_t
ipa_ep_hdr_val(const struct ipa_ep_hdr_cfg *h)
{
	uint32_t v = 0;
	v = IPA_EP_SET(v, h->hdr_len & 0x3fu, IPA_EP_HDR_LEN_SHFT, IPA_EP_HDR_LEN_BMSK);
	v = IPA_EP_SET(v, h->hdr_len >> 6, IPA_EP_HDR_LEN_MSB_SHFT, IPA_EP_HDR_LEN_MSB_BMSK);
	v = IPA_EP_SET(v, h->hdr_ofst_metadata_valid, IPA_EP_HDR_META_VALID_SHFT, IPA_EP_HDR_META_VALID_BMSK);
	v = IPA_EP_SET(v, h->hdr_ofst_metadata & 0x3fu, IPA_EP_HDR_META_SHFT, IPA_EP_HDR_META_BMSK);
	v = IPA_EP_SET(v, h->hdr_ofst_metadata >> 6, IPA_EP_HDR_META_MSB_SHFT, IPA_EP_HDR_META_MSB_BMSK);
	v = IPA_EP_SET(v, h->hdr_additional_const_len, IPA_EP_HDR_CONST_LEN_SHFT, IPA_EP_HDR_CONST_LEN_BMSK);
	v = IPA_EP_SET(v, h->hdr_ofst_pkt_size_valid, IPA_EP_HDR_PKT_VALID_SHFT, IPA_EP_HDR_PKT_VALID_BMSK);
	v = IPA_EP_SET(v, h->hdr_ofst_pkt_size, IPA_EP_HDR_PKT_SHFT, IPA_EP_HDR_PKT_BMSK);
	v = IPA_EP_SET(v, h->hdr_len_inc_deagg_hdr, IPA_EP_HDR_INC_DEAGG_SHFT, IPA_EP_HDR_INC_DEAGG_BMSK);
	return v;
}

static uint32_t
ipa_ep_hdr_ext_val(const struct ipa_ep_hdr_cfg *h, const struct ipa_ep_hdr_ext_cfg *ext)
{
	/* IPA 5.5 uses the v5.0 layout; HDR carries the low six bits of each split field. */
	return (uint32_t)!ext->little_endian |
	       (uint32_t)ext->len_or_pad_valid << 1 |
	       (uint32_t)ext->total_len << 2 |
	       (uint32_t)ext->payload_len_inc_padding << 3 |
	       (uint32_t)(ext->len_or_pad_offset & 0x3fu) << 4 |
	       (uint32_t)(ext->pad_to_alignment & 0xfu) << 10 |
	       (uint32_t)(ext->len_or_pad_offset >> 6) << 16 |
	       (uint32_t)(h->hdr_ofst_pkt_size >> 6) << 18 |
	       (uint32_t)(h->hdr_additional_const_len >> 6) << 20 |
	       (uint32_t)ext->bytes_to_remove_valid << 22 |
	       (uint32_t)ext->bytes_to_remove << 24;
}

static uint32_t
ipa_ep_aggr_val(const struct ipa_ep_aggr_cfg *a)
{
	const uint32_t max_bytes = IPA_EP_AGGR_BYTE_BMSK >> IPA_EP_AGGR_BYTE_SHFT;
	const uint32_t max_pkts = IPA_EP_AGGR_PKT_BMSK >> IPA_EP_AGGR_PKT_SHFT;
	uint32_t bytes = a->byte_limit > max_bytes ? max_bytes : a->byte_limit;
	uint32_t pkts = a->pkt_limit > max_pkts ? max_pkts : a->pkt_limit;
	uint32_t v = 0;
	v = IPA_EP_SET(v, a->aggr_en, IPA_EP_AGGR_EN_SHFT, IPA_EP_AGGR_EN_BMSK);
	v = IPA_EP_SET(v, a->aggr_type, IPA_EP_AGGR_TYPE_SHFT, IPA_EP_AGGR_TYPE_BMSK);
	v = IPA_EP_SET(v, bytes, IPA_EP_AGGR_BYTE_SHFT, IPA_EP_AGGR_BYTE_BMSK);
	v = IPA_EP_SET(v, a->time_limit, IPA_EP_AGGR_TIME_SHFT, IPA_EP_AGGR_TIME_BMSK);
	v = IPA_EP_SET(v, pkts, IPA_EP_AGGR_PKT_SHFT, IPA_EP_AGGR_PKT_BMSK);
	v = IPA_EP_SET(v, a->sw_eof_active, IPA_EP_AGGR_SW_EOF_SHFT, IPA_EP_AGGR_SW_EOF_BMSK);
	v = IPA_EP_SET(v, a->force_close, IPA_EP_AGGR_FORCE_SHFT, IPA_EP_AGGR_FORCE_BMSK);
	v = IPA_EP_SET(v, a->hard_byte_limit_en, IPA_EP_AGGR_HARD_BYTE_SHFT, IPA_EP_AGGR_HARD_BYTE_BMSK);
	v = IPA_EP_SET(v, a->gran_sel, IPA_EP_AGGR_GRAN_SHFT, IPA_EP_AGGR_GRAN_BMSK);
	v = IPA_EP_SET(v, a->coal_l2, IPA_EP_AGGR_COAL_L2_SHFT, IPA_EP_AGGR_COAL_L2_BMSK);
	return v;
}

/*
 * Program one endpoint while held, then release CTRL last. Returns 0 on success or EINVAL for
 * missing ops or an invalid endpoint. The caller supplies the negotiated format.
 */
static int
ipa_ep_apply(const struct ipa_ep_ops *ops, const struct ipa_ep_cfg *cfg)
{
	if (ops == NULL || ops->wr == NULL || cfg == NULL || cfg->ep >= IPA_EP_MAX) {
		return EINVAL;
	}
	unsigned n = cfg->ep;
	ops->wr(IPA_EP_CTRL(n), IPA_EP_CTRL_DELAY_BMSK);   /* hold while configuring */
	ops->wr(IPA_EP_MODE(n), ipa_ep_mode_val(cfg->mode, cfg->dst_pipe));
	ops->wr(IPA_EP_HDR(n), ipa_ep_hdr_val(&cfg->hdr));
	ops->wr(IPA_EP_HDR_EXT(n), ipa_ep_hdr_ext_val(&cfg->hdr, &cfg->hdr_ext));
	ops->wr(IPA_EP_HDR_METADATA_MASK(n), cfg->hdr_metadata_mask);
	ops->wr(IPA_EP_HDR_METADATA(n), cfg->hdr_metadata);
	ops->wr(IPA_EP_AGGR(n), ipa_ep_aggr_val(&cfg->aggr));
	ops->wr(IPA_EP_CTRL(n), cfg->enable ? 0u : IPA_EP_CTRL_DELAY_BMSK);
	return 0;
}

#endif /* _ANNIBALE_IPA_EP_INC_ */
