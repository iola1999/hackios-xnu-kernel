static struct rmtfs_caller rmtfs_callers[RMTFS_MAX_CALLERS];
static struct annibale_qrtr_port *svc_rmtfs_port;
/* Single-threaded under qrtr_calling: keep the 4 KiB UFS bounce buffer off the kernel stack. */
static uint8_t rmtfs_bounce[4096];

/* Bounded record of completed RMTFS operations before the first valid UIM card status. */
#define RMTFS_DIAG_LIMIT 16u

enum {
	RMTFS_DIAG_NONE = 0,
	RMTFS_DIAG_UFS = 1u << 0,
	RMTFS_DIAG_ZERO = 1u << 1,
	RMTFS_DIAG_SHADOW_READ = 1u << 2,
	RMTFS_DIAG_SHADOW_WRITE = 1u << 3,
};

struct rmtfs_diag_request {
	uint16_t message, result, error;
	int part, send_error;
};

struct rmtfs_diag_vector {
	uint32_t start, sectors;
	unsigned request;
	uint16_t same, overlap;
	uint8_t source, bands;
	bool write;
};

/* The QRTR callbacks serialize collection. The UIM callback publishes under modem_lock. */
struct rmtfs_diag_capture {
	struct rmtfs_diag_request req[RMTFS_DIAG_LIMIT];
	struct rmtfs_diag_vector vec[RMTFS_DIAG_LIMIT];
	unsigned requests, vectors;
	uint16_t card_message;
	bool capped, closed, pending;
};
static struct rmtfs_diag_capture rmtfs_diag;

static void
rmtfs_diag_reset(void)
{
	bzero(&rmtfs_diag, sizeof(rmtfs_diag));
}

static bool
rmtfs_diag_waiting_for_card(void)
{
	return modem_mpss_discovery_arg == 1 && !rmtfs_diag.closed;
}

static void
rmtfs_diag_first_card(uint16_t message)
{
	/* Walk backwards so a vector can still compare against every earlier start sector. */
	for (unsigned i = rmtfs_diag.vectors; i > 0; i--) {
		struct rmtfs_diag_vector *vec = &rmtfs_diag.vec[i - 1u];
		int part = rmtfs_diag.req[vec->request].part;
		if (vec->source != RMTFS_DIAG_NONE) {
			uint32_t band_sectors = rmtfs_parts[part].max_bytes / (8u * RMTFS_SECTOR_SIZE);
			uint32_t end = vec->start + vec->sectors;
			for (unsigned band = vec->start / band_sectors; band <= (end - 1u) / band_sectors; band++) {
				vec->bands |= 1u << band;
			}
			for (unsigned j = 0; j < i - 1u; j++) {
				const struct rmtfs_diag_vector *prev = &rmtfs_diag.vec[j];
				if (prev->source == RMTFS_DIAG_NONE || rmtfs_diag.req[prev->request].part != part) {
					continue;
				}
				if (prev->start == vec->start && prev->sectors == vec->sectors) {
					vec->same |= 1u << j;
				} else if (prev->start < end && vec->start < prev->start + prev->sectors) {
					vec->overlap |= 1u << j;
				}
			}
		}
		vec->start = 0;
	}
	rmtfs_diag.card_message = message;
	rmtfs_diag.closed = true;
	rmtfs_diag.pending = true;
}

static void
rmtfs_diag_report(unsigned restarts)
{
	struct rmtfs_diag_capture report;
	if (modem_mpss_discovery_arg != 1) {
		return;
	}
	lck_mtx_lock(&modem_lock);
	bool pending = rmtfs_diag.pending;
	if (pending) {
		report = rmtfs_diag;
		rmtfs_diag.pending = false;
	}
	lck_mtx_unlock(&modem_lock);
	if (!pending) {
		return;
	}
	printf("annibale-modem: RMTFS before valid UIM card=%#x requests=%u vectors=%u capped=%u restarts=%u\n",
	    report.card_message, report.requests, report.vectors, (unsigned)report.capped, restarts);
	for (unsigned i = 0; i < report.requests; i++) {
		const struct rmtfs_diag_request *req = &report.req[i];
		printf("annibale-modem: RMTFS request=%u msg=%#x part=%s result=%u error=%u send=%d\n",
		    i + 1u, req->message, req->part >= 0 ? rmtfs_parts[req->part].ufs_part : "unknown",
		    req->result, req->error, req->send_error);
	}
	for (unsigned i = 0; i < report.vectors; i++) {
		const struct rmtfs_diag_vector *vec = &report.vec[i];
		printf("annibale-modem: RMTFS vector=%u request=%u op=%s sectors=%u bands=%#x same=%#x overlap=%#x source=%#x\n",
		    i + 1u, vec->request + 1u, vec->write ? "write" : "read", vec->sectors,
		    vec->bands, vec->same, vec->overlap, vec->source);
	}
}

