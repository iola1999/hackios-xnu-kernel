/*
 * annibale_qtee_compat.inc - QSEEComCompat (UID 122) external/builtin TA loader & session client.
 *
 * Verified directly against SM8750 tz_a.img:
 *   - CQSEEComCompatAppLoader (UID 122 = 0x7a, sub_15746A4C):
 *       op 0 loadFromRegion : counts = 0x1101 (BI=1 app_name, OI=1 IMemRegion, OO=1 ICompatApp)
 *       op 2 lookup         : counts = 0x1011 (BI=1 app_name, BO=1 u32 arch_type, OO=1 ICompatApp)
 *   - CQSEEComCompat / ICompatApp (sub_1578E70C):
 *       op 0 sendRequest    : counts = 0x0424 (BI=4 req/rsp/off/is64, BO=2 req/rsp, OI=4 NULLs)
 *       op 1 disconnect     : counts = 0x0000 (keeps builtin TA warm)
 *       op 2 unload         : counts = 0x0000 (unloads external TA)
 */

#ifndef _ANNIBALE_QTEE_COMPAT_INC_
#define _ANNIBALE_QTEE_COMPAT_INC_

#define QTEE_UID_COMPAT_APPLOADER       122u

#define QTEE_COMPAT_LOADER_OP_REGION    0u
#define QTEE_COMPAT_LOADER_OP_BUFFER    1u
#define QTEE_COMPAT_LOADER_OP_LOOKUP    2u

#define QTEE_COMPAT_APP_OP_SEND         0u
#define QTEE_COMPAT_APP_OP_DISCONNECT   1u
#define QTEE_COMPAT_APP_OP_UNLOAD       2u

#define QTEE_COMPAT_MAX_SLOTS           4u
#define QTEE_COMPAT_MAX_MBN_SIZE        (24u * 1024u * 1024u)
#define QTEE_COMPAT_MAX_PHDRS           32u

struct qtee_elf64_ehdr {
	uint8_t  e_ident[16];
	uint16_t e_type;
	uint16_t e_machine;
	uint32_t e_version;
	uint64_t e_entry;
	uint64_t e_phoff;
	uint64_t e_shoff;
	uint32_t e_flags;
	uint16_t e_ehsize;
	uint16_t e_phentsize;
	uint16_t e_phnum;
	uint16_t e_shentsize;
	uint16_t e_shnum;
	uint16_t e_shstrndx;
} __attribute__((packed));

struct qtee_elf64_phdr {
	uint32_t p_type;
	uint32_t p_flags;
	uint64_t p_offset;
	uint64_t p_vaddr;
	uint64_t p_paddr;
	uint64_t p_filesz;
	uint64_t p_memsz;
	uint64_t p_align;
} __attribute__((packed));

typedef bool (*qtee_fw_reader_fn)(const char *path, uint64_t *size_out, volatile void *dst, uint64_t cap);

/*
 * Compute single-MBN contiguous image size from .mdt bytes and validate all ELF64 program headers.
 * Single-MBN layout used by Qualcomm PIL / CQSEEComCompatAppLoader places segment i at phdr[i].p_offset.
 */
