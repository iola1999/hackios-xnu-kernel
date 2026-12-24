/*
 * SM8750 Iris VPU 3.5 VP9 and AV1 internal buffer sizing (included by
 * annibale_iris_hfi.c). Formulas match Linux iris_vpu_buffer.c (4 VPP pipes).
 */
static inline uint64_t
iris_align64(uint64_t v, uint64_t a)
{
	return (v + a - 1ULL) & ~(a - 1ULL);
}

static inline uint64_t
iris_max64(uint64_t a, uint64_t b)
{
	return a > b ? a : b;
}

static uint32_t
iris_av1_ibc_size(uint32_t w, uint32_t h)
{
	uint64_t half_h = ((uint64_t)h + 1ULL) >> 1;
	uint64_t ibc8 =
	    iris_align64(iris_align64(w, 128u) * iris_align64(h, 32u), 4096u) +
	    iris_align64(iris_align64(w, 128u) * iris_align64(half_h, 32u), 4096u) +
	    iris_align64(iris_align64(((uint64_t)w + 31u) / 32u, 64u) *
	        iris_align64(((uint64_t)h + 7u) / 8u, 16u), 4096u) +
	    iris_align64(iris_align64(((((uint64_t)w + 1u) >> 1) + 15u) / 16u, 64u) *
	        iris_align64((half_h + 7u) / 8u, 16u), 4096u);
	uint64_t y_stride10 = iris_align64(iris_align64(w, 192u) * 4ULL / 3ULL, 256u);
	uint64_t ibc10 =
	    iris_align64(y_stride10 * iris_align64(h, 16u), 4096u) +
	    iris_align64(y_stride10 * iris_align64(half_h, 16u), 4096u) +
	    iris_align64(iris_align64(((uint64_t)w + 47u) / 48u, 64u) *
	        iris_align64(((uint64_t)h + 3u) / 4u, 16u), 4096u) +
	    iris_align64(iris_align64(((((uint64_t)w + 1u) >> 1) + 23u) / 24u, 64u) *
	        iris_align64((half_h + 3u) / 4u, 16u), 4096u);
	return (uint32_t)iris_align64(iris_max64(ibc8, ibc10), 65536u);
}

static uint32_t
iris_av1_comv_size(uint32_t w, uint32_t h, uint32_t count)
{
	uint64_t lcu64 = (((uint64_t)w + 63u) / 64u) * (((uint64_t)h + 63u) / 64u) * 512ULL;
	uint64_t lcu128 = (((uint64_t)w + 127u) / 128u) * (((uint64_t)h + 127u) / 128u) * 2816ULL;
	uint64_t frame = 2ULL * iris_align64(iris_max64(lcu64, lcu128), 256u);
	return (uint32_t)iris_align64(frame * count, 65536u);
}

static void
iris_vp9_sizes(uint32_t w, uint32_t h, uint32_t yuv, uint32_t vpss, uint32_t sizes[6])
{
	uint64_t bin = (iris_align64(yuv / 4u, 256u) + iris_align64((yuv * 3u) / 4u, 256u)) * 4ULL;
	uint64_t fe_left = iris_max64((((uint64_t)h + 15u) >> 4) * 64u,
	    iris_max64((((uint64_t)h + 31u) >> 5) * 64u, (((uint64_t)h + 63u) >> 6) * 64u));
	uint64_t se_left = iris_max64((((uint64_t)h + 15u) >> 4) * 16u,
	    iris_max64((((uint64_t)h + 31u) >> 5) * 16u, (((uint64_t)h + 63u) >> 6) * 16u));
	uint64_t w64 = iris_align64(iris_align64(w, 8u), 64u);
	uint64_t fe_top_ctrl = (iris_align64(w, 64u) + 8u) * 20u;
	uint64_t se_top_ctrl = (((uint64_t)w + 15u) >> 4) * 64u;
	uint64_t vsp_top = ((w64 >> 6) * 64u * 8u) + 256u;
	uint64_t recon_meta = iris_align64((iris_align64(h, 8u) / 2u) * 64u, 32u);
	uint64_t pe_top = (w64 >> 6) * 176u;
	uint64_t fe_top = (w64 + 8u) * 20u;
	uint64_t qp = (((uint64_t)w + 63u) / 64u) * (((uint64_t)h + 63u) / 64u) * 128u;
	uint64_t line = iris_align64(fe_left, 256u) * 4u + iris_align64(se_left, 256u) * 4u +
	    iris_align64(vsp_top, 256u) + iris_align64(fe_top_ctrl, 256u) +
	    2u * iris_align64(recon_meta, 256u) + iris_align64(se_top_ctrl, 256u) +
	    iris_align64(pe_top, 256u) + iris_align64(fe_top, 256u) + iris_align64(qp, 256u) +
	    vpss + 4096u;
	uint64_t vp9_comv = ((8192ULL + 63ULL) >> 6) * ((4320ULL + 63ULL) >> 6) * 8ULL * 8ULL * 2ULL * 8ULL;
	uint64_t persist = iris_align64(36u * 3840u, 256u) + iris_align64(vp9_comv, 256u) +
	    iris_align64(34u, 256u) + iris_align64(3u * 128u, 256u) +
	    iris_align64(32u * iris_align64(32u * 16u, 32u), 256u) +
	    iris_align64(32u * 6144u, 256u) + 4096u;
	sizes[0] = (uint32_t)iris_align64(bin, 65536u);
	sizes[1] = 0u; /* VP9 keeps COMV in persist */
	sizes[2] = 0u; /* VP9 does not use NON_COMV */
	sizes[3] = (uint32_t)iris_align64(line, 65536u);
	sizes[4] = (uint32_t)iris_align64(persist, 65536u);
}

