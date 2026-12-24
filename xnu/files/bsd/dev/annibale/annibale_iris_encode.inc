/* SM8750 HFI Gen2: synchronous NV12 to AVC, no scaling or B frames. */
static void
iris_encoder_sizes(const struct iris_session *s, uint32_t sizes[6])
{
	uint32_t w = iris_align(s->width, 16u), h = iris_align(s->height, 16u);
	uint32_t mb = w * h / 256u;
	/* VPU35 uses the VPU33 four-pipe layout. Stage 1 has a single BIN set.
	 * Reserve the NON_COMV and LINE upper bounds for both orientations at 1080p. */
	uint32_t sao = 64u * ((w + 32u) * (h + 32u) / 1024u) + 384u;
	sizes[0] = 4u * iris_align(iris_align(w * h * 3u / 2u, 256u) + sao, 256u) + 512u;
	sizes[1] = 4u * iris_align(48u * (mb + 32u), 256u) +
	    6u * iris_align(((w + 127u) / 128u) * 32u * (h / 16u), 256u);
	sizes[2] = 1024u * 1024u;
	sizes[3] = 4u * 1024u * 1024u;
	sizes[4] = 204800u;
	/* SCRATCH_2 is one bitstream-port DPB containing the reference plus three
	 * reconstruction surfaces. Both metadata planes use the luma tile grid. */
	uint32_t meta = iris_align(iris_align((w + 31u) / 32u, 64u) *
	    iris_align(h / 8u, 16u), 4096u);
	uint32_t ref = (s->y_scanlines + iris_align(h / 2u, 32u)) * s->y_stride + 2u * meta;
	sizes[5] = 4u * ref + 4096u;
	for (unsigned i = 0; i < 6; i++) sizes[i] = iris_align(sizes[i], (uint32_t)PAGE_SIZE);
}

static int
iris_start_encoder(struct iris_session *s)
{
	const uint32_t raw = HFI_PORT_RAW, bs = HFI_PORT_BITSTREAM;
	uint32_t w = iris_align(s->width, 16u), h = iris_align(s->height, 16u);
	uint32_t crop[2] = { 0, 0 };
	uint32_t layout[2] = { (s->y_stride << 16) | s->y_scanlines,
	    (s->uv_stride << 16) | s->uv_scanlines };
	struct iris_pkt_buf b;
	pkt_begin(&b, s->wire_session_id);
	if (!pkt_add_u32(&b, HFI_PROP_CODEC, 0, HFI_PAYLOAD_U32_ENUM, HFI_PORT_NONE, HFI_CODEC_ENCODE_AVC) ||
	    !pkt_add_u32(&b, HFI_PROP_COLOR_FORMAT, 0, HFI_PAYLOAD_U32_ENUM, raw, HFI_COLOR_FMT_NV12) ||
	    !pkt_add_u32(&b, HFI_PROP_RAW_RESOLUTION, 0, HFI_PAYLOAD_32_PACKED, raw, (s->width << 16) | s->height) ||
	    !pkt_add(&b, HFI_PROP_CROP_OFFSETS, 0, HFI_PAYLOAD_64_PACKED, raw, crop, sizeof(crop)) ||
	    !pkt_add(&b, HFI_PROP_LINEAR_STRIDE_SCANLINE, 0, HFI_PAYLOAD_64_PACKED, raw, layout, sizeof(layout)) ||
	    !pkt_add_u32(&b, HFI_PROP_STAGE, 0, HFI_PAYLOAD_U32, HFI_PORT_NONE, 1u) ||
	    !pkt_add_u32(&b, HFI_PROP_TOTAL_BITRATE, 0, HFI_PAYLOAD_U32, raw, s->bitrate) ||
	    /* With B frames disabled, firmware counts only the P frames between IDRs. */
	    !pkt_add_u32(&b, HFI_PROP_MAX_GOP_FRAMES, 0, HFI_PAYLOAD_U32, raw, s->key_interval - 1u) ||
	    !iris_cmdq_write(&b)) return EIO;
	if (!iris_queue_buffer(s->wire_session_id, HFI_PORT_NONE, HFI_BUFFER_ARP, 0,
	    s->intern_persist.iova, s->intern_persist.size, 0, 0) ||
	    !iris_start_port(s, raw)) return EIO;
	crop[1] = ((w - s->width) << 16) | (h - s->height);
	pkt_begin(&b, s->wire_session_id);
	if (!pkt_add_u32(&b, HFI_PROP_BITSTREAM_RESOLUTION, 0, HFI_PAYLOAD_32_PACKED, bs, (w << 16) | h) ||
	    !pkt_add(&b, HFI_PROP_CROP_OFFSETS, 0, HFI_PAYLOAD_64_PACKED, bs, crop, sizeof(crop)) ||
	    !pkt_add_u32(&b, HFI_PROP_FRAME_RATE, 0, HFI_PAYLOAD_Q16, bs, s->fps << 16) ||
	    !pkt_add_u32(&b, HFI_PROP_RATE_CONTROL, 0, HFI_PAYLOAD_U32_ENUM, bs, 1u) ||
	    !pkt_add_u32(&b, HFI_PROP_MAX_B_FRAMES, 0, HFI_PAYLOAD_U32, bs, 0u) ||
	    !pkt_add_u32(&b, HFI_PROP_SEQ_HEADER_MODE, 0, HFI_PAYLOAD_U32_ENUM, bs, 4u) ||
	    !pkt_add_u32(&b, HFI_PROP_COMV_BUFFER_COUNT, 0, HFI_PAYLOAD_U32, bs, 4u) ||
	    !iris_cmdq_write(&b)) return EIO;
	const struct iris_dma_buf *bufs[] = { &s->intern_bin, &s->intern_comv, &s->intern_non_comv,
		&s->intern_line, &s->intern_dpb };
	const uint32_t types[] = { HFI_BUFFER_BIN, HFI_BUFFER_COMV, HFI_BUFFER_NON_COMV, HFI_BUFFER_LINE, HFI_BUFFER_DPB };
	for (unsigned i = 0; i < 5; i++) {
		if (!iris_queue_buffer(s->wire_session_id, bs, types[i], 0,
		    bufs[i]->iova, bufs[i]->size, 0, 0)) return EIO;
	}
	return iris_start_port(s, bs) ? 0 : EIO;
}