static int
qtee_split_mbn_measure(const uint8_t *mdt, size_t mdt_len, uint32_t *arch_out,
    uint16_t *phnum_out, size_t *total_out)
{
	struct qtee_elf64_ehdr eh;

	if (mdt == NULL || mdt_len < sizeof(eh)) {
		return EINVAL;
	}
	memcpy(&eh, mdt, sizeof(eh));
	if (eh.e_ident[0] != 0x7fu || eh.e_ident[1] != 'E' ||
	    eh.e_ident[2] != 'L' || eh.e_ident[3] != 'F') {
		return ENOEXEC;
	}
	if (eh.e_ident[4] != 2u || eh.e_phentsize != sizeof(struct qtee_elf64_phdr) ||
	    eh.e_phnum == 0 || eh.e_phnum > QTEE_COMPAT_MAX_PHDRS) {
		return ENOEXEC;
	}
	uint64_t ph_end = eh.e_phoff + (uint64_t)eh.e_phnum * sizeof(struct qtee_elf64_phdr);
	if (ph_end > mdt_len) {
		return ENOEXEC;
	}

	uint64_t max_end = ph_end;
	for (uint16_t i = 0; i < eh.e_phnum; i++) {
		struct qtee_elf64_phdr ph;
		memcpy(&ph, mdt + eh.e_phoff + (size_t)i * sizeof(ph), sizeof(ph));
		if (ph.p_filesz == 0) {
			continue;
		}
		if (ph.p_offset > QTEE_COMPAT_MAX_MBN_SIZE ||
		    ph.p_filesz > QTEE_COMPAT_MAX_MBN_SIZE - ph.p_offset) {
			return EFBIG;
		}
		uint64_t end = ph.p_offset + ph.p_filesz;
		if (end > max_end) {
			max_end = end;
		}
	}
	if (max_end == 0 || max_end > QTEE_COMPAT_MAX_MBN_SIZE) {
		return EFBIG;
	}
	if (arch_out != NULL) {
		*arch_out = (eh.e_ident[4] == 2u) ? 2u : 1u;
	}
	if (phnum_out != NULL) {
		*phnum_out = eh.e_phnum;
	}
	*total_out = (size_t)max_end;
	return 0;
}

/*
 * Assemble "image/<fw_base>.mdt" + "image/<fw_base>.b00"..".bNN" into dst[0..dst_cap).
 * Segment 0 (ELF + phdrs) and any hash table segment (p_flags & 0x07000000 == 0x02000000)
 * are taken from .mdt if .bXX is absent, and .bXX always overrides/fills each segment cleanly.
 */
static int
qtee_split_mbn_populate(const char *fw_base, const uint8_t *mdt, size_t mdt_len,
    uint8_t *dst, size_t dst_cap, qtee_fw_reader_fn reader)
{
	struct qtee_elf64_ehdr eh;
	uint16_t phnum = 0;
	size_t total = 0;

	int err = qtee_split_mbn_measure(mdt, mdt_len, NULL, &phnum, &total);
	if (err != 0) {
		return err;
	}
	if (total > dst_cap) {
		return ENOSPC;
	}
	bzero(dst, total);
	memcpy(&eh, mdt, sizeof(eh));

	/* Copy ELF header + program header table to offset 0. */
	size_t hdr_copy = (size_t)(eh.e_phoff + (uint64_t)eh.e_phnum * sizeof(struct qtee_elf64_phdr));
	memcpy(dst, mdt, hdr_copy);

	size_t mdt_cursor = hdr_copy;
	/* Align mdt_cursor only if hash segment sits packed right after phdrs in .mdt. */
	for (uint16_t i = 0; i < phnum; i++) {
		struct qtee_elf64_phdr ph;
		char seg_path[128];
		uint64_t seg_sz = 0;

		memcpy(&ph, mdt + eh.e_phoff + (size_t)i * sizeof(ph), sizeof(ph));
		if (ph.p_filesz == 0) {
			continue;
		}
		snprintf(seg_path, sizeof(seg_path), "image/%s.b%02u", fw_base, (unsigned)i);
		if (reader(seg_path, &seg_sz, dst + ph.p_offset, ph.p_filesz)) {
			if (seg_sz != ph.p_filesz) {
				return EIO;
			}
			if (mdt_cursor + ph.p_filesz <= mdt_len && ((ph.p_flags >> 24) & 7u) == 2u) {
				mdt_cursor += (size_t)ph.p_filesz;
			}
			continue;
		}
		/* Segment 0 (ELF+phdrs) is already copied; hash segment may also live solely in .mdt. */
		if (ph.p_offset == 0 && ph.p_filesz <= hdr_copy) {
			continue;
		}
		if (mdt_cursor + ph.p_filesz <= mdt_len) {
			memcpy(dst + ph.p_offset, mdt + mdt_cursor, (size_t)ph.p_filesz);
			mdt_cursor += (size_t)ph.p_filesz;
			continue;
		}
		return ENOENT;
	}
	return 0;
}

#ifndef ANNIBALE_FP_HOST_TEST

extern bool annibale_ufs_fat16_path_read(const char *path, uint64_t *size_out,
    volatile void *dst_buf, uint64_t dst_cap);

