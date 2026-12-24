/* HFI BUFFER identity, DMA returns, and failure diagnostics. Included by annibale_iris_hfi.c. */
static uint32_t
iris_comv_size(const struct iris_session *s, uint32_t w, uint32_t h, uint32_t count)
{
	if (s->codec_type == IRIS_CODEC_VP9) return 0u;
	if (s->codec_type == IRIS_CODEC_AV1) return iris_av1_comv_size(w, h, count);
	uint32_t mw = (w + 15u) / 16u;
	uint32_t mh = (h + 15u) / 16u;
	uint32_t frame;
	if (s->codec_type == IRIS_CODEC_H264) {
		uint32_t rows = (mh + 1u) / 2u;
		uint32_t zero = iris_align(2u * iris_align(iris_align(mw * 4u, 16u) * rows, 64u), 512u);
		uint32_t mv = iris_align(2u * iris_align(iris_align(mw * 128u, 16u) * rows, 64u), 512u);
		frame = zero + mv + 512u;
	} else {
		frame = iris_align(mw * mh * 256u, 512u);
	}
	return iris_align(frame * count + 512u, 65536u);
}

static int
iris_negotiate_comv(struct iris_session *s, uint32_t count)
{
	if (s->intern_comv.size == 0) return 0;
	uint32_t open_comv_count = s->codec_type == IRIS_CODEC_AV1 ? 11u : IRIS_DEC_COMV_COUNT;
	if (count <= open_comv_count) return 0;

	uint32_t w = s->psc_values[PSC_RES] >> 16, h = s->psc_values[PSC_RES] & 0xffffu;
	uint32_t size = iris_comv_size(s, w, h, count);
	uint32_t iova = iris_session_psc_comv_iova(s->session_id);
	if (size == 0 || size > IRIS_IOVA_PSC_COMV_STRIDE || (uint64_t)iova + size > IRIS_IOVA_LIMIT) {
		s->psc_rejected = true;
		return EOPNOTSUPP;
	}

	const struct iris_dma_buf *old = &s->intern_comv;
	struct iris_dma_buf *new = &s->psc_comv;
	bool replace = size > old->size;
	if (replace && !iris_dma_alloc_map(new, iova, size, false)) return ENOMEM;
	/* The BUFFER response can arrive after the replacement is published. */
	if (replace && !iris_queue_buffer(s->wire_session_id, HFI_PORT_BITSTREAM, HFI_BUFFER_COMV,
	    0, old->iova, old->size, 0, HFI_BUF_HOST_FLAG_RELEASE)) return EIO;

	struct iris_pkt_buf b;
	pkt_begin(&b, s->wire_session_id);
	if (!pkt_add_u32(&b, HFI_PROP_COMV_BUFFER_COUNT, HFI_HOST_FLAGS_NONE, HFI_PAYLOAD_U32,
	    HFI_PORT_BITSTREAM, count) || !iris_cmdq_write(&b)) return EIO;
	if (replace && !iris_queue_buffer(s->wire_session_id, HFI_PORT_BITSTREAM, HFI_BUFFER_COMV,
	    0, new->iova, new->size, 0, 0)) return EIO;
	iris_say("COMV negotiated sid=%u count=%u bytes=%u replaced=%u\n",
	    s->wire_session_id, count, replace ? new->size : old->size, (unsigned)replace);
	return 0;
}

static void
iris_record_noshow_tag(struct iris_session *s, uint64_t tag)
{
	if (tag == 0) return;
	s->noshow_tags[s->noshow_head & 7u] = tag;
	s->noshow_head = (uint8_t)((s->noshow_head + 1u) & 7u);
}

static bool
iris_consume_noshow_tag(struct iris_session *s, uint64_t tag)
{
	if (tag == 0) return false;
	for (uint32_t i = 0; i < 8u; i++) {
		if (s->noshow_tags[i] == tag) {
			s->noshow_tags[i] = 0;
			return true;
		}
	}
	return false;
}