static void
iris_av1_sizes(uint32_t w, uint32_t h, uint32_t yuv, uint32_t vpss, uint32_t sizes[6])
{
	uint64_t bin = (iris_align64((yuv * 2u) / 4u, 256u) * 2u) * 4ULL;
	uint64_t w128 = iris_align64(w, 128u), h128 = iris_align64(h, 128u);
	uint64_t fe_top_data = w128 * 20u + (w128 / 2u) * 24u;
	uint64_t fe_left_data =
	    32u * (h128 + (h128 / 64u) * 16u) + 16u * (h128 / 2u + (h128 / 64u) * 8u) * 2u +
	    24u * (h128 + (h128 / 64u) * 16u) + 24u * (h128 / 2u + (h128 / 64u) * 12u) * 2u +
	    24u * (h128 + (h128 / 64u) * 16u) + 16u * (h128 + (h128 / 64u) * 16u) +
	    16u * (h128 / 2u + (h128 / 64u) * 12u) * 2u;
	uint64_t fe_top_ctrl = 10u * (((uint64_t)w + 63u) / 64u) * 16u;
	uint64_t fe_left_ctrl = 16u * (h128 / 16u + h128 / 64u) + 3u * 16u * (h128 / 64u);
	uint64_t se_top_ctrl = (((uint64_t)w + 7u) / 8u) * 16u;
	uint64_t se_left_ctrl = iris_max64((((uint64_t)h + 15u) / 16u) * 16u,
	    iris_max64((((uint64_t)h + 31u) / 32u) * 16u, (((uint64_t)h + 63u) / 64u) * 16u));
	uint64_t pe_top = iris_max64((((uint64_t)w + 15u) / 16u) * 96u,
	    iris_max64((((uint64_t)w + 31u) / 32u) * 192u, (((uint64_t)w + 63u) / 64u) * 384u));
	uint64_t vsp_top = iris_max64((((uint64_t)w + 63u) / 64u) * 1280u,
	    (((uint64_t)w + 127u) / 128u) * 2304u);
	uint64_t recon_meta = (iris_align64(h, 8u) / 2u) * 64u;
	uint64_t qp = (((uint64_t)w + 63u) / 64u) * (((uint64_t)h + 63u) / 64u) * 128u;
	uint64_t opbwr8 = (((iris_align64(w, 128u) + 31u) / 32u) + 63u) * 256u;
	uint64_t opbwr10 = (((iris_align64(w, 256u) + 47u) / 48u) + 63u) * 256u;
	uint64_t line_core =
	    iris_align64(fe_top_data, 256u) + iris_align64(fe_top_ctrl, 256u) +
	    iris_align64(fe_left_data, 256u) * 4u + iris_align64(fe_left_ctrl, 256u) * 4u +
	    iris_align64(se_left_ctrl, 256u) * 4u + iris_align64(se_top_ctrl, 256u) +
	    iris_align64(pe_top, 256u) + iris_align64(vsp_top, 256u) +
	    iris_align64(recon_meta, 256u) * 2u + iris_align64(qp, 256u);
	line_core = iris_align64(line_core + iris_max64(opbwr8, opbwr10), 256u);
	uint64_t line = iris_align64((line_core + vpss) * 2u, 256u);
	uint64_t persist = iris_align64(768u * 2u + 512u + 16u * (65536u + 3328u) +
	    16u * (1280u + 2u * 22784u) + 4096u + 512u * 16u, 256u);
	sizes[0] = (uint32_t)iris_align64(bin, 65536u);
	sizes[1] = iris_av1_comv_size(w, h, 11u);
	sizes[2] = 0u; /* AV1 does not use NON_COMV */
	sizes[3] = (uint32_t)iris_align64(line, 65536u);
	sizes[4] = (uint32_t)iris_align64(persist, 65536u);
}