struct qtee_dyn_region {
	bool            used;
	char            fw_base[32];
	uint32_t        arch_type;
	size_t          image_len;
	struct qtee_shm shm;
	uint32_t        mem_rgn_handle;
	uint32_t        mem_map_handle;
};

/* Dynamic IMemRegion slots use objid 16..(15 + QTEE_COMPAT_MAX_SLOTS), distinct from listeners 1..4. */
#define QTEE_DYN_RGN_OBJID_BASE 16u

static struct qtee_dyn_region qtee_dyn_regions[QTEE_COMPAT_MAX_SLOTS];
static uint32_t qtee_compat_loader_obj;

static struct qtee_dyn_region *
qtee_dyn_region_by_objid(uint16_t objid)
{
	if (objid < QTEE_DYN_RGN_OBJID_BASE) {
		return NULL;
	}
	uint32_t slot = (uint32_t)(objid - QTEE_DYN_RGN_OBJID_BASE);
	if (slot >= QTEE_COMPAT_MAX_SLOTS || !qtee_dyn_regions[slot].used) {
		return NULL;
	}
	return &qtee_dyn_regions[slot];
}

static int
qtee_ensure_compat_loader_locked(void)
{
	if (qtee_compat_loader_obj != QTEE_OBJ_NULL) {
		return 0;
	}
	return qtee_client_env_open(QTEE_UID_COMPAT_APPLOADER, &qtee_compat_loader_obj);
}

static int
qtee_prepare_split_region_locked(const char *fw_base, struct qtee_dyn_region **rgn_out)
{
	int free_slot = -1;

	for (uint32_t i = 0; i < QTEE_COMPAT_MAX_SLOTS; i++) {
		if (qtee_dyn_regions[i].used) {
			if (strcmp(qtee_dyn_regions[i].fw_base, fw_base) == 0) {
				*rgn_out = &qtee_dyn_regions[i];
				return 0;
			}
		} else if (free_slot < 0) {
			free_slot = (int)i;
		}
	}
	if (free_slot < 0) {
		return ENOMEM;
	}

	char mdt_path[128];
	uint64_t mdt_sz = 0;
	snprintf(mdt_path, sizeof(mdt_path), "image/%s.mdt", fw_base);
	if (!annibale_ufs_fat16_path_read(mdt_path, &mdt_sz, NULL, 0) ||
	    mdt_sz < sizeof(struct qtee_elf64_ehdr) || mdt_sz > 262144u) {
		printf("qtee: split fw %s missing or invalid size (%llu)\n",
		    mdt_path, (unsigned long long)mdt_sz);
		return ENOENT;
	}
	uint8_t *mdt_buf = kalloc_data((size_t)mdt_sz, Z_WAITOK);
	if (mdt_buf == NULL) {
		return ENOMEM;
	}
	if (!annibale_ufs_fat16_path_read(mdt_path, &mdt_sz, mdt_buf, mdt_sz)) {
		kfree_data(mdt_buf, (size_t)mdt_sz);
		return EIO;
	}

	uint32_t arch = 2u;
	size_t mbn_total = 0;
	int err = qtee_split_mbn_measure(mdt_buf, (size_t)mdt_sz, &arch, NULL, &mbn_total);
	if (err != 0) {
		kfree_data(mdt_buf, (size_t)mdt_sz);
		return err;
	}

	struct qtee_dyn_region *r = &qtee_dyn_regions[free_slot];
	bzero(r, sizeof(*r));
	err = qtee_shm_alloc(&r->shm, mbn_total);
	if (err != 0) {
		kfree_data(mdt_buf, (size_t)mdt_sz);
		return err;
	}

	err = qtee_split_mbn_populate(fw_base, mdt_buf, (size_t)mdt_sz,
	    r->shm.va, r->shm.size, annibale_ufs_fat16_path_read);
	kfree_data(mdt_buf, (size_t)mdt_sz);
	if (err != 0) {
		/* Keep ShmBridge allocation out of general reuse; mark slot unused only if unregistered. */
		if (!r->shm.registered) {
			kmem_free(kernel_map, (vm_offset_t)r->shm.va, r->shm.size);
			bzero(r, sizeof(*r));
		}
		printf("qtee: split fw %s populate failed (%d)\n", fw_base, err);
		return err;
	}

	FlushPoC_DcacheRegion((vm_offset_t)r->shm.va, r->shm.size);
	uint16_t objid = (uint16_t)(QTEE_DYN_RGN_OBJID_BASE + (uint32_t)free_slot);
	r->used = true;
	strlcpy(r->fw_base, fw_base, sizeof(r->fw_base));
	r->arch_type = arch;
	r->image_len = mbn_total;
	r->mem_rgn_handle = QTEE_HANDLE_MAKE_LOCAL(QTEE_MEM_RGN_SRVR_ID, objid);
	r->mem_map_handle = QTEE_HANDLE_MAKE_LOCAL(QTEE_MEM_MAP_SRVR_ID, objid);
	*rgn_out = r;
	printf("qtee: staged split MBN %s (%zu bytes, shm=%zu pa=%#llx objid=%u)\n",
	    fw_base, mbn_total, r->shm.size, (unsigned long long)r->shm.pa, objid);
	return 0;
}

