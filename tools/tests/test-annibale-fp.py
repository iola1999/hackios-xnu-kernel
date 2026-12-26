#!/usr/bin/env python3
"""Host unit tests for QTEE split-MBN assembly, APFS copy-on-write / SFS persistence,
KeyMint QCBOR Gatekeeper uid=501 framing, 80-byte auth_token packing, and FOD coordinate box."""
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
BSD = ROOT / "xnu/files/bsd"
DRIVERS = BSD / "dev/annibale"

HARNESS = r"""
#define ANNIBALE_FP_HOST_TEST 1
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#ifndef MIN
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#endif
#define Z_WAITOK 0
#define Z_ZERO   1

static void *
kalloc_data(size_t sz, int flags)
{
	void *p = (flags & Z_ZERO) ? calloc(1, sz ? sz : 1) : malloc(sz ? sz : 1);
	return p;
}

static void
kfree_data(void *p, size_t sz)
{
	(void)sz;
	free(p);
}

static uint32_t
crc32(uint32_t crc, const void *buf, size_t len)
{
	const uint8_t *p = (const uint8_t *)buf;
	crc = ~crc;
	for (size_t i = 0; i < len; i++) {
		crc ^= p[i];
		for (int b = 0; b < 8; b++) {
			crc = (crc >> 1) ^ (0xedb88320u & (-(crc & 1u)));
		}
	}
	return ~crc;
}

typedef int clock_sec_t;
typedef int clock_nsec_t;
static void clock_get_calendar_nanotime(clock_sec_t *s, clock_nsec_t *ns) { *s = 1700000000; *ns = 0; }
static int annibale_ufs_part_read(const char *part, uint64_t off, void *buf, uint64_t len)
{
	(void)part; (void)off; (void)buf; (void)len;
	return -1;
}
static int ufshc_rpmb_get_info(uint32_t *sm, uint32_t *rw) { *sm = 0; *rw = 1; return -1; }
static int ufshc_rpmb_spo(const void *b, size_t l) { (void)b; (void)l; return -1; }
static int ufshc_rpmb_spi(void *b, size_t l) { (void)b; (void)l; return -1; }

#include "sys/annibale_fp.h"
#include "annibale_qtee_fs.inc"
#include "annibale_qtee_persist.inc"
#include "annibale_qtee_compat.inc"
#include "annibale_fp_hw.inc"
#include "annibale_fp_km.inc"

#define FP_ENROLLEE_ID_STR "501"
static struct fp_id_store saved_ids;
static uint64_t fp_authenticator_id;
static int read_error, write_error, flush_error, transport_error, retrieve_status, delete_status;
static unsigned deletes, writes, invalidations;
static uint8_t reply[144];

static void MiniAppleKeyStoreDropBioUnlock(void) { invalidations++; }
static void MiniAppleCredentialManagerClearAllBiometry(void) { invalidations++; }
static int annibale_qtee_vfs_flush_apfs(void) { return flush_error; }

static int
fp_apfs_rw_exact(const char *path, bool write_mode, void *buf, size_t size)
{
	assert(strcmp(path, FP_IDENTITIES_FILE_PATH) == 0 && size == sizeof(saved_ids));
	if (write_mode) {
		if (write_error) return write_error;
		writes++;
		memcpy(&saved_ids, buf, size);
	} else {
		if (read_error) return read_error;
		memcpy(buf, &saved_ids, size);
	}
	return 0;
}

static int
fp_ta_cmd(uint32_t cmd, void *req, size_t len, void *rsp, size_t size, int32_t *status)
{
	if (cmd == QFP_CMD_RETRIEVE_ENROLLEE_VER) {
		assert(len == 48 && size == sizeof(reply));
		memcpy(rsp, reply, size);
		*status = retrieve_status;
	} else {
		assert(cmd == QFP_CMD_DELETE_FINGER_VER && len == 64);
		assert(strcmp((char *)req + 45, "2") == 0);
		deletes++;
		*status = delete_status;
	}
	return transport_error;
}

#include "annibale_fp_ids.inc"

static void
test_preserve_existing_identity(void)
{
	read_error = EIO;
	assert(fp_ids_load_once() == EIO && !fp_ids_loaded);
	read_error = 0;
	assert(fp_ids_load_once() == EIO && !fp_ids_loaded);
	read_error = ENOENT;
	assert(fp_ids_load_once() == 0);
	assert(fp_verify_enrollee(&fp_ids, NULL, NULL) == 0 && !writes);
	struct fp_id_store next = fp_ids;
	next.items[0] = (struct annibale_fp_identity_rec){ .uid = 501, .slot_id = 1, .uuid = { 1 } };
	next.count = 1;
	reply[136] = 1;
	reply[56] = '1';
	assert(fp_commit_ids(&next) == 0 && writes == 1);
	struct fp_id_store first = saved_ids;
	retrieve_status = -1;
	assert(fp_verify_enrollee(&fp_ids, NULL, NULL) != 0);
	retrieve_status = 0;
	reply[136] = 0;
	assert(fp_verify_enrollee(&fp_ids, NULL, NULL) == ESTALE);
	reply[136] = 6;
	assert(fp_verify_enrollee(&fp_ids, NULL, NULL) == EPROTO);
	reply[136] = 2;
	reply[72] = '1';
	assert(fp_verify_enrollee(&fp_ids, NULL, NULL) == EPROTO);
	reply[72] = '2';
	assert(fp_verify_enrollee(&fp_ids, NULL, NULL) == ESTALE);
	assert(!memcmp(&fp_ids, &first, sizeof(first)) && writes == 1);
	next.items[1] = (struct annibale_fp_identity_rec){ .uid = 501, .slot_id = 2, .uuid = { 1 } };
	next.count = 2;
	assert(fp_commit_ids(&next) == EINVAL && writes == 1);
	next.items[1].uuid[0] = 2;
	assert(fp_commit_ids(&next) == 0 && writes == 2);
	struct annibale_fp_delete_req dr = { .mode = ANNIBALE_FP_DELETE_BY_UUID, .uid = 502, .uuid = { 2 } };
	assert(fp_delete_ids(&dr) == ENOENT && !deletes);
	dr.uid = 501;
	delete_status = -1;
	assert(fp_delete_ids(&dr) == EIO && deletes == 1);
	delete_status = 0;
	transport_error = ETIMEDOUT;
	assert(fp_delete_ids(&dr) == ETIMEDOUT && deletes == 2);
	transport_error = 0;
	assert(fp_delete_ids(&dr) == ESTALE);
	reply[136] = 1;
	reply[56] = '2';
	assert(fp_delete_ids(&dr) == ESTALE);
	reply[56] = '1';
	flush_error = EIO;
	assert(fp_delete_ids(&dr) == EIO);
	flush_error = 0;
	write_error = ENOSPC;
	assert(fp_delete_ids(&dr) == ENOSPC);
	assert(!memcmp(&fp_ids, &next, sizeof(next)) && !memcmp(&saved_ids, &next, sizeof(next)) && writes == 2);
	write_error = 0;
	invalidations = 0;
	assert(fp_delete_ids(&dr) == 0 && writes == 3 && invalidations == 2);
	assert(!memcmp(&saved_ids, &first, sizeof(first)));
	fp_ids_loaded = false;
	read_error = 0;
	assert(fp_ids_load_once() == 0 && !memcmp(&fp_ids, &first, sizeof(first)));
}

/* Mock split-firmware segments for qtee_split_mbn_populate test. */
static uint8_t mock_b02[128];
static uint8_t mock_b03[64];

static bool
mock_fw_reader(const char *path, uint64_t *size_out, volatile void *dst, uint64_t cap)
{
	if (strcmp(path, "image/mockta.b02") == 0) {
		*size_out = sizeof(mock_b02);
		if (dst != NULL) {
			assert(cap >= sizeof(mock_b02));
			memcpy((void *)dst, mock_b02, sizeof(mock_b02));
		}
		return true;
	}
	if (strcmp(path, "image/mockta.b03") == 0) {
		*size_out = sizeof(mock_b03);
		if (dst != NULL) {
			assert(cap >= sizeof(mock_b03));
			memcpy((void *)dst, mock_b03, sizeof(mock_b03));
		}
		return true;
	}
	return false;
}

static void
test_split_mbn_assembly(void)
{
	uint8_t mdt[512];
	memset(mdt, 0, sizeof(mdt));
	for (size_t i = 0; i < sizeof(mock_b02); i++) mock_b02[i] = (uint8_t)(0x40 + i);
	for (size_t i = 0; i < sizeof(mock_b03); i++) mock_b03[i] = (uint8_t)(0xa0 + i);

	struct qtee_elf64_ehdr eh = {};
	eh.e_ident[0] = 0x7f; eh.e_ident[1] = 'E'; eh.e_ident[2] = 'L'; eh.e_ident[3] = 'F';
	eh.e_ident[4] = 2; /* ELFCLASS64 */
	eh.e_phoff = sizeof(eh);
	eh.e_phentsize = sizeof(struct qtee_elf64_phdr);
	eh.e_phnum = 4;
	memcpy(mdt, &eh, sizeof(eh));

	size_t hdr_sz = sizeof(eh) + 4 * sizeof(struct qtee_elf64_phdr);
	struct qtee_elf64_phdr ph[4] = {};
	/* ph[0]: ELF + phdrs */
	ph[0].p_type = 0; ph[0].p_flags = 0x07000000u; ph[0].p_offset = 0; ph[0].p_filesz = hdr_sz;
	/* ph[1]: hash segment packed inside .mdt right after phdrs, placed at 0x2000 in single MBN */
	ph[1].p_type = 0; ph[1].p_flags = 0x02000000u; ph[1].p_offset = 0x2000; ph[1].p_filesz = 48;
	/* ph[2]: code segment in .b02 at 0x1000 */
	ph[2].p_type = 1; ph[2].p_flags = 0x5u; ph[2].p_offset = 0x1000; ph[2].p_filesz = sizeof(mock_b02);
	/* ph[3]: data segment in .b03 at 0x3000 */
	ph[3].p_type = 1; ph[3].p_flags = 0x6u; ph[3].p_offset = 0x3000; ph[3].p_filesz = sizeof(mock_b03);
	memcpy(mdt + sizeof(eh), ph, sizeof(ph));
	memset(mdt + hdr_sz, 0x77, 48);

	uint32_t arch = 0;
	uint16_t phnum = 0;
	size_t total = 0;
	assert(qtee_split_mbn_measure(mdt, hdr_sz + 48, &arch, &phnum, &total) == 0);
	assert(arch == 2u && phnum == 4u && total == 0x3000 + sizeof(mock_b03));

	uint8_t *assembled = calloc(1, total);
	assert(assembled != NULL);
	assert(qtee_split_mbn_populate("mockta", mdt, hdr_sz + 48, assembled, total, mock_fw_reader) == 0);
	assert(memcmp(assembled, mdt, hdr_sz) == 0);
	assert(memcmp(assembled + 0x1000, mock_b02, sizeof(mock_b02)) == 0);
	assert(assembled[0x2000] == 0x77 && assembled[0x2000 + 47] == 0x77);
	assert(memcmp(assembled + 0x3000, mock_b03, sizeof(mock_b03)) == 0);
	free(assembled);
}

static void
test_qtee_vfs_cow_and_sfs_persistence(void)
{
	/* Seed a read-only UFS persist file and an untouched license file. */
	const uint8_t orig_cal[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };
	const uint8_t orig_del[4] = { 9, 9, 9, 9 };
	assert(qtee_vfs_create_file("/persist/fingerprint/sub_plut.bin", orig_cal, sizeof(orig_cal)) >= 0);
	assert(qtee_vfs_create_file("/persist/fingerprint/old_tmp.bin", orig_del, sizeof(orig_del)) >= 0);
	assert(!qtee_ovl_dirty && !qtee_sfs_dirty);

	/* Simulate fingerpr_ann writing SFS template + updating persist_storage.bin + unlinking old_tmp.bin. */
	const uint8_t sfs_tpl[16] = "ios_sfs_tpl_501";
	int sidx = qtee_vfs_create_file("/data/vendor/fingerprint_ios/<SFs=501_1>", sfs_tpl, sizeof(sfs_tpl));
	assert(sidx >= 0);
	qtee_vfs_note_mutation("/data/vendor/fingerprint_ios/<SFs=501_1>", sidx, false);
	assert(qtee_sfs_dirty);

	const uint8_t new_ps[6] = { 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff };
	int pidx = qtee_vfs_create_file("/persist/fingerprint/persist_storage.bin", new_ps, sizeof(new_ps));
	assert(pidx >= 0);
	qtee_vfs_note_mutation("/persist/fingerprint/persist_storage.bin", pidx, false);

	int didx = qtee_vfs_find("/persist/fingerprint/old_tmp.bin");
	assert(didx >= 0);
	kfree_data(qtee_vfs_nodes[didx].data, qtee_vfs_nodes[didx].cap);
	qtee_vfs_total_bytes -= qtee_vfs_nodes[didx].cap;
	bzero(&qtee_vfs_nodes[didx], sizeof(qtee_vfs_nodes[didx]));
	qtee_vfs_note_mutation("/persist/fingerprint/old_tmp.bin", didx, true);
	assert(qtee_ovl_dirty);

	size_t sfs_len = 0, ovl_len = 0;
	uint8_t *sfs_blob = qtee_vfs_serialize_tree_locked(0, 1, &sfs_len);
	uint8_t *ovl_blob = qtee_vfs_serialize_tree_locked(1, 2, &ovl_len);
	assert(sfs_blob != NULL && ovl_blob != NULL);

	/* Corrupt check: flipping a byte must fail CRC32 validation. */
	sfs_blob[sfs_len - 1] ^= 0x01;
	assert(!qtee_vfs_validate_blob(sfs_blob, sfs_len, NULL));
	sfs_blob[sfs_len - 1] ^= 0x01;
	uint64_t g = 0;
	assert(qtee_vfs_validate_blob(sfs_blob, sfs_len, &g) && g == 1);

	/* Reset entire VFS to simulate cold reboot: re-seed read-only UFS persist, then replay APFS blobs. */
	for (uint32_t i = 0; i < QTEE_VFS_MAX_NODES; i++) {
		if (qtee_vfs_nodes[i].used && qtee_vfs_nodes[i].data != NULL) {
			kfree_data(qtee_vfs_nodes[i].data, qtee_vfs_nodes[i].cap);
		}
	}
	bzero(qtee_vfs_nodes, sizeof(qtee_vfs_nodes));
	bzero(qtee_node_ovl_dirty, sizeof(qtee_node_ovl_dirty));
	bzero(qtee_ovl_tombstones, sizeof(qtee_ovl_tombstones));
	qtee_vfs_total_bytes = 0;

	assert(qtee_vfs_create_file("/persist/fingerprint/sub_plut.bin", orig_cal, sizeof(orig_cal)) >= 0);
	assert(qtee_vfs_create_file("/persist/fingerprint/old_tmp.bin", orig_del, sizeof(orig_del)) >= 0);

	assert(qtee_vfs_apply_blob_locked(1, ovl_blob, ovl_len) == 0);
	assert(qtee_vfs_apply_blob_locked(0, sfs_blob, sfs_len) == 0);

	/* Untouched factory calibration survived; deleted file stayed deleted; overlaid & SFS files restored. */
	int cal_i = qtee_vfs_find("/persist/fingerprint/sub_plut.bin");
	assert(cal_i >= 0 && qtee_vfs_nodes[cal_i].size == sizeof(orig_cal) &&
	    memcmp(qtee_vfs_nodes[cal_i].data, orig_cal, sizeof(orig_cal)) == 0);
	assert(qtee_vfs_find("/persist/fingerprint/old_tmp.bin") < 0);
	int ps_i = qtee_vfs_find("/persist/fingerprint/persist_storage.bin");
	assert(ps_i >= 0 && qtee_vfs_nodes[ps_i].size == sizeof(new_ps) &&
	    memcmp(qtee_vfs_nodes[ps_i].data, new_ps, sizeof(new_ps)) == 0);
	int tpl_i = qtee_vfs_find("/data/vendor/fingerprint_ios/<SFs=501_1>");
	assert(tpl_i >= 0 && qtee_vfs_nodes[tpl_i].size == sizeof(sfs_tpl) &&
	    memcmp(qtee_vfs_nodes[tpl_i].data, sfs_tpl, sizeof(sfs_tpl)) == 0);

	/* Also exercise FS listener open + write + close directly to verify dirty hook wiring. */
	uint8_t fsbuf[20064];
	memset(fsbuf, 0, sizeof(fsbuf));
	qtee_wr_u32(fsbuf + 0, 514u); /* open */
	strlcpy((char *)(fsbuf + 4), "/data/vendor/fingerprint_ios/listener_test.dat", 256);
	qtee_wr_u32(fsbuf + 0x104, QTEE_LINUX_O_RDWR | QTEE_LINUX_O_CREAT | QTEE_LINUX_O_TRUNC);
	qtee_sfs_dirty = false;
	qtee_listener_dispatch_fs(fsbuf, sizeof(fsbuf));
	int32_t lfd = (int32_t)qtee_rd_u32(fsbuf + 4);
	assert(lfd >= 1 && qtee_sfs_dirty);
	memset(fsbuf, 0, sizeof(fsbuf));
	qtee_wr_u32(fsbuf + 0, 521u); /* close */
	qtee_wr_u32(fsbuf + 4, (uint32_t)lfd);
	qtee_listener_dispatch_fs(fsbuf, sizeof(fsbuf));

	/* Exercise cmd=536 (file_get_partition_free_size) and cmd=531 (remove). */
	memset(fsbuf, 0, sizeof(fsbuf));
	qtee_wr_u32(fsbuf + 0, 536u);
	strlcpy((char *)(fsbuf + 4), "persist", 256);
	qtee_listener_dispatch_fs(fsbuf, sizeof(fsbuf));
	assert(qtee_rd_u32(fsbuf + 0) == 536u && (int32_t)qtee_rd_u32(fsbuf + 12) == 0);
	assert(qtee_rd_u64(fsbuf + 4) > 1024u * 1024u);

	memset(fsbuf, 0, sizeof(fsbuf));
	qtee_wr_u32(fsbuf + 0, 531u); /* remove existing */
	strlcpy((char *)(fsbuf + 4), "/data/vendor/fingerprint_ios/listener_test.dat", 256);
	qtee_listener_dispatch_fs(fsbuf, sizeof(fsbuf));
	assert((int32_t)qtee_rd_u32(fsbuf + 4) == 0 && qtee_vfs_find("/data/vendor/fingerprint_ios/listener_test.dat") < 0);

	memset(fsbuf, 0, sizeof(fsbuf));
	qtee_wr_u32(fsbuf + 0, 531u); /* remove missing -> -1 + ENOENT */
	strlcpy((char *)(fsbuf + 4), "/data/vendor/fingerprint_ios/listener_test.dat", 256);
	qtee_listener_dispatch_fs(fsbuf, sizeof(fsbuf));
	assert((int32_t)qtee_rd_u32(fsbuf + 4) == -1 && qtee_fs_last_errno == ENOENT);

	/* Exercise lid=0x7000 GPFILE_SERVICE (cmnlib qsee_sfs_*) + SFS snapshot persistence. */
	memset(fsbuf, 0, sizeof(fsbuf));
	qtee_wr_u32(fsbuf + 0, 12u); /* gpFileCheckVersion */
	qtee_listener_dispatch_gpfs(fsbuf, sizeof(fsbuf));
	assert(qtee_rd_u32(fsbuf + 4) == 2u && (int32_t)qtee_rd_u32(fsbuf + 8) == 0);

	memset(fsbuf, 0, sizeof(fsbuf));
	qtee_wr_u32(fsbuf + 0, 0u); /* gpFileRead missing -> positive ENOENT (2) */
	strlcpy((char *)(fsbuf + 4), "app_fp_ios/0", 255);
	qtee_wr_u32(fsbuf + 0x104u, 0);
	qtee_wr_u32(fsbuf + 0x108u, 64);
	qtee_listener_dispatch_gpfs(fsbuf, sizeof(fsbuf));
	assert((int32_t)qtee_rd_u32(fsbuf + 4) == 2 && qtee_rd_u32(fsbuf + 8) == 0);

	/* Multi-chunk gpFileWrite (chunk 0 backup=1, chunk 1 backup=0), then gpFileRename + gpFileRead + sfs replay. */
	qtee_sfs_dirty = false;
	memset(fsbuf, 0, sizeof(fsbuf));
	qtee_wr_u32(fsbuf + 0, 1u);
	strlcpy((char *)(fsbuf + 4), "app_fp_ios/0.tmp", 255);
	qtee_wr_u32(fsbuf + 0x104u, 0);
	qtee_wr_u32(fsbuf + 0x108u, 4);
	qtee_wr_u32(fsbuf + 0x10cu, 1u);
	memcpy(fsbuf + 0x110u, "ABCD", 4);
	qtee_listener_dispatch_gpfs(fsbuf, sizeof(fsbuf));
	assert((int32_t)qtee_rd_u32(fsbuf + 4) == 0 && qtee_rd_u32(fsbuf + 8) == 4u && qtee_sfs_dirty);

	memset(fsbuf, 0, sizeof(fsbuf));
	qtee_wr_u32(fsbuf + 0, 1u);
	strlcpy((char *)(fsbuf + 4), "app_fp_ios/0.tmp", 255);
	qtee_wr_u32(fsbuf + 0x104u, 4);
	qtee_wr_u32(fsbuf + 0x108u, 4);
	qtee_wr_u32(fsbuf + 0x10cu, 0u);
	memcpy(fsbuf + 0x110u, "EFGH", 4);
	qtee_listener_dispatch_gpfs(fsbuf, sizeof(fsbuf));
	assert((int32_t)qtee_rd_u32(fsbuf + 4) == 0 && qtee_rd_u32(fsbuf + 8) == 4u);

	memset(fsbuf, 0, sizeof(fsbuf));
	qtee_wr_u32(fsbuf + 0, 3u); /* gpFileRename */
	strlcpy((char *)(fsbuf + 4), "app_fp_ios/0.tmp", 255);
	strlcpy((char *)(fsbuf + 0x104u), "app_fp_ios/0", 255);
	qtee_listener_dispatch_gpfs(fsbuf, sizeof(fsbuf));
	assert((int32_t)qtee_rd_u32(fsbuf + 4) == 0);

	size_t gp_sfs_len = 0;
	uint8_t *gp_sfs_blob = qtee_vfs_serialize_tree_locked(0, 3, &gp_sfs_len);
	assert(gp_sfs_blob != NULL);

	memset(fsbuf, 0, sizeof(fsbuf));
	qtee_wr_u32(fsbuf + 0, 2u); /* gpFileRemove */
	strlcpy((char *)(fsbuf + 4), "app_fp_ios/0", 255);
	qtee_listener_dispatch_gpfs(fsbuf, sizeof(fsbuf));
	assert((int32_t)qtee_rd_u32(fsbuf + 4) == 0);

	assert(qtee_vfs_apply_blob_locked(0, gp_sfs_blob, gp_sfs_len) == 0);
	memset(fsbuf, 0, sizeof(fsbuf));
	qtee_wr_u32(fsbuf + 0, 0u); /* gpFileRead restored file */
	strlcpy((char *)(fsbuf + 4), "app_fp_ios/0", 255);
	qtee_wr_u32(fsbuf + 0x104u, 0);
	qtee_wr_u32(fsbuf + 0x108u, 16);
	qtee_listener_dispatch_gpfs(fsbuf, sizeof(fsbuf));
	assert((int32_t)qtee_rd_u32(fsbuf + 4) == 0 && qtee_rd_u32(fsbuf + 8) == 8u);
	assert(memcmp(fsbuf + 12u, "ABCDEFGH", 8) == 0);
	assert(qtee_vfs_ensure_dir("/data/vendor/fpdump/qfs4008") < 0);
	assert(qtee_vfs_create_file("/data/vendor/fpdump/qfs4008/dump.bin", (const uint8_t *)"X", 1) < 0);
	kfree_data(gp_sfs_blob, gp_sfs_len);

	/* Factory BGE files on UFS persist must never persist permanent tombstones across reboots. */
	static const uint8_t mock_bge[] = { 0xb6, 0xe0, 0x00, 0x01 };
	assert(!qtee_path_is_ios_sfs("/data/vendor/fpdump/qfs4008/meta/bge_00000000.dat"));
	assert(qtee_path_is_ios_sfs("/data/vendor/fingerprint_ios/gpfs_0/app_fp_ios/0"));
	assert(qtee_vfs_create_file("/persist/fingerprint/meta/bge_00000000.dat", mock_bge, sizeof(mock_bge)) >= 0);
	memset(fsbuf, 0, sizeof(fsbuf));
	qtee_wr_u32(fsbuf + 0, 524u); /* unlink */
	strlcpy((char *)(fsbuf + 4), "/persist/fingerprint/meta/bge_00000000.dat", 256);
	qtee_listener_dispatch_fs(fsbuf, sizeof(fsbuf));
	assert((int32_t)qtee_rd_u32(fsbuf + 4) == 0 && qtee_vfs_find("/persist/fingerprint/meta/bge_00000000.dat") < 0);
	size_t bge_ovl_len = 0;
	uint8_t *bge_ovl_blob = qtee_vfs_serialize_tree_locked(1, 9, &bge_ovl_len);
	assert(bge_ovl_blob != NULL);
	assert(qtee_vfs_create_file("/persist/fingerprint/meta/bge_00000000.dat", mock_bge, sizeof(mock_bge)) >= 0);
	assert(qtee_vfs_apply_blob_locked(1, bge_ovl_blob, bge_ovl_len) == 0);
	assert(qtee_vfs_find("/persist/fingerprint/meta/bge_00000000.dat") >= 0);
	kfree_data(bge_ovl_blob, bge_ovl_len);

	kfree_data(sfs_blob, sfs_len);
	kfree_data(ovl_blob, ovl_len);
}

static void
test_keymint_cbor_and_authtoken(void)
{
	/* 1. 0x220e request/response + 0x220f request encoding */
	uint8_t hreq[16] = { 0 };
	assert(fp_km_encode_get_hmac_params(hreq, sizeof(hreq)) == 4 && fp_le32(hreq) == 0x220eu);
	uint8_t rsp[128] = { 0 };
	uint8_t seed[32], nonce[32];
	for (int i = 0; i < 32; i++) {
		seed[i] = (uint8_t)(0x10 + i);
		nonce[i] = (uint8_t)(0x80 + i);
	}
	size_t p = 8;
	p += fp_cbor_put_head(rsp + p, sizeof(rsp) - p, 5, 2);
	p += fp_cbor_put_head(rsp + p, sizeof(rsp) - p, 0, 41);
	p += fp_cbor_put_bstr(rsp + p, sizeof(rsp) - p, seed, 32);
	p += fp_cbor_put_head(rsp + p, sizeof(rsp) - p, 0, 42);
	p += fp_cbor_put_bstr(rsp + p, sizeof(rsp) - p, nonce, 32);
	fp_put_le32(rsp + 0, 0);
	fp_put_le32(rsp + 4, (uint32_t)(p - 8));

	uint8_t out_seed[32] = { 0 }, out_nonce[32] = { 0 };
	assert(fp_km_decode_hmac_params(rsp, sizeof(rsp), out_seed, out_nonce) == 0);
	assert(memcmp(out_seed, seed, 32) == 0 && memcmp(out_nonce, nonce, 32) == 0);

	uint8_t creq[96] = { 0 };
	size_t clen = fp_km_encode_compute_hmac(out_seed, out_nonce, creq, sizeof(creq));
	assert(clen == 4 + 1 + 2 + 2 + 64);
	assert(fp_le32(creq) == 0x220fu);
	assert(creq[4] == 0xa1 && creq[5] == 0x18 && creq[6] == 43 && creq[7] == 0x58 && creq[8] == 64);
	assert(memcmp(creq + 9, seed, 32) == 0 && memcmp(creq + 41, nonce, 32) == 0);

	/* 2. 0x21001 GK_ENROLL uid=501 + 0x21003 uid!=0 guard */
	uint8_t zero_del[32];
	assert(fp_km_encode_gk_delete_user(0, zero_del, sizeof(zero_del)) == 0);
	assert(fp_km_encode_gk_delete_user(501, zero_del, sizeof(zero_del)) > 4);

	uint8_t secret[32];
	memset(secret, 0x5a, sizeof(secret));
	uint8_t ereq[64] = { 0 };
	size_t elen = fp_km_encode_gk_enroll(501, secret, ereq, sizeof(ereq));
	assert(elen == 4 + 1 + 1 + 3 + 1 + 2 + 32);
	assert(fp_le32(ereq) == 0x21001u);

	uint8_t handle_in[58] = { 0 };
	handle_in[0] = 0;
	fp_put_le64(handle_in + 1, 0x1122334455667788ULL);
	memset(rsp, 0, sizeof(rsp));
	p = 8;
	p += fp_cbor_put_head(rsp + p, sizeof(rsp) - p, 5, 1);
	p += fp_cbor_put_head(rsp + p, sizeof(rsp) - p, 0, 0);
	p += fp_cbor_put_bstr(rsp + p, sizeof(rsp) - p, handle_in, 58);
	fp_put_le32(rsp + 0, 0);
	fp_put_le32(rsp + 4, (uint32_t)(p - 8));

	uint8_t handle_out[58] = { 0 };
	uint64_t sid = 0;
	/* Key 0 must be ignored (-4); SM8750 keymaster64 serializeEnroll (0x29574) emits indefinite map {6: handle[58]}. */
	assert(fp_km_decode_gk_enroll(rsp, sizeof(rsp), handle_out, &sid) == -4);

	memset(rsp, 0, sizeof(rsp));
	p = 8;
	rsp[p++] = 0xbfu;
	p += fp_cbor_put_head(rsp + p, sizeof(rsp) - p, 0, 6);
	p += fp_cbor_put_bstr(rsp + p, sizeof(rsp) - p, handle_in, 58);
	rsp[p++] = 0xffu;
	fp_put_le32(rsp + 0, 0);
	fp_put_le32(rsp + 4, (uint32_t)(p - 8));
	assert(fp_km_decode_gk_enroll(rsp, sizeof(rsp), handle_out, &sid) == 0);
	assert(sid == 0x1122334455667788ULL);

	uint8_t vreq_buf[160] = { 0 };
	size_t vreq_len = fp_km_encode_gk_verify(501, 0xdeadbeefcafebabeULL, handle_out, secret, vreq_buf, sizeof(vreq_buf));
	assert(vreq_len > 90 && fp_le32(vreq_buf) == 0x21002u);

	/* 3. Indefinite-length 0x21002 GK_VERIFY response -> 80-byte fingerpr_ann auth_token */
	uint8_t vrsp[160] = { 0 };
	uint8_t hmac[32];
	for (int i = 0; i < 32; i++) hmac[i] = (uint8_t)(0xc0 + i);
	p = 8;
	vrsp[p++] = 0xbfu; /* indefinite map */
	p += fp_cbor_put_head(vrsp + p, sizeof(vrsp) - p, 0, 11);
	p += fp_cbor_put_head(vrsp + p, sizeof(vrsp) - p, 0, 0);
	p += fp_cbor_put_head(vrsp + p, sizeof(vrsp) - p, 0, 4);
	p += fp_cbor_put_head(vrsp + p, sizeof(vrsp) - p, 0, 0xdeadbeefcafebabeULL);
	p += fp_cbor_put_head(vrsp + p, sizeof(vrsp) - p, 0, 12);
	p += fp_cbor_put_head(vrsp + p, sizeof(vrsp) - p, 0, sid);
	p += fp_cbor_put_head(vrsp + p, sizeof(vrsp) - p, 0, 13);
	p += fp_cbor_put_head(vrsp + p, sizeof(vrsp) - p, 0, 0);
	p += fp_cbor_put_head(vrsp + p, sizeof(vrsp) - p, 0, 14);
	p += fp_cbor_put_head(vrsp + p, sizeof(vrsp) - p, 0, 0x01000000u); /* network order HW_AUTH_PASSWORD=1 read as LE u32 */
	p += fp_cbor_put_head(vrsp + p, sizeof(vrsp) - p, 0, 15);
	p += fp_cbor_put_head(vrsp + p, sizeof(vrsp) - p, 0, 0x7856341200000000ULL);
	p += fp_cbor_put_head(vrsp + p, sizeof(vrsp) - p, 0, 16);
	p += fp_cbor_put_bstr(vrsp + p, sizeof(vrsp) - p, hmac, 32);
	vrsp[p++] = 0xffu;
	fp_put_le32(vrsp + 0, 0);
	fp_put_le32(vrsp + 4, (uint32_t)(p - 8));

	uint8_t tok[80] = { 0 };
	assert(fp_km_decode_gk_verify_to_token(vrsp, sizeof(vrsp), tok) == 0);
	assert(tok[0] == 0);
	assert(fp_le64(tok + 8) == 0xdeadbeefcafebabeULL);
	assert(fp_le64(tok + 16) == sid);
	assert(fp_le64(tok + 24) == 0ULL);
	/* Network-order bytes 00 00 00 01 preserved at +32 for qfp_verify_hmac */
	assert(tok[32] == 0x00 && tok[33] == 0x00 && tok[34] == 0x00 && tok[35] == 0x01);
	assert(tok[44] == 0x12 && tok[45] == 0x34 && tok[46] == 0x56 && tok[47] == 0x78);
	assert(memcmp(tok + 48, hmac, 32) == 0);
}

static void
test_fod_box_scaling(void)
{
	uint32_t px = 0, py = 0;
	/* Center of K90 ultrasonic FOD (578, 1904) in 0..65535 Goodix normalized space */
	uint32_t xn = (578u * 65535u) / ANNIBALE_FP_PANEL_W;
	uint32_t yn = (1904u * 65535u) / ANNIBALE_FP_PANEL_H;
	fp_norm_to_panel_px(xn, yn, &px, &py);
	assert(fp_point_in_fod_box(px, py));

	/* Status bar tap (578, 100) must NOT trigger FOD */
	fp_norm_to_panel_px(xn, (100u * 65535u) / ANNIBALE_FP_PANEL_H, &px, &py);
	assert(!fp_point_in_fod_box(px, py));

	/* TEAV AOI parser + 40-byte policy_set_touchinfo packet packing & inner-AOI clamping */
	assert(fp_parse_teav_aoi("0,479,1817,675,1999"));
	uint8_t tev[40] = { 0 };
	fp_pack_touch_event(tev, 7u, 1u, 450u, 2020u, 123456ULL);
	assert(fp_le32(tev + 0) == 7u);
	assert(fp_le32(tev + 4) == 1u);   /* slot_id must be 1..10 */
	assert(fp_le32(tev + 8) == 1u);   /* state = DOWN */
	assert(fp_le32(tev + 12) == 483u && fp_le32(tev + 16) == 1995u);
	assert(fp_le32(tev + 24) == 160u && fp_le32(tev + 28) == 160u);
	assert(fp_le64(tev + 32) == 123456ULL);

	/* Interior touch coordinates must be preserved verbatim for findAOIRegion / findScanCoordinates. */
	fp_pack_touch_event(tev, 8u, 1u, 610u, 1950u, 123500ULL);
	assert(fp_le32(tev + 12) == 610u && fp_le32(tev + 16) == 1950u);

	/* Shared FOD box boundary check used by Goodix 0xd2 ATTN and annibale_fp_notify_touch. */
	assert(annibale_fp_px_in_fod_box(479u - 20u, 1817u - 20u));
	assert(annibale_fp_px_in_fod_box(675u + 20u, 1999u + 20u));
	assert(!annibale_fp_px_in_fod_box(479u - 21u, 1900u));
	assert(!annibale_fp_px_in_fod_box(578u, 1999u + 21u));
}

static void
test_csi_telemetry_and_retry_classification(void)
{
	/* 1. debug_lite ptype=0x05 (plen=163) ultrasonic CSI scan packet decoding */
	uint8_t pkt[163] = { 0 };
	struct fp_dl_csi_metrics m;
	assert(!fp_parse_dl_csi_pkt(pkt, sizeof(pkt), &m));

	pkt[0] = 0x5fu;
	pkt[1] = 0x05u;
	pkt[2] = 163u;
	pkt[3] = 0u;
	pkt[10] = 0x7cu; pkt[11] = 0x01u; /* dur_ms = 380 */
	pkt[15] = 0x11u;                  /* aod_pass=1, iq_pass=1 */
	fp_put_le32(pkt + 16, 78500u);    /* iq_x1e5 = 0.78500 */
	pkt[20] = 88u;                    /* area_pct = 88% */
	pkt[24] = (uint8_t)31;            /* temp_c = 31C */
	fp_put_le32(pkt + 44, 91200u);    /* bg_x1e5 */
	pkt[80] = 0u;                     /* rej_kind = ok */
	pkt[156] = 124u;                  /* px_mean */
	pkt[157] = 39u;                   /* px_std */
	assert(fp_parse_dl_csi_pkt(pkt, sizeof(pkt), &m) && m.valid);
	assert(m.dur_ms == 380u && m.aod_pass == 1u && m.iq_pass == 1u);
	assert(m.iq_x1e5 == 78500u && m.area_pct == 88u && m.temp_c == 31);
	assert(m.bg_x1e5 == 91200u && m.rej_kind == 0u && m.px_mean == 124u && m.px_std == 39u);
	assert(!fp_parse_dl_csi_pkt(pkt, 162u, &m));

	/* 2. Enroll held-finger retry & early-lift classification */
	assert(fp_enroll_should_retry_held(-2, -3, true, 0u, 4u));
	assert(fp_enroll_should_retry_held(-2, -125, true, 1u, 4u));
	assert(fp_enroll_should_retry_held(-2, -2, true, 2u, 4u));
	assert(!fp_enroll_should_retry_held(-2, -3, true, 3u, 4u));  /* max_tries reached */
	assert(!fp_enroll_should_retry_held(-2, -3, false, 0u, 4u)); /* finger lifted */
	assert(!fp_enroll_should_retry_held(-2, -29, true, 0u, 4u)); /* duplicate region must lift */
	assert(!fp_enroll_should_retry_held(2, 0, true, 0u, 4u));    /* accepted step */

	assert(fp_enroll_effective_code(2, 0, false, 200ULL) == 2);
	assert(fp_enroll_effective_code(-2, -3, false, 260ULL) == -16); /* mid-scan early lift -> ScanTooShort */
	assert(fp_enroll_effective_code(-2, -29, false, 260ULL) == -29);
	assert(fp_enroll_effective_code(-2, -3, false, 650ULL) == -3);  /* held >= 420 ms -> genuine partial */
	assert(fp_enroll_effective_code(-2, -3, true, 280ULL) == -3);

	/* 3. Identify HLOS retry & mres[319] genuine mismatch discriminator (0x15f4a0) */
	assert(fp_match_should_retry_held(-1, 0, true, 0u, 4u));     /* low-area landing frame -> retry */
	assert(fp_match_should_retry_held(-1, -5, true, 1u, 4u));    /* marginal IQ landing frame -> retry */
	assert(fp_match_should_retry_held(0, 0, true, 0u, 4u));
	assert(!fp_match_should_retry_held(-1, -123, true, 0u, 4u)); /* full-area high-IQ wrong finger -> stop */
	assert(!fp_match_should_retry_held(1, 0, true, 0u, 4u));     /* matched -> stop */

	assert(fp_match_effective_status(0, 1, 0) == 1);
	assert(fp_match_effective_status(0, -1, -123) == -1);        /* counts toward lockout */
	assert(fp_match_effective_status(0, -1, 0) == 0);            /* partial landing tap, no strike */
	assert(fp_match_effective_status(0, -1, -5) == 0);
	assert(fp_match_effective_status(-7, 1, 0) == 0);
}

int
main(void)
{
	test_preserve_existing_identity();
	test_split_mbn_assembly();
	test_qtee_vfs_cow_and_sfs_persistence();
	test_keymint_cbor_and_authtoken();
	test_fod_box_scaling();
	test_csi_telemetry_and_retry_classification();
	return 0;
}
"""


def main():
    with tempfile.TemporaryDirectory(prefix="annibale-fp-") as directory:
        directory = Path(directory)
        source = directory / "test_fp.c"
        binary = directory / "test_fp"
        source.write_text(HARNESS)
        subprocess.run(
            [
                "clang",
                "-std=gnu11",
                "-Wall",
                "-Wextra",
                "-Wno-unused-function",
                "-Werror",
                "-fsanitize=address,undefined",
                "-I",
                str(DRIVERS),
                "-I",
                str(BSD),
                str(source),
                "-o",
                str(binary),
            ],
            check=True,
        )
        subprocess.run([str(binary)], check=True, timeout=30)
    print("annibale-fp: split-MBN assembly, APFS SFS/CoW persistence, KeyMint QCBOR uid=501 token, FOD box: PASS")


if __name__ == "__main__":
    main()