enum {
	PSC_RES, PSC_CROP_LT, PSC_CROP_RB, PSC_DEPTH, PSC_CODED, PSC_MIN_COUNT,
	PSC_POC, PSC_PROFILE, PSC_LEVEL, PSC_TIER, PSC_COLOR, PSC_AV1_FG, PSC_AV1_SB
};

static int
iris_psc_index(uint32_t type)
{
	switch (type) {
	case HFI_PROP_BITSTREAM_RESOLUTION: return PSC_RES;
	case HFI_PROP_CROP_OFFSETS: return PSC_CROP_LT;
	case HFI_PROP_LUMA_CHROMA_BIT_DEPTH: return PSC_DEPTH;
	case HFI_PROP_CODED_FRAMES: return PSC_CODED;
	case HFI_PROP_BUFFER_FW_MIN_OUTPUT_COUNT: return PSC_MIN_COUNT;
	case HFI_PROP_PIC_ORDER_CNT_TYPE: return PSC_POC;
	case HFI_PROP_PROFILE: return PSC_PROFILE;
	case HFI_PROP_LEVEL: return PSC_LEVEL;
	case HFI_PROP_TIER: return PSC_TIER;
	case HFI_PROP_SIGNAL_COLOR_INFO: return PSC_COLOR;
	case HFI_PROP_AV1_FILM_GRAIN_PRESENT: return PSC_AV1_FG;
	case HFI_PROP_AV1_SUPER_BLOCK_ENABLED: return PSC_AV1_SB;
	default: return -1;
	}
}

static void
iris_h264_sizes(uint32_t w, uint32_t h, uint32_t mw, uint32_t mh, uint32_t meta,
    uint32_t qp, uint32_t vpss, uint32_t sizes[6])
{
	uint32_t slices = iris_align(h, 32u) / 16u * 48u;
	if (slices > 1800u) slices = 1800u;
	uint32_t non_comv = iris_align(slices * 128u, 256u) + iris_align(slices * 512u, 256u) + 32u * 2048u;
	uint32_t line = iris_align(640u * iris_align(w, 16u) * 3u, 256u) +
	    iris_align(64u * mw, 256u) + iris_align(64u * mh, 256u) * 4u +
	    iris_align(16u * mw, 256u) + iris_align(16u * mh, 256u) * 4u +
	    iris_align(384u * mw, 256u) + iris_align(128u * mw, 256u) + 2u * meta + qp;
	uint32_t persist = (256u + 32u) * 512u + 3328u * 66u + 32u * 4096u;
	sizes[2] = iris_align(non_comv, 65536u);
	sizes[3] = iris_align(line + vpss, 65536u);
	sizes[4] = iris_align(persist, 65536u);
}

static void
iris_hevc_sizes(uint32_t w, uint32_t h, uint32_t mw, uint32_t meta, uint32_t qp,
    uint32_t vpss, uint32_t sizes[6])
{
	uint32_t lcw = iris_align(w, 64u) / 16u, lch = iris_align(h, 64u) / 16u;
	uint32_t slices = iris_align(lcw * lch * 32u, 256u);
	if (slices > 3601u) slices = 3601u;
	uint32_t vpp = 2u * iris_align(slices, 4u) * 256u;
	if (vpp > 0x100000u) vpp = 0x100000u;
	uint32_t non_comv = iris_align(2u * slices * 64u, 256u) + iris_align(vpp, 256u) +
	    iris_align(32u * 20u * 22u * 4u, 256u) + iris_align(4u * lcw * lch, 256u) +
	    32u * 2048u + 4096u;
	uint32_t line = iris_align(640u * (iris_align(w, 64u) + 8u) * 2u, 256u) +
	    iris_align(64u * lcw, 256u) + iris_align(64u * lch, 256u) * 4u +
	    iris_align(((h + 63u) / 8u) * 16u, 256u) * 4u + iris_align(128u * mw, 256u) +
	    iris_align(384u * mw, 256u) + iris_align(((w + 63u) / 64u) * 128u, 256u) +
	    iris_align(((h + 63u) / 64u) * 128u, 256u) * 4u + 4u * meta + qp;
	uint32_t persist = 100u * 1024u + 48u * 3072u + (128u * 32u + 1u) * 4u + 32u * 4096u;
	sizes[2] = iris_align(non_comv, 65536u);
	sizes[3] = iris_align(line + vpss, 65536u);
	sizes[4] = iris_align(persist, 65536u);
}