int
annibale_qtee_compat_open_builtin(const char *app_name, struct annibale_qtee_compat_app *app_out)
{
	if (app_name == NULL || app_out == NULL) {
		return EINVAL;
	}
	bzero(app_out, sizeof(*app_out));

	int ie = annibale_qtee_init();
	if (ie != 0) {
		return ie;
	}
	(void)annibale_qtee_vfs_load_apfs();

	size_t nlen = strlen(app_name);
	if (nlen == 0 || nlen > 127u) {
		return EINVAL;
	}

	lck_mtx_lock(&qtee_lock);
	int err = qtee_ensure_compat_loader_locked();
	if (err != 0) {
		lck_mtx_unlock(&qtee_lock);
		return err;
	}
	uint32_t arch_type = 0;
	uint32_t app_obj = QTEE_OBJ_NULL;
	struct qtee_buf_arg bi = { .ptr = __DECONST(char *, app_name), .size = nlen };
	struct qtee_buf_arg bo = { .ptr = &arch_type, .size = sizeof(arch_type) };
	int32_t res = -1;
	err = qtee_invoke(qtee_compat_loader_obj, QTEE_COMPAT_LOADER_OP_LOOKUP,
	    &bi, 1, &bo, 1, NULL, 0, &app_obj, 1, &res);
	lck_mtx_unlock(&qtee_lock);
	(void)annibale_qtee_vfs_flush_apfs();

	if (err != 0 || res != QTEE_OBJ_OK || app_obj == QTEE_OBJ_NULL) {
		printf("qtee: compat lookup(%s) failed (e=%d res=%d obj=%u)\n",
		    app_name, err, res, app_obj);
		return err != 0 ? err : EIO;
	}
	app_out->obj = app_obj;
	app_out->arch_type = (arch_type == 1u || arch_type == 2u) ? arch_type : 2u;
	app_out->rgn_slot = 0;
	app_out->is_external = false;
	return 0;
}

int
annibale_qtee_compat_open_split_fw(const char *fw_base, const char *app_name,
    struct annibale_qtee_compat_app *app_out)
{
	if (fw_base == NULL || app_name == NULL || app_out == NULL) {
		return EINVAL;
	}
	bzero(app_out, sizeof(*app_out));

	int ie = annibale_qtee_init();
	if (ie != 0) {
		return ie;
	}
	(void)annibale_qtee_vfs_load_apfs();

	size_t nlen = strlen(app_name);
	if (nlen == 0 || nlen > 127u) {
		return EINVAL;
	}

	lck_mtx_lock(&qtee_lock);
	int err = qtee_ensure_compat_loader_locked();
	if (err != 0) {
		lck_mtx_unlock(&qtee_lock);
		return err;
	}
	struct qtee_dyn_region *rgn = NULL;
	err = qtee_prepare_split_region_locked(fw_base, &rgn);
	if (err != 0) {
		lck_mtx_unlock(&qtee_lock);
		return err;
	}