static int
iris_return_buffer(struct iris_session *s, const struct hfi_packet *pkt, bool data_corrupt)
{
	/* Gen2 BUFFER replies without a payload do not return DMA ownership. */
	if (pkt->payload_info == HFI_PAYLOAD_NONE) return 0;
	if (pkt->payload_info != HFI_PAYLOAD_STRUCTURE ||
	    pkt->size - sizeof(*pkt) < sizeof(struct hfi_buffer)) return EIO;
	const struct hfi_buffer *hb = (const struct hfi_buffer *)((const uint8_t *)pkt + sizeof(*pkt));
	if (hb->addr_offset != 0 || hb->data_offset > hb->buffer_size ||
	    hb->data_size > hb->buffer_size - hb->data_offset) return EIO;
	if (s->bitrate && (hb->type == HFI_BUFFER_RAW || hb->type == HFI_BUFFER_BITSTREAM)) {
		if (data_corrupt || (hb->flags & HFI_BUF_FW_FLAG_READONLY) != 0 ||
		    hb->index != s->next_input_idx - 1u) return EIO;
		if (hb->type == HFI_BUFFER_RAW) {
			if (pkt->port != HFI_PORT_RAW || !s->input_queued ||
			    hb->base_address != s->raw[0].iova || hb->buffer_size != s->raw[0].size) return EIO;
			s->input_queued = false;
		} else {
			if (pkt->port != HFI_PORT_BITSTREAM || !s->bitstream_queued ||
			    hb->base_address != s->bitstream.iova || hb->buffer_size != s->bitstream.size) return EIO;
			s->encoded_bytes = hb->data_size;
			s->encoded_offset = hb->data_offset;
			s->bitstream_queued = false;
		}
		return 0;
	}
	if (hb->type == HFI_BUFFER_BITSTREAM) {
		if (pkt->port != HFI_PORT_BITSTREAM || !s->input_queued ||
		    hb->index != s->next_input_idx - 1u || hb->base_address != s->bitstream.iova ||
		    hb->data_offset != 0 || hb->buffer_size != s->bitstream.size) return EIO;
		s->input_queued = false;
		if (s->input_no_output && !s->closing) {
			(void)iris_consume_noshow_tag(s, hb->timestamp);
			s->no_output_tag = hb->timestamp;
			s->input_no_output = false;
		}
		return 0;
	}
	if (hb->type == HFI_BUFFER_RAW) {
		if (pkt->port != HFI_PORT_RAW || hb->index >= s->raw_count ||
		    s->raw_state[hb->index] != IRIS_RAW_QUEUED || hb->data_offset != 0 ||
		    hb->base_address != s->raw[hb->index].iova || hb->buffer_size != s->raw[hb->index].size) return EIO;
		/* PSC_LAST is a reconfiguration boundary, not a successful drain. The
		 * fixed-geometry ABI cannot supply a new pool. Keep this RAW mapping
		 * and ownership bookkeeping until matched STOP and CLOSE replies. */
		if ((hb->flags & HFI_BUF_FW_FLAG_PSC_LAST) != 0) {
#if ANNIBALE_IRIS_BUFFER_DIAGNOSTICS
			iris_say("PSC_LAST RAW sid=%u index=%u bytes=%u\n",
			    s->wire_session_id, hb->index, hb->data_size);
#endif
			if (s->closing && s->runtime_psc_rejected) return 0;
			if (!s->closing && (s->started_ports & (1u << HFI_PORT_RAW)) != 0)
				s->runtime_psc_rejected = true;
			return EOPNOTSUPP;
		}
		struct hfi_buffer returned = *hb;
		/* Native drain LAST handling precedes the internal-DPB READONLY check. */
		if ((returned.flags & HFI_BUF_FW_FLAG_LAST) != 0) {
			returned.data_size = 0;
			returned.flags &= ~HFI_BUF_FW_FLAG_READONLY;
		}
		if ((returned.flags & HFI_BUF_FW_FLAG_READONLY) != 0) return EIO;
		uint32_t row_bytes = s->width * (s->is_10bit ? 2u : 1u);
		uint32_t needed = s->y_stride * s->y_scanlines +
		    s->uv_stride * (s->height / 2u - 1u) + row_bytes;
		/* Damaged frames can be empty or short; their bytes are never copied to userland. */
		bool noshow = (s->codec_type == IRIS_CODEC_VP9 || s->codec_type == IRIS_CODEC_AV1) &&
		    (s->last_picture_type & HFI_PICTURE_NOSHOW) != 0;
		s->last_picture_type = 0;
		bool empty_raw = !data_corrupt && !noshow && returned.data_size == 0 &&
		    (returned.flags & HFI_BUF_FW_FLAG_LAST) == 0 &&
		    (s->codec_type == IRIS_CODEC_VP9 || s->codec_type == IRIS_CODEC_AV1);
		if (noshow || empty_raw) {
			returned.data_size = 0;
			/* Only retire the caller token if the AU was explicitly marked invisible;
			 * hidden reference sub-frames inside VP9 superframes or AV1 multi-frame TUs
			 * recycle their RAW buffer silently while waiting for the visible sub-frame. */
			if (!s->closing && returned.timestamp != 0 &&
			    iris_consume_noshow_tag(s, returned.timestamp)) {
				s->no_output_tag = returned.timestamp;
			}
		}
		if (!data_corrupt && returned.data_size != 0 && returned.data_size < needed) return EIO;
		s->raw_done[hb->index] = returned;
		s->raw_state[hb->index] = data_corrupt ? IRIS_RAW_RETURNED_CORRUPT : IRIS_RAW_RETURNED;
		if ((returned.flags & HFI_BUF_FW_FLAG_LAST) != 0 && s->draining) s->drain_last = true;
		return 0;
	}
	const struct iris_dma_buf *buf = NULL;
	uint32_t port = HFI_PORT_BITSTREAM, index = 0;
	switch (hb->type) {
	case HFI_BUFFER_BIN: buf = &s->intern_bin; break;
	case HFI_BUFFER_COMV:
		if (pkt->port != HFI_PORT_BITSTREAM || hb->index != 0) return EIO;
		if (s->psc_comv.size != 0 && hb->base_address == s->psc_comv.iova &&
		    hb->buffer_size == s->psc_comv.size) return 0;
		if (s->intern_comv.size == 0 || hb->base_address != s->intern_comv.iova ||
		    hb->buffer_size != s->intern_comv.size) return EIO;
		if (s->psc_comv.size != 0 && (hb->flags & HFI_BUF_FW_FLAG_RELEASE_DONE) != 0) {
			if (!iris_dma_free_unmap(&s->intern_comv)) return EIO;
			iris_say("COMV release returned sid=%u bytes=%u\n", s->wire_session_id, hb->buffer_size);
		}
		return 0;
	case HFI_BUFFER_NON_COMV: buf = &s->intern_non_comv; break;
	case HFI_BUFFER_LINE: buf = &s->intern_line; break;
	case HFI_BUFFER_PARTIAL: buf = &s->intern_partial; break;
	case HFI_BUFFER_ARP:
	case HFI_BUFFER_PERSIST:
		if (hb->type != (s->bitrate ? HFI_BUFFER_ARP : HFI_BUFFER_PERSIST)) return EIO;
		buf = &s->intern_persist;
		port = HFI_PORT_NONE;
		break;
	case HFI_BUFFER_DPB:
		if (s->bitrate) {
			buf = &s->intern_dpb;
			break;
		}
		port = HFI_PORT_RAW;
		if (hb->index >= s->dpb_count || hb->base_address !=
		    (uint64_t)s->intern_dpb.iova + hb->index * s->dpb_frame_size ||
		    hb->buffer_size != s->dpb_frame_size) return EIO;
		return pkt->port == port ? 0 : EIO;
	default: return EIO;
	}
	return pkt->port == port && hb->index == index && hb->base_address == buf->iova &&
	    hb->buffer_size == buf->size ? 0 : EIO;
}