static const uint32_t iris_avc_change[] = {
	HFI_PROP_BITSTREAM_RESOLUTION, HFI_PROP_CROP_OFFSETS, HFI_PROP_LUMA_CHROMA_BIT_DEPTH,
	HFI_PROP_CODED_FRAMES, HFI_PROP_BUFFER_FW_MIN_OUTPUT_COUNT, HFI_PROP_PIC_ORDER_CNT_TYPE,
	HFI_PROP_PROFILE, HFI_PROP_LEVEL, HFI_PROP_SIGNAL_COLOR_INFO
};
static const uint32_t iris_hevc_change[] = {
	HFI_PROP_BITSTREAM_RESOLUTION, HFI_PROP_CROP_OFFSETS, HFI_PROP_LUMA_CHROMA_BIT_DEPTH,
	HFI_PROP_BUFFER_FW_MIN_OUTPUT_COUNT, HFI_PROP_PROFILE, HFI_PROP_LEVEL,
	HFI_PROP_TIER, HFI_PROP_SIGNAL_COLOR_INFO
};
static const uint32_t iris_vp9_change[] = {
	HFI_PROP_BITSTREAM_RESOLUTION, HFI_PROP_CROP_OFFSETS, HFI_PROP_LUMA_CHROMA_BIT_DEPTH,
	HFI_PROP_BUFFER_FW_MIN_OUTPUT_COUNT, HFI_PROP_PROFILE, HFI_PROP_LEVEL,
	HFI_PROP_SIGNAL_COLOR_INFO
};
static const uint32_t iris_av1_change[] = {
	HFI_PROP_BITSTREAM_RESOLUTION, HFI_PROP_CROP_OFFSETS, HFI_PROP_LUMA_CHROMA_BIT_DEPTH,
	HFI_PROP_BUFFER_FW_MIN_OUTPUT_COUNT, HFI_PROP_PROFILE, HFI_PROP_LEVEL,
	HFI_PROP_TIER, HFI_PROP_SIGNAL_COLOR_INFO,
	HFI_PROP_AV1_FILM_GRAIN_PRESENT, HFI_PROP_AV1_SUPER_BLOCK_ENABLED
};

static const uint32_t *
iris_psc_props_for_codec(uint32_t codec_type, uint32_t *count_out)
{
	switch (codec_type) {
	case IRIS_CODEC_H264: *count_out = 9u; return iris_avc_change;
	case IRIS_CODEC_VP9:  *count_out = 7u; return iris_vp9_change;
	case IRIS_CODEC_AV1:  *count_out = 10u; return iris_av1_change;
	default:              *count_out = 8u; return iris_hevc_change;
	}
}

static uint32_t
iris_codec_hfi_id(uint32_t codec_type)
{
	switch (codec_type) {
	case IRIS_CODEC_H264: return HFI_CODEC_DECODE_AVC;
	case IRIS_CODEC_HEVC: return HFI_CODEC_DECODE_HEVC;
	case IRIS_CODEC_VP9:  return HFI_CODEC_DECODE_VP9;
	case IRIS_CODEC_AV1:  return HFI_CODEC_DECODE_AV1;
	default:              return 0u;
	}
}

static uint32_t
iris_codec_min_output(uint32_t codec_type)
{
	switch (codec_type) {
	case IRIS_CODEC_VP9: return 9u;
	case IRIS_CODEC_AV1: return 11u;
	default:             return 4u;
	}
}

static void
iris_seed_psc_defaults(struct iris_session *s)
{
	s->psc_seen = 0;
	memset(s->psc_values, 0, sizeof(s->psc_values));
	if (s->codec_type == IRIS_CODEC_VP9 || s->codec_type == IRIS_CODEC_AV1) {
		s->psc_values[PSC_DEPTH] = 0x00080008u;
		s->psc_values[PSC_LEVEL] = s->codec_type == IRIS_CODEC_VP9 ? 11u : 15u;
		s->psc_values[PSC_COLOR] = 0x14000003u;
	}
}