static bool svc_qmi_read_result(const uint8_t *, uint16_t, uint16_t *, uint16_t *);

static int
rmtfs_match_path(const char *path)
{
	for (unsigned i = 0; i < RMTFS_PART_COUNT; i++) {
		if (strcmp(path, rmtfs_parts[i].req_path) == 0 ||
		    strcmp(path, rmtfs_parts[i].short_name) == 0 ||
		    strcmp(path, rmtfs_parts[i].ufs_part) == 0) {
			return (int)i;
		}
	}
	return -1;
}

static bool
rmtfs_ensure_shared_buf(void)
{
	uint64_t res1 = 0;
	int64_t rc;

	if (modem_dma_arena.rmtfs_assigned && modem_dma_arena.rmtfs_va != 0) {
		return true;
	}
	modem_dma_arena_init();
	if (modem_dma_arena.rmtfs_pa == 0 || modem_dma_arena.rmtfs_sz == 0) {
		printf("annibale-modem: rmtfs no lowdma shared buffer available\n");
		return false;
	}
	if (modem_dma_arena.rmtfs_va == 0) {
		modem_dma_arena.rmtfs_va = ml_io_map_unmappable((vm_offset_t)modem_dma_arena.rmtfs_pa,
		    (vm_size_t)modem_dma_arena.rmtfs_sz, VM_WIMG_WCOMB);
		if (modem_dma_arena.rmtfs_va == 0) {
			printf("annibale-modem: rmtfs map failed pa=%#llx\n", modem_dma_arena.rmtfs_pa);
			return false;
		}
		svc_wcomb_zero((volatile uint8_t *)modem_dma_arena.rmtfs_va, modem_dma_arena.rmtfs_sz);
	}
	rc = annibale_tz_assign_mem(modem_dma_arena.rmtfs_pa, modem_dma_arena.rmtfs_sz,
	    MPSS_VMID_MSA, true, &res1);
	printf("annibale-modem: rmtfs shared buf pa=%#llx sz=%#x hyp_assign=(%lld,%#llx)\n",
	    modem_dma_arena.rmtfs_pa, modem_dma_arena.rmtfs_sz, rc, res1);
	if (rc != 0 || res1 != 0) {
		return false;
	}
	modem_dma_arena.rmtfs_assigned = true;
	return true;
}