	uint32_t app_obj = QTEE_OBJ_NULL;
	struct qtee_buf_arg bi = { .ptr = __DECONST(char *, app_name), .size = nlen };
	uint32_t oi = rgn->mem_rgn_handle;
	int32_t res = -1;
	err = qtee_invoke(qtee_compat_loader_obj, QTEE_COMPAT_LOADER_OP_REGION,
	    &bi, 1, NULL, 0, &oi, 1, &app_obj, 1, &res);
	lck_mtx_unlock(&qtee_lock);
	(void)annibale_qtee_vfs_flush_apfs();

	if (err != 0 || res != QTEE_OBJ_OK || app_obj == QTEE_OBJ_NULL) {
		printf("qtee: compat loadFromRegion(%s/%s) failed (e=%d res=%d obj=%u)\n",
		    fw_base, app_name, err, res, app_obj);
		return err != 0 ? err : EIO;
	}
	app_out->obj = app_obj;
	app_out->arch_type = rgn->arch_type;
	app_out->rgn_slot = QTEE_HANDLE_OBJID(rgn->mem_rgn_handle);
	app_out->is_external = true;
	printf("qtee: compat TA %s loaded (obj=%u arch=%u)\n", app_name, app_obj, app_out->arch_type);
	return 0;
}

int
annibale_qtee_compat_send(const struct annibale_qtee_compat_app *app,
    const void *req, size_t req_len, void *rsp, size_t rsp_len)
{
	if (app == NULL || app->obj == QTEE_OBJ_NULL || req == NULL || rsp == NULL ||
	    req_len == 0 || rsp_len == 0 || req_len > 32768u || rsp_len > 69632u) {
		return EINVAL;
	}

	uint8_t *req_echo = kalloc_data(req_len, Z_WAITOK | Z_ZERO);
	if (req_echo == NULL) {
		return ENOMEM;
	}

	uint32_t is64 = (app->arch_type == 2u) ? 1u : 0u;
	struct qtee_buf_arg bi[4] = {
		{ .ptr = __DECONST(void *, req), .size = req_len },
		{ .ptr = rsp,                    .size = rsp_len },
		{ .ptr = NULL,                   .size = 0 },
		{ .ptr = &is64,                  .size = sizeof(is64) },
	};
	struct qtee_buf_arg bo[2] = {
		{ .ptr = req_echo, .size = req_len },
		{ .ptr = rsp,      .size = rsp_len },
	};
	uint32_t oi[4] = { QTEE_OBJ_NULL, QTEE_OBJ_NULL, QTEE_OBJ_NULL, QTEE_OBJ_NULL };
	int32_t res = -1;

	lck_mtx_lock(&qtee_lock);
	int err = qtee_invoke(app->obj, QTEE_COMPAT_APP_OP_SEND,
	    bi, 4, bo, 2, oi, 4, NULL, 0, &res);
	lck_mtx_unlock(&qtee_lock);
	kfree_data(req_echo, req_len);

	(void)annibale_qtee_vfs_flush_apfs();

	if (err != 0 || res != QTEE_OBJ_OK) {
		printf("qtee: compat send(obj=%u req=%zu rsp=%zu) failed (e=%d res=%d)\n",
		    app->obj, req_len, rsp_len, err, res);
		return err != 0 ? err : EIO;
	}
	return 0;
}

void
annibale_qtee_compat_close(struct annibale_qtee_compat_app *app)
{
	if (app == NULL || app->obj == QTEE_OBJ_NULL) {
		return;
	}
	lck_mtx_lock(&qtee_lock);
	int32_t res = 0;
	uint32_t close_op = app->is_external ? QTEE_COMPAT_APP_OP_UNLOAD : QTEE_COMPAT_APP_OP_DISCONNECT;
	(void)qtee_invoke(app->obj, close_op, NULL, 0, NULL, 0, NULL, 0, NULL, 0, &res);
	(void)qtee_invoke(app->obj, QTEE_OP_RELEASE, NULL, 0, NULL, 0, NULL, 0, NULL, 0, &res);
	lck_mtx_unlock(&qtee_lock);

	(void)annibale_qtee_vfs_flush_apfs();
	bzero(app, sizeof(*app));
}

#endif /* !ANNIBALE_FP_HOST_TEST */

#endif /* _ANNIBALE_QTEE_COMPAT_INC_ */