/*
 * SM8750 Iris VPU 3.5 requires AV1 static properties (DRAP_CONFIG, OP_POINT,
 * FILM_GRAIN_PRESENT, SUPER_BLOCK_ENABLED) and standard input/output seeds
 * before HFI_CMD_START(HFI_PORT_BITSTREAM); H.264/HEVC keep their existing sequence.
 */
static bool
iris_publish_vp9_av1_open_props(const struct iris_session *s)
{
	if (s->codec_type != IRIS_CODEC_VP9 && s->codec_type != IRIS_CODEC_AV1) {
		return true;
	}
	uint32_t level = s->codec_type == IRIS_CODEC_VP9 ? 11u : 15u;
	uint32_t crop[2] = { 0u, 0u };
	struct iris_pkt_buf b;
	pkt_begin(&b, s->wire_session_id);
	bool ok =
	    pkt_add(&b, HFI_PROP_CROP_OFFSETS, HFI_HOST_FLAGS_NONE, HFI_PAYLOAD_64_PACKED,
	        HFI_PORT_BITSTREAM, crop, sizeof(crop)) &&
	    pkt_add_u32(&b, HFI_PROP_LUMA_CHROMA_BIT_DEPTH, HFI_HOST_FLAGS_NONE, HFI_PAYLOAD_U32,
	        HFI_PORT_BITSTREAM, 0x00080008u) &&
	    pkt_add_u32(&b, HFI_PROP_PROFILE, HFI_HOST_FLAGS_NONE, HFI_PAYLOAD_U32_ENUM,
	        HFI_PORT_BITSTREAM, 0u) &&
	    pkt_add_u32(&b, HFI_PROP_LEVEL, HFI_HOST_FLAGS_NONE, HFI_PAYLOAD_U32_ENUM,
	        HFI_PORT_BITSTREAM, level) &&
	    pkt_add_u32(&b, HFI_PROP_SIGNAL_COLOR_INFO, HFI_HOST_FLAGS_NONE, HFI_PAYLOAD_32_PACKED,
	        HFI_PORT_BITSTREAM, 0x14000003u) &&
	    pkt_add_u32(&b, HFI_PROP_PROFILE, HFI_HOST_FLAGS_NONE, HFI_PAYLOAD_U32_ENUM,
	        HFI_PORT_RAW, 0u) &&
	    pkt_add_u32(&b, HFI_PROP_LEVEL, HFI_HOST_FLAGS_NONE, HFI_PAYLOAD_U32_ENUM,
	        HFI_PORT_RAW, level) &&
	    pkt_add_u32(&b, HFI_PROP_DEC_START_FROM_RAP_FRAME, HFI_HOST_FLAGS_NONE, HFI_PAYLOAD_U32,
	        HFI_PORT_BITSTREAM, 1u) &&
	    pkt_add_u32(&b, HFI_PROP_BUFFER_HOST_MAX_COUNT, HFI_HOST_FLAGS_NONE, HFI_PAYLOAD_U32,
	        HFI_PORT_BITSTREAM, 64u) &&
	    pkt_add_u32(&b, HFI_PROP_PIPE, HFI_HOST_FLAGS_NONE, HFI_PAYLOAD_U32,
	        HFI_PORT_NONE, 4u);
	if (ok && s->codec_type == IRIS_CODEC_AV1) {
		ok = pkt_add_u32(&b, HFI_PROP_TIER, HFI_HOST_FLAGS_NONE, HFI_PAYLOAD_U32_ENUM,
		        HFI_PORT_BITSTREAM, 0u) &&
		    pkt_add_u32(&b, HFI_PROP_AV1_FILM_GRAIN_PRESENT, HFI_HOST_FLAGS_NONE, HFI_PAYLOAD_U32_ENUM,
		        HFI_PORT_BITSTREAM, 0u) &&
		    pkt_add_u32(&b, HFI_PROP_AV1_SUPER_BLOCK_ENABLED, HFI_HOST_FLAGS_NONE, HFI_PAYLOAD_U32_ENUM,
		        HFI_PORT_BITSTREAM, 0u) &&
		    pkt_add_u32(&b, HFI_PROP_AV1_DRAP_CONFIG, HFI_HOST_FLAGS_NONE, HFI_PAYLOAD_U32,
		        HFI_PORT_BITSTREAM, 0u) &&
		    pkt_add_u32(&b, HFI_PROP_AV1_OP_POINT, HFI_HOST_FLAGS_NONE, HFI_PAYLOAD_U32,
		        HFI_PORT_BITSTREAM, 0u);
	}
	return ok && iris_cmdq_write(&b);
}