static int
iris_copy_plane(vm_offset_t dst, uint32_t stride, uint64_t src, uint32_t pitch, uint32_t width, uint32_t rows)
{
	if (rows == 0) return 0;
	if (pitch == stride) {
		size_t bytes = (size_t)(rows - 1u) * stride + width;
		return copyin((user_addr_t)src, (void *)dst, bytes);
	}
	for (uint32_t i = 0; i < rows; i++) {
		int err = copyin((user_addr_t)(src + (uint64_t)i * pitch), (void *)(dst + i * stride), width);
		if (err != 0) return err;
	}
	return 0;
}

int
iris_hfi_encode_frame(struct iris_session *s, struct iris_encode_frame *req)
{
	req->bytes = 0;
	if (s->error) return s->error;
	if (!s->bitrate || s->closing || !s->opened || !req->y || !req->uv || !req->output ||
	    req->y_stride < s->width || req->uv_stride < s->width || !req->capacity ||
	    (req->flags & ~IRIS_ENCODE_FORCE_IDR) != 0) return EINVAL;
	if (s->input_queued || s->bitstream_queued) return EBUSY;
	const struct iris_dma_buf *in = &s->raw[0], *out = &s->bitstream;
	uint32_t ybytes = s->y_stride * s->y_scanlines;
	int err = iris_copy_plane(in->kva, s->y_stride, req->y, req->y_stride, s->width, s->height);
	if (err) return err;
	err = iris_copy_plane(in->kva + ybytes, s->uv_stride, req->uv, req->uv_stride, s->width, s->height / 2u);
	if (err) return err;
	iris_cache_clean_inval((const void *)in->kva, in->size);
	uint32_t sid = s->wire_session_id, index = s->next_input_idx;
	if (index && (req->flags & IRIS_ENCODE_FORCE_IDR)) {
		struct iris_pkt_buf b;
		pkt_begin(&b, sid);
		if (!pkt_add_u32(&b, HFI_PROP_REQUEST_SYNC_FRAME, 0, HFI_PAYLOAD_U32_ENUM,
		    HFI_PORT_RAW, 2u) || !iris_cmdq_write(&b)) return EIO;
	}
	if (!iris_queue_buffer(sid, HFI_PORT_BITSTREAM, HFI_BUFFER_BITSTREAM, index,
	    out->iova, out->size, 0, 0)) return EIO;
	s->bitstream_queued = true;
	s->next_input_idx++;
	if (!iris_queue_buffer_ts(sid, HFI_PORT_RAW, HFI_BUFFER_RAW, index, in->iova,
	    in->size, ybytes + s->uv_stride * s->uv_scanlines, (uint64_t)index * 1000000u / s->fps, 0)) return EIO;
	s->input_queued = true;
	/* Neither DMA region can be reused until both matching returns arrive. */
	for (unsigned i = 0; i < 2000u; i++) {
		int rc = iris_receive(s, NULL);
		if (rc < 0) return -rc;
		if (!s->input_queued && !s->bitstream_queued) {
			if (!s->encoded_bytes) return EIO;
			if (s->encoded_bytes > req->capacity) return ENOSPC;
			const void *src = (const void *)(out->kva + s->encoded_offset);
			iris_cache_clean_inval(src, s->encoded_bytes);
			err = copyout(src, (user_addr_t)req->output, s->encoded_bytes);
			if (err == 0) req->bytes = s->encoded_bytes;
			if (index < 3u) iris_say("AVC sid=%u index=%u bytes=%u\n", sid, index, req->bytes);
			return err;
		}
		if (!rc) iris_sleep_us(250u);
	}
	iris_say("AVC timeout sid=%u index=%u raw=%u bs=%u\n", sid, index, s->input_queued, s->bitstream_queued);
	iris_drain_dbgq();
	return ETIMEDOUT;
}