#if ANNIBALE_IRIS_BUFFER_DIAGNOSTICS
static void
iris_trace_buffer_identity(struct iris_session *s, const struct hfi_header *hdr,
    const struct hfi_packet *pkt)
{
	if (pkt->type != HFI_CMD_BUFFER || pkt->payload_info != HFI_PAYLOAD_STRUCTURE ||
	    pkt->size - sizeof(*pkt) < sizeof(struct hfi_buffer)) return;
	const struct hfi_buffer *hb = (const struct hfi_buffer *)((const uint8_t *)pkt + sizeof(*pkt));
	iris_say("buffer identity sid=%u hdr=%u port=%u type=%u index=%u base=0x%llx addr_offset=%u size=%u data_offset=%u data_size=%u tag=%llu flags=0x%x\n",
	    hdr->session_id, hdr->header_id, pkt->port, hb->type, hb->index,
	    (unsigned long long)hb->base_address, hb->addr_offset, hb->buffer_size,
	    hb->data_offset, hb->data_size, (unsigned long long)hb->timestamp, hb->flags);
	iris_say("expected input queued=%u index=%u base=0x%llx size=%u raw_count=%u drain=%u ack=%u last=%u\n",
	    s->input_queued, s->next_input_idx - 1u, (unsigned long long)s->bitstream.iova,
	    s->bitstream.size, s->raw_count, s->draining, s->drain_ack, s->drain_last);
	if (hb->type == HFI_BUFFER_RAW && hb->index < s->raw_count && hb->index < IRIS_RAW_POOL_MAX)
		iris_say("expected raw index=%u base=0x%llx size=%u state=%u\n", hb->index,
		    (unsigned long long)s->raw[hb->index].iova, s->raw[hb->index].size, s->raw_state[hb->index]);
}
#endif