/* Lazily materialize a RAM shadow for writes so UFS flash partitions are NEVER modified. */
static bool
rmtfs_ensure_shadow(struct rmtfs_part_desc *p)
{
	vm_offset_t va = 0;

	if (p->shadow != NULL && p->shadow_loaded) {
		return true;
	}
	if (p->shadow == NULL) {
		if (kmem_alloc(kernel_map, &va, p->max_bytes, KMA_KOBJECT | KMA_ZERO | KMA_DATA,
		    VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
			return false;
		}
		p->shadow = (uint8_t *)va;
	}
	for (uint32_t off = 0; off < p->max_bytes; off += 65536u) {
		uint32_t chunk = (p->max_bytes - off > 65536u) ? 65536u : (p->max_bytes - off);
		int err = annibale_ufs_part_read(p->ufs_part, off, p->shadow + off, chunk);
		if (err != 0) {
			bool absent_or_short = err == EINVAL || err == ENOENT;
			annibale_mpss_discovery_add(MPSS_DISCOVERY_RMTFS_PRELOAD_MISSING,
			    (p->max_bytes - off) / RMTFS_SECTOR_SIZE);
			if (off == 0 || !absent_or_short) {
				printf("annibale-modem: rmtfs shadow preload %s failed (err=%d)\n", p->ufs_part, err);
			}
			if (!absent_or_short) {
				return false;
			}
			bzero(p->shadow + off, p->max_bytes - off);
			break;
		}
		annibale_mpss_discovery_add(MPSS_DISCOVERY_RMTFS_PRELOAD, chunk / RMTFS_SECTOR_SIZE);
	}
	p->shadow_loaded = true;
	printf("annibale-modem: rmtfs RAM write shadow armed for %s (%u KiB; UFS stays read-only)\n",
	    p->ufs_part, p->max_bytes / 1024u);
	return true;
}

static bool
rmtfs_do_iovec(struct rmtfs_caller *c, bool is_write, uint32_t sector_addr,
    uint32_t phys_offset, uint32_t num_sector, uint8_t *source)
{
	struct rmtfs_part_desc *p = &rmtfs_parts[c->part_idx];
	uint64_t byte_len = (uint64_t)num_sector * RMTFS_SECTOR_SIZE;
	uint64_t disk_off = (uint64_t)sector_addr * RMTFS_SECTOR_SIZE;
	uint64_t buf_off;

	if (!modem_dma_arena.rmtfs_assigned || modem_dma_arena.rmtfs_va == 0) {
		return false;
	}
	if (byte_len == 0) {
		return true;
	}
	if ((uint64_t)phys_offset >= modem_dma_arena.rmtfs_pa &&
	    (uint64_t)phys_offset < modem_dma_arena.rmtfs_pa + modem_dma_arena.rmtfs_sz) {
		buf_off = (uint64_t)phys_offset - modem_dma_arena.rmtfs_pa;
	} else if (phys_offset < modem_dma_arena.rmtfs_sz) {
		buf_off = (uint64_t)phys_offset;
	} else {
		return false;
	}
	if (buf_off + byte_len > modem_dma_arena.rmtfs_sz || disk_off + byte_len > p->max_bytes) {
		return false;
	}
	if (is_write) {
		if (!rmtfs_ensure_shadow(p)) {
			return false;
		}
		svc_wcomb_read(p->shadow + disk_off,
		    (volatile const uint8_t *)(modem_dma_arena.rmtfs_va + buf_off), (size_t)byte_len);
		if (source != NULL) {
			*source = RMTFS_DIAG_SHADOW_WRITE;
		}
		c->wr_ops++;
		return true;
	}
	if (p->shadow != NULL && p->shadow_loaded) {
		svc_wcomb_write((volatile uint8_t *)(modem_dma_arena.rmtfs_va + buf_off),
		    p->shadow + disk_off, (size_t)byte_len);
		if (source != NULL) {
			*source = RMTFS_DIAG_SHADOW_READ;
		}
		annibale_mpss_discovery_add(MPSS_DISCOVERY_RMTFS_SHADOW, num_sector);
		c->rd_ops++;
		return true;
	}
	for (uint64_t done = 0; done < byte_len; ) {
		uint64_t chunk = (byte_len - done > sizeof(rmtfs_bounce)) ? sizeof(rmtfs_bounce) : (byte_len - done);
		int err = annibale_ufs_part_read(p->ufs_part, disk_off + done, rmtfs_bounce, chunk);
		if (err != 0) {
			if (c->rd_ops < 4u && done == 0) {
				printf("annibale-modem: rmtfs UFS read %s off=%#llx err=%d\n",
				    p->ufs_part, disk_off + done, err);
			}
			bzero(rmtfs_bounce, (size_t)chunk);
		}
		if (source != NULL) {
			*source |= err == 0 ? RMTFS_DIAG_UFS : RMTFS_DIAG_ZERO;
		}
		annibale_mpss_discovery_add(err == 0 ? MPSS_DISCOVERY_RMTFS_UFS : MPSS_DISCOVERY_RMTFS_ZERO,
		    (uint32_t)(chunk / RMTFS_SECTOR_SIZE));
		svc_wcomb_write((volatile uint8_t *)(modem_dma_arena.rmtfs_va + buf_off + done),
		    rmtfs_bounce, (size_t)chunk);
		done += chunk;
	}
	c->rd_ops++;
	return true;
}

static void
svc_rmtfs_rx(void *context, uint32_t from_node, uint32_t from_port, const void *data, size_t size)
{
	const uint8_t *buf = data;
	uint16_t txn_id, msg_id, tlv_len;
	const uint8_t *tlvs;
	uint8_t resp[128];
	size_t rpos = 0;

	(void)context;
	if (size < 7u) {
		return;
	}
	txn_id = (uint16_t)(buf[1] | (buf[2] << 8));
	msg_id = (uint16_t)(buf[3] | (buf[4] << 8));
	tlv_len = (uint16_t)(buf[5] | (buf[6] << 8));
	if ((size_t)7u + tlv_len > size) {
		return;
	}
	tlvs = buf + 7u;
	struct rmtfs_diag_request *diag = NULL;
	if (rmtfs_diag_waiting_for_card() && from_node == QRTR_NODE_MPSS && buf[0] == 0 &&
	    (size_t)7u + tlv_len == size && (msg_id == QMI_RMTFS_OPEN || msg_id == QMI_RMTFS_RW_IOVEC)) {
		if (rmtfs_diag.requests < RMTFS_DIAG_LIMIT) {
			diag = &rmtfs_diag.req[rmtfs_diag.requests++];
			diag->message = msg_id;
			diag->part = -1;
		} else {
			rmtfs_diag.capped = true;
		}
	}

	switch (msg_id) {
	case QMI_RMTFS_OPEN: {
		uint16_t plen = 0;
		const uint8_t *pv = annibale_qmi_find_tlv(tlvs, tlv_len, 0x01u, &plen);
		char path[64] = { 0 };
		int p_idx, slot = -1;

		if (pv == NULL || plen == 0) {
			svc_tlv_put_result(resp, sizeof(resp), &rpos, 1u, 2u);
			break;
		}
		size_t copy = plen < sizeof(path) - 1u ? plen : sizeof(path) - 1u;
		memcpy(path, pv, copy);
		path[copy] = '\0';
		p_idx = rmtfs_match_path(path);
		if (diag != NULL) {
			diag->part = p_idx;
		}
		if (p_idx < 0) {
			printf("annibale-modem: rmtfs OPEN unsupported path=%s\n", path);
			svc_tlv_put_result(resp, sizeof(resp), &rpos, 1u, 1u);
			break;
		}
		for (unsigned i = 1u; i < RMTFS_MAX_CALLERS; i++) {
			if (!rmtfs_callers[i].open) {
				slot = (int)i;
				break;
			}
		}
		if (slot < 0) {
			svc_tlv_put_result(resp, sizeof(resp), &rpos, 1u, 1u);
			break;
		}
		rmtfs_callers[slot].open = true;
		rmtfs_callers[slot].part_idx = (uint32_t)p_idx;
		rmtfs_callers[slot].rd_ops = 0;
		rmtfs_callers[slot].wr_ops = 0;
		printf("annibale-modem: rmtfs OPEN %s -> %s caller=%d\n",
		    path, rmtfs_parts[p_idx].ufs_part, slot);
		svc_tlv_put_result(resp, sizeof(resp), &rpos, 0u, 0u);
		svc_tlv_put_u32(resp, sizeof(resp), &rpos, 0x10u, (uint32_t)slot);
		break;
	}
	case QMI_RMTFS_CLOSE: {
		uint16_t clen = 0;
		const uint8_t *cv = annibale_qmi_find_tlv(tlvs, tlv_len, 0x01u, &clen);
		uint32_t cid = 0;

		if (cv == NULL || clen < 4u) {
			svc_tlv_put_result(resp, sizeof(resp), &rpos, 1u, 2u);
			break;
		}
		memcpy(&cid, cv, 4u);
		if (cid == 0 || cid >= RMTFS_MAX_CALLERS || !rmtfs_callers[cid].open) {
			svc_tlv_put_result(resp, sizeof(resp), &rpos, 1u, 1u);
			break;
		}
		printf("annibale-modem: rmtfs CLOSE caller=%u (%s rd=%u wr=%u)\n",
		    cid, rmtfs_parts[rmtfs_callers[cid].part_idx].ufs_part,
		    rmtfs_callers[cid].rd_ops, rmtfs_callers[cid].wr_ops);
		rmtfs_callers[cid].open = false;
		svc_tlv_put_result(resp, sizeof(resp), &rpos, 0u, 0u);
		break;
	}
	case QMI_RMTFS_ALLOC_BUFF: {
		uint16_t l1 = 0, l2 = 0;
		const uint8_t *v1 = annibale_qmi_find_tlv(tlvs, tlv_len, 0x01u, &l1);
		const uint8_t *v2 = annibale_qmi_find_tlv(tlvs, tlv_len, 0x02u, &l2);
		uint32_t cid = 0, bsz = 0;

		if (v1 == NULL || l1 < 4u || v2 == NULL || l2 < 4u) {
			svc_tlv_put_result(resp, sizeof(resp), &rpos, 1u, 2u);
			break;
		}
		memcpy(&cid, v1, 4u);
		memcpy(&bsz, v2, 4u);
		if (!rmtfs_ensure_shared_buf() || bsz > modem_dma_arena.rmtfs_sz) {
			printf("annibale-modem: rmtfs ALLOC_BUFF caller=%u sz=%#x FAILED\n", cid, bsz);
			svc_tlv_put_result(resp, sizeof(resp), &rpos, 1u, 1u);
			break;
		}
		printf("annibale-modem: rmtfs ALLOC_BUFF caller=%u sz=%#x -> pa=%#llx\n",
		    cid, bsz, modem_dma_arena.rmtfs_pa);
		svc_tlv_put_result(resp, sizeof(resp), &rpos, 0u, 0u);
		svc_tlv_put_u64(resp, sizeof(resp), &rpos, 0x10u, modem_dma_arena.rmtfs_pa);
		break;
	}
	case QMI_RMTFS_RW_IOVEC: {
		uint16_t l1 = 0, l2 = 0, l3 = 0;
		const uint8_t *v1 = annibale_qmi_find_tlv(tlvs, tlv_len, 0x01u, &l1);
		const uint8_t *v2 = annibale_qmi_find_tlv(tlvs, tlv_len, 0x02u, &l2);
		const uint8_t *v3 = annibale_qmi_find_tlv(tlvs, tlv_len, 0x03u, &l3);
		uint32_t cid = 0;
		bool is_write, ok = true;

		if (v1 == NULL || l1 < 4u || v2 == NULL || l2 < 1u || v3 == NULL || l3 < 1u) {
			svc_tlv_put_result(resp, sizeof(resp), &rpos, 1u, 2u);
			break;
		}
		memcpy(&cid, v1, 4u);
		is_write = (v2[0] != 0);
		uint8_t nent = v3[0];
		if (cid == 0 || cid >= RMTFS_MAX_CALLERS || !rmtfs_callers[cid].open ||
		    (size_t)1u + (size_t)nent * 12u > l3) {
			svc_tlv_put_result(resp, sizeof(resp), &rpos, 1u, 1u);
			break;
		}
		if (diag != NULL) {
			diag->part = (int)rmtfs_callers[cid].part_idx;
		}
		for (uint8_t i = 0; i < nent; i++) {
			uint32_t sec = 0, poff = 0, nsec = 0;
			memcpy(&sec, v3 + 1u + i * 12u + 0u, 4u);
			memcpy(&poff, v3 + 1u + i * 12u + 4u, 4u);
			memcpy(&nsec, v3 + 1u + i * 12u + 8u, 4u);
			struct rmtfs_diag_vector *vector = NULL;
			if (diag != NULL) {
				if (rmtfs_diag.vectors < RMTFS_DIAG_LIMIT) {
					vector = &rmtfs_diag.vec[rmtfs_diag.vectors++];
					*vector = (struct rmtfs_diag_vector){
						.start = sec, .sectors = nsec, .request = rmtfs_diag.requests - 1u, .write = is_write,
					};
				} else {
					rmtfs_diag.capped = true;
				}
			}
			if (!rmtfs_do_iovec(&rmtfs_callers[cid], is_write, sec, poff, nsec,
			    vector != NULL ? &vector->source : NULL)) {
				ok = false;
				break;
			}
		}
		if (rmtfs_callers[cid].rd_ops + rmtfs_callers[cid].wr_ops <= 8u || !ok) {
			printf("annibale-modem: rmtfs RW_IOVEC caller=%u %s nent=%u -> %s\n",
			    cid, is_write ? "WR(ram)" : "RD(ufs)", nent, ok ? "OK" : "ERR");
		}
		svc_tlv_put_result(resp, sizeof(resp), &rpos, ok ? 0u : 1u, ok ? 0u : 1u);
		break;
	}
	case QMI_RMTFS_GET_DEV_ERROR: {
		uint16_t clen = 0;
		const uint8_t *cv = annibale_qmi_find_tlv(tlvs, tlv_len, 0x01u, &clen);
		uint32_t cid = 0;
		if (cv == NULL || clen < 4u) {
			svc_tlv_put_result(resp, sizeof(resp), &rpos, 1u, 2u);
			break;
		}
		memcpy(&cid, cv, 4u);
		if (cid == 0 || cid >= RMTFS_MAX_CALLERS || !rmtfs_callers[cid].open) {
			svc_tlv_put_result(resp, sizeof(resp), &rpos, 1u, 1u);
			break;
		}
		svc_tlv_put_result(resp, sizeof(resp), &rpos, 0u, 0u);
		svc_tlv_put_u8(resp, sizeof(resp), &rpos, 0x10u, 0u);
		break;
	}
	default:
		printf("annibale-modem: rmtfs unknown msg=%#x\n", msg_id);
		svc_tlv_put_result(resp, sizeof(resp), &rpos, 1u, 1u);
		break;
	}
	int send_error = svc_qmi_send_resp(svc_rmtfs_port, from_node, from_port, txn_id, msg_id, resp, rpos);
	if (diag != NULL) {
		diag->send_error = send_error;
		(void)svc_qmi_read_result(resp, (uint16_t)rpos, &diag->result, &diag->error);
	}
}