static void
iris_trace_reply_error(struct iris_session *s, const struct hfi_header *hdr,
    const struct hfi_packet *pkt, int error, const char *stage)
{
	iris_say("reply rejected stage=%s sid=%u hdr=%u type=0x%x id=%u port=%u flags=0x%x info=%u size=%u error=%d\n",
	    stage, hdr->session_id, hdr->header_id, pkt->type, pkt->packet_id, pkt->port,
	    pkt->flags, pkt->payload_info, pkt->size, error);
	if (pkt->type == HFI_CMD_BUFFER && pkt->payload_info == HFI_PAYLOAD_STRUCTURE &&
	    pkt->size >= sizeof(*pkt) && pkt->size - sizeof(*pkt) >= sizeof(struct hfi_buffer)) {
		const struct hfi_buffer *hb = (const struct hfi_buffer *)((const uint8_t *)pkt + sizeof(*pkt));
		iris_say("rejected buf type=%u idx=%u base=0x%llx aoff=%u bsz=%u doff=%u dsz=%u bflags=0x%x\n",
		    hb->type, hb->index, (unsigned long long)hb->base_address, hb->addr_offset,
		    hb->buffer_size, hb->data_offset, hb->data_size, hb->flags);
	}
#if ANNIBALE_IRIS_BUFFER_DIAGNOSTICS
	iris_trace_buffer_identity(s, hdr, pkt);
#else
	(void)s;
#endif
}

static int
iris_reallocate_dpb(struct iris_session *s, uint32_t dpb_count)
{
	uint64_t dpb_bytes = (uint64_t)s->dpb_frame_size * dpb_count;
	uint32_t dpb_iova = s->intern_dpb.iova;
	uint32_t intern_base = iris_session_internal_iova(s->session_id);
	if (s->dpb_frame_size == 0 || dpb_count == 0 || dpb_bytes > IRIS_IOVA_SESSION_STRIDE ||
	    dpb_iova < intern_base) {
		s->psc_rejected = true;
		return EOPNOTSUPP;
	}
	uint32_t dpb_size = iris_align((uint32_t)dpb_bytes, 65536u);
	if ((uint64_t)(dpb_iova - intern_base) + dpb_size > IRIS_IOVA_SESSION_STRIDE) {
		s->psc_rejected = true;
		return EOPNOTSUPP;
	}
	if (!iris_dma_free_unmap(&s->intern_dpb)) return EIO;
	return iris_dma_alloc_map(&s->intern_dpb, dpb_iova, dpb_size, false) ? 0 : ENOMEM;
}

static int
iris_reconfigure_p010(struct iris_session *s, uint32_t raw_target)
{
	uint32_t y_stride = iris_align(s->width * 2u, 256u);
	uint32_t raw_size = iris_align(y_stride * s->y_scanlines +
	    y_stride * s->uv_scanlines, (uint32_t)PAGE_SIZE);
	uint32_t old_stride = s->y_stride;
	s->y_stride = y_stride;
	uint32_t dpb_frame = iris_qc08c_size(s);
	s->y_stride = old_stride;
	uint32_t dpb_count = raw_target > IRIS_DPB_POOL_COUNT ? raw_target : IRIS_DPB_POOL_COUNT;
	uint64_t dpb_bytes = (uint64_t)dpb_frame * dpb_count;
	uint32_t dpb_iova = s->intern_dpb.iova;
	uint32_t intern_base = iris_session_internal_iova(s->session_id);
	if (raw_size == 0 || dpb_frame == 0 || dpb_bytes > IRIS_IOVA_SESSION_STRIDE ||
	    (uint64_t)raw_size * raw_target > IRIS_IOVA_RAW_SESSION_STRIDE ||
	    dpb_iova < intern_base) {
		s->psc_rejected = true;
		return EOPNOTSUPP;
	}
	uint32_t dpb_size = iris_align((uint32_t)dpb_bytes, 65536u);
	if ((uint64_t)(dpb_iova - intern_base) + dpb_size > IRIS_IOVA_SESSION_STRIDE) {
		s->psc_rejected = true;
		return EOPNOTSUPP;
	}
	if (!iris_dma_free_unmap(&s->intern_dpb)) return EIO;
	for (uint32_t i = 0; i < s->raw_count; i++) {
		if (!iris_dma_free_unmap(&s->raw[i])) return EIO;
		s->raw_state[i] = IRIS_RAW_HOST;
	}
	s->raw_count = 0;
	s->y_stride = y_stride;
	s->uv_stride = y_stride;
	s->raw_frame_size = raw_size;
	s->dpb_frame_size = dpb_frame;
	s->is_10bit = true;
	return iris_dma_alloc_map(&s->intern_dpb, dpb_iova, dpb_size, false) ? 0 : ENOMEM;
}

static int
iris_copy_plane_out(const uint8_t *src, uint32_t src_stride, uint64_t dst,
    uint32_t dst_stride, uint32_t copy_w, uint32_t rows)
{
	if (dst == 0 || rows == 0) return 0;
	if (dst_stride == src_stride) {
		return copyout(src, (user_addr_t)dst, (size_t)(rows - 1u) * src_stride + copy_w);
	}
	for (uint32_t row = 0; row < rows; row++) {
		int err = copyout(src + (size_t)row * src_stride,
		    (user_addr_t)(dst + (uint64_t)row * dst_stride), copy_w);
		if (err != 0) return err;
	}
	return 0;
}
