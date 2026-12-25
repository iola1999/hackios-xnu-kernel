/*
 * annibale_qtee_persist.inc - APFS persistence for QTEE FS listener (lid 0x0a):
 *   1. /data/vendor/fingerprint_ios/... -> ping-pong snapshots sfs_a.bin / sfs_b.bin
 *   2. /persist/fingerprint/... & /persist/qti_fp/... mutations -> ping-pong copy-on-write
 *      overlay snapshots persist_a.bin / persist_b.bin (UFS persist stays strictly read-only)
 *
 * All APFS vnode I/O runs outside qtee_lock under qtee_persist_lock.
 */

#ifndef _ANNIBALE_QTEE_PERSIST_INC_
#define _ANNIBALE_QTEE_PERSIST_INC_

#ifndef ANNIBALE_FP_HOST_TEST
#include <sys/fcntl.h>
#include <sys/mount.h>
#include <sys/uio.h>
#include <sys/vnode.h>
#include <sys/vnode_if.h>
extern uint32_t crc32(uint32_t crc, const void *buf, size_t len);
#endif

#define QTEE_PERSIST_MAGIC              0x56534651u /* 'QFSV' */
#define QTEE_PERSIST_VERSION            1u
#define QTEE_PERSIST_MAX_BLOB           (8u * 1024u * 1024u)
#define QTEE_PERSIST_MAX_TOMBSTONES     64u

#define QTEE_PERSIST_ENTRY_FILE         1u
#define QTEE_PERSIST_ENTRY_DIR          2u
#define QTEE_PERSIST_ENTRY_TOMBSTONE    3u

#define QTEE_PERSIST_DIR_PATH           "/private/var/annibale/fingerprint"
#define QTEE_PERSIST_SFS_A              "/private/var/annibale/fingerprint/sfs_a.bin"
#define QTEE_PERSIST_SFS_B              "/private/var/annibale/fingerprint/sfs_b.bin"
#define QTEE_PERSIST_OVL_A              "/private/var/annibale/fingerprint/persist_a.bin"
#define QTEE_PERSIST_OVL_B              "/private/var/annibale/fingerprint/persist_b.bin"

struct qtee_persist_hdr {
	uint32_t magic;
	uint32_t version;
	uint64_t generation;
	uint32_t entry_count;
	uint32_t payload_bytes;
	uint32_t payload_crc;
	uint32_t reserved;
} __attribute__((packed));

struct qtee_persist_rec_hdr {
	uint8_t  kind;
	uint8_t  reserved;
	uint16_t path_len;
	uint32_t data_len;
} __attribute__((packed));

struct qtee_persist_tombstone {
	bool used;
	char path[QTEE_VFS_PATH_MAX];
};

static struct qtee_persist_tombstone qtee_ovl_tombstones[QTEE_PERSIST_MAX_TOMBSTONES];
static bool qtee_sfs_dirty;
static bool qtee_ovl_dirty;
static bool qtee_apfs_loaded __attribute__((unused));
static uint64_t qtee_sfs_gen;
static uint64_t qtee_ovl_gen;

/* Remember which /persist/fingerprint paths were modified or created so untouched UFS seed files are not duplicated. */
static bool qtee_node_ovl_dirty[QTEE_VFS_MAX_NODES];

static bool
qtee_path_is_ios_sfs(const char *p)
{
	if (strncmp(p, "/data/vendor/fpdump", 19) == 0 && (p[19] == '/' || p[19] == '\0')) {
		return false;
	}
	if (strncmp(p, "/data/", 6) == 0 || strcmp(p, "/data") == 0) {
		return true;
	}
	if (strncmp(p, "/persist/data/", 14) == 0 &&
	    !(strncmp(p, "/persist/data/pfm", 17) == 0 && (p[17] == '/' || p[17] == '\0'))) {
		return true;
	}
	return false;
}

static bool
qtee_path_is_fp_persist(const char *p)
{
	return (strncmp(p, "/persist/fingerprint", 20) == 0 && (p[20] == '/' || p[20] == '\0')) ||
	    (strncmp(p, "/persist/qti_fp", 15) == 0 && (p[15] == '/' || p[15] == '\0'));
}

/* Factory ultrasonic background estimation matrices on UFS persist must never be tombstoned across reboots. */
static bool
qtee_path_is_factory_bge_bin(const char *p)
{
	return strncmp(p, "/persist/fingerprint/meta/bge_00000", 35) == 0;
}

static void
qtee_ovl_tombstone_set(const char *path, bool add)
{
	int free_slot = -1;

	for (uint32_t i = 0; i < QTEE_PERSIST_MAX_TOMBSTONES; i++) {
		if (qtee_ovl_tombstones[i].used) {
			if (strcmp(qtee_ovl_tombstones[i].path, path) == 0) {
				if (!add) {
					bzero(&qtee_ovl_tombstones[i], sizeof(qtee_ovl_tombstones[i]));
				}
				return;
			}
		} else if (free_slot < 0) {
			free_slot = (int)i;
		}
	}
	if (add && free_slot >= 0) {
		qtee_ovl_tombstones[free_slot].used = true;
		strlcpy(qtee_ovl_tombstones[free_slot].path, path, sizeof(qtee_ovl_tombstones[free_slot].path));
	}
}

/* Called inside FS listener callbacks (under qtee_lock): O(1), zero APFS I/O. */
static void
qtee_vfs_note_mutation(const char *norm_path, int node_idx, bool is_unlink)
{
	if (norm_path == NULL) {
		return;
	}
	if (qtee_path_is_ios_sfs(norm_path)) {
		qtee_sfs_dirty = true;
		return;
	}
	if (qtee_path_is_fp_persist(norm_path)) {
		if (is_unlink) {
			bool was_dirty = (node_idx >= 0 && (uint32_t)node_idx < QTEE_VFS_MAX_NODES &&
			    qtee_node_ovl_dirty[node_idx]);
			if (was_dirty) {
				qtee_node_ovl_dirty[node_idx] = false;
			}
			if (qtee_path_is_factory_bge_bin(norm_path)) {
				if (was_dirty) {
					qtee_ovl_dirty = true;
				}
				return;
			}
			qtee_ovl_tombstone_set(norm_path, true);
		} else {
			qtee_ovl_tombstone_set(norm_path, false);
			if (node_idx >= 0 && (uint32_t)node_idx < QTEE_VFS_MAX_NODES) {
				qtee_node_ovl_dirty[node_idx] = true;
			}
		}
		qtee_ovl_dirty = true;
	}
}

/* Serialize either SFS tree (which == 0) or dirty /persist/fingerprint overlay (which == 1). Caller holds qtee_lock. */
static uint8_t *
qtee_vfs_serialize_tree_locked(int which, uint64_t next_gen, size_t *out_len)
{
	size_t payload_sz = 0;
	uint32_t count = 0;

	for (uint32_t i = 0; i < QTEE_VFS_MAX_NODES; i++) {
		const struct qtee_vfs_node *n = &qtee_vfs_nodes[i];
		if (!n->used) {
			continue;
		}
		bool include = (which == 0) ? qtee_path_is_ios_sfs(n->path) :
		    (qtee_path_is_fp_persist(n->path) && qtee_node_ovl_dirty[i]);
		if (!include) {
			continue;
		}
		size_t plen = strlen(n->path);
		if (plen == 0 || plen >= QTEE_VFS_PATH_MAX) {
			continue;
		}
		payload_sz += sizeof(struct qtee_persist_rec_hdr) + plen + (n->is_dir ? 0 : n->size);
		count++;
	}
	if (which == 1) {
		for (uint32_t i = 0; i < QTEE_PERSIST_MAX_TOMBSTONES; i++) {
			if (!qtee_ovl_tombstones[i].used) {
				continue;
			}
			size_t plen = strlen(qtee_ovl_tombstones[i].path);
			payload_sz += sizeof(struct qtee_persist_rec_hdr) + plen;
			count++;
		}
	}

	size_t total = sizeof(struct qtee_persist_hdr) + payload_sz;
	if (total > QTEE_PERSIST_MAX_BLOB) {
		return NULL;
	}
	uint8_t *blob = kalloc_data(total, Z_WAITOK | Z_ZERO);
	if (blob == NULL) {
		return NULL;
	}

	uint8_t *p = blob + sizeof(struct qtee_persist_hdr);
	for (uint32_t i = 0; i < QTEE_VFS_MAX_NODES; i++) {
		const struct qtee_vfs_node *n = &qtee_vfs_nodes[i];
		if (!n->used) {
			continue;
		}
		bool include = (which == 0) ? qtee_path_is_ios_sfs(n->path) :
		    (qtee_path_is_fp_persist(n->path) && qtee_node_ovl_dirty[i]);
		if (!include) {
			continue;
		}
		size_t plen = strlen(n->path);
		if (plen == 0 || plen >= QTEE_VFS_PATH_MAX) {
			continue;
		}
		struct qtee_persist_rec_hdr rh = {
			.kind = n->is_dir ? QTEE_PERSIST_ENTRY_DIR : QTEE_PERSIST_ENTRY_FILE,
			.reserved = 0,
			.path_len = (uint16_t)plen,
			.data_len = (uint32_t)(n->is_dir ? 0 : n->size),
		};
		memcpy(p, &rh, sizeof(rh));
		p += sizeof(rh);
		memcpy(p, n->path, plen);
		p += plen;
		if (!n->is_dir && n->size > 0 && n->data != NULL) {
			memcpy(p, n->data, n->size);
			p += n->size;
		}
	}
	if (which == 1) {
		for (uint32_t i = 0; i < QTEE_PERSIST_MAX_TOMBSTONES; i++) {
			if (!qtee_ovl_tombstones[i].used) {
				continue;
			}
			size_t plen = strlen(qtee_ovl_tombstones[i].path);
			struct qtee_persist_rec_hdr rh = {
				.kind = QTEE_PERSIST_ENTRY_TOMBSTONE,
				.reserved = 0,
				.path_len = (uint16_t)plen,
				.data_len = 0,
			};
			memcpy(p, &rh, sizeof(rh));
			p += sizeof(rh);
			memcpy(p, qtee_ovl_tombstones[i].path, plen);
			p += plen;
		}
	}

	struct qtee_persist_hdr hdr = {
		.magic = QTEE_PERSIST_MAGIC,
		.version = QTEE_PERSIST_VERSION,
		.generation = next_gen,
		.entry_count = count,
		.payload_bytes = (uint32_t)payload_sz,
		.payload_crc = payload_sz > 0 ? crc32(0u, blob + sizeof(hdr), payload_sz) : 0u,
		.reserved = 0,
	};
	memcpy(blob, &hdr, sizeof(hdr));
	*out_len = total;
	return blob;
}

static bool
qtee_vfs_validate_blob(const uint8_t *blob, size_t len, uint64_t *gen_out)
{
	struct qtee_persist_hdr hdr;

	if (blob == NULL || len < sizeof(hdr)) {
		return false;
	}
	memcpy(&hdr, blob, sizeof(hdr));
	if (hdr.magic != QTEE_PERSIST_MAGIC || hdr.version != QTEE_PERSIST_VERSION) {
		return false;
	}
	if (sizeof(hdr) + (size_t)hdr.payload_bytes > len) {
		return false;
	}
	uint32_t calc = hdr.payload_bytes > 0 ? crc32(0u, blob + sizeof(hdr), hdr.payload_bytes) : 0u;
	if (calc != hdr.payload_crc) {
		return false;
	}
	if (gen_out != NULL) {
		*gen_out = hdr.generation;
	}
	return true;
}

/* Replay a validated snapshot blob into qtee_vfs_nodes[]. Caller holds qtee_lock. */
static int
qtee_vfs_apply_blob_locked(int which, const uint8_t *blob, size_t len)
{
	struct qtee_persist_hdr hdr;
	uint64_t gen = 0;

	if (!qtee_vfs_validate_blob(blob, len, &gen)) {
		return EINVAL;
	}
	memcpy(&hdr, blob, sizeof(hdr));

	const uint8_t *p = blob + sizeof(hdr);
	const uint8_t *end = p + hdr.payload_bytes;
	for (uint32_t i = 0; i < hdr.entry_count; i++) {
		struct qtee_persist_rec_hdr rh;
		char path[QTEE_VFS_PATH_MAX];

		if ((size_t)(end - p) < sizeof(rh)) {
			return EINVAL;
		}
		memcpy(&rh, p, sizeof(rh));
		p += sizeof(rh);
		if (rh.path_len == 0 || rh.path_len >= sizeof(path) ||
		    rh.data_len > QTEE_VFS_MAX_FILE_SIZE ||
		    (size_t)(end - p) < (size_t)rh.path_len + (size_t)rh.data_len) {
			return EINVAL;
		}
		memcpy(path, p, rh.path_len);
		path[rh.path_len] = '\0';
		p += rh.path_len;
		const uint8_t *data = p;
		p += rh.data_len;

		bool allowed = (which == 0) ? qtee_path_is_ios_sfs(path) : qtee_path_is_fp_persist(path);
		if (!allowed) {
			continue;
		}
		if (rh.kind == QTEE_PERSIST_ENTRY_DIR) {
			int didx = qtee_vfs_ensure_dir(path);
			if (which == 1 && didx >= 0) {
				qtee_node_ovl_dirty[didx] = true;
			}
		} else if (rh.kind == QTEE_PERSIST_ENTRY_FILE) {
			int fidx = qtee_vfs_create_file(path, data, rh.data_len);
			if (fidx >= 0 && rh.data_len == 0 && qtee_vfs_nodes[fidx].data != NULL) {
				qtee_vfs_nodes[fidx].size = 0;
			}
			if (which == 1 && fidx >= 0) {
				qtee_node_ovl_dirty[fidx] = true;
				qtee_ovl_tombstone_set(path, false);
			}
		} else if (rh.kind == QTEE_PERSIST_ENTRY_TOMBSTONE && which == 1) {
			if (qtee_path_is_factory_bge_bin(path)) {
				continue;
			}
			int idx = qtee_vfs_find(path);
			if (idx >= 0) {
				if (qtee_vfs_nodes[idx].data != NULL) {
					kfree_data(qtee_vfs_nodes[idx].data, qtee_vfs_nodes[idx].cap);
					qtee_vfs_total_bytes -= qtee_vfs_nodes[idx].cap;
				}
				bzero(&qtee_vfs_nodes[idx], sizeof(qtee_vfs_nodes[idx]));
				qtee_node_ovl_dirty[idx] = false;
			}
			qtee_ovl_tombstone_set(path, true);
		}
	}
	if (p != end) {
		return EINVAL;
	}
	if (which == 0) {
		qtee_sfs_gen = gen;
	} else {
		qtee_ovl_gen = gen;
	}
	return 0;
}

/* ---- GPFILE_SERVICE listener (lid 0x7000, cmnlib qsee_sfs_* / gpCommon contract) ---- */

/* Positive Linux errno codes checked by cmnlib gpFileRead/Write/Remove/Rename (tz_a.img 0xd842c6c8). */
#define QTEE_GPFS_LINUX_ENOENT  2
#define QTEE_GPFS_LINUX_ENOMEM  12
#define QTEE_GPFS_LINUX_EINVAL  22
#define QTEE_GPFS_LINUX_ENOSPC  28

static bool
qtee_gpfs_norm_path(uint32_t grp, const char *raw, char *out, size_t out_cap)
{
	if (raw == NULL || raw[0] == '\0' || strnstr(raw, "..", QTEE_VFS_PATH_MAX) != NULL) {
		return false;
	}
	if (raw[0] == '/') {
		qtee_vfs_norm_path(raw, out, out_cap);
	} else {
		char staged[QTEE_VFS_PATH_MAX];
		int n = snprintf(staged, sizeof(staged), "/data/vendor/fingerprint_ios/gpfs_%u/%s", grp, raw);
		if (n <= 0 || (size_t)n >= sizeof(staged)) {
			return false;
		}
		qtee_vfs_norm_path(staged, out, out_cap);
	}
	return out[0] == '/';
}

static void
qtee_listener_dispatch_gpfs(uint8_t *buf, size_t buf_len)
{
	char raw1[QTEE_VFS_PATH_MAX], raw2[QTEE_VFS_PATH_MAX];
	char path1[QTEE_VFS_PATH_MAX], path2[QTEE_VFS_PATH_MAX];

	if (buf_len < 520u) {
		return;
	}
	uint32_t cmd = qtee_rd_u32(buf);
	uint32_t grp = cmd / 4u;
	qtee_gpfs_ops++;

	switch (cmd) {
	case 12u: /* gpFileCheckVersion -> version=2, err=0 */
		qtee_wr_u32(buf + 0, 12u);
		qtee_wr_u32(buf + 4, 2u);
		qtee_wr_i32(buf + 8, 0);
		return;

	case 0u:
	case 4u:
	case 8u: { /* gpFileRead */
		uint32_t off = qtee_rd_u32(buf + 0x104u);
		uint32_t count = qtee_rd_u32(buf + 0x108u);
		memcpy(raw1, buf + 4, 255u);
		raw1[255] = '\0';
		if (!qtee_gpfs_norm_path(grp, raw1, path1, sizeof(path1))) {
			qtee_wr_u32(buf + 0, cmd);
			qtee_wr_i32(buf + 4, QTEE_GPFS_LINUX_EINVAL);
			qtee_wr_u32(buf + 8, 0);
			return;
		}
		int nidx = qtee_vfs_find(path1);
		if (nidx < 0 || qtee_vfs_nodes[nidx].is_dir) {
			qtee_wr_u32(buf + 0, cmd);
			qtee_wr_i32(buf + 4, QTEE_GPFS_LINUX_ENOENT);
			qtee_wr_u32(buf + 8, 0);
			return;
		}
		const struct qtee_vfs_node *n = &qtee_vfs_nodes[nidx];
		uint32_t max_io = (uint32_t)(buf_len - 12u);
		uint32_t want = MIN(count, max_io);
		size_t avail = ((size_t)off < n->size) ? (n->size - (size_t)off) : 0;
		size_t take = MIN((size_t)want, avail);
		if (take > 0 && n->data != NULL) {
			memcpy(buf + 12u, n->data + off, take);
		}
		qtee_wr_u32(buf + 0, cmd);
		qtee_wr_i32(buf + 4, 0);
		qtee_wr_u32(buf + 8, (uint32_t)take);
		return;
	}

	case 1u:
	case 5u:
	case 9u: { /* gpFileWrite */
		uint32_t off = qtee_rd_u32(buf + 0x104u);
		uint32_t count = qtee_rd_u32(buf + 0x108u);
		uint32_t backup = qtee_rd_u32(buf + 0x10cu);
		memcpy(raw1, buf + 4, 255u);
		raw1[255] = '\0';
		if (count > buf_len - 0x110u || !qtee_gpfs_norm_path(grp, raw1, path1, sizeof(path1))) {
			qtee_wr_u32(buf + 0, cmd);
			qtee_wr_i32(buf + 4, QTEE_GPFS_LINUX_EINVAL);
			qtee_wr_u32(buf + 8, 0);
			return;
		}
		uint64_t need64 = (uint64_t)off + (uint64_t)count;
		if (need64 > QTEE_VFS_MAX_FILE_SIZE) {
			qtee_wr_u32(buf + 0, cmd);
			qtee_wr_i32(buf + 4, QTEE_GPFS_LINUX_ENOSPC);
			qtee_wr_u32(buf + 8, 0);
			return;
		}
		int nidx = qtee_vfs_find(path1);
		if (nidx < 0) {
			nidx = qtee_vfs_create_file(path1, NULL, 0);
		}
		if (nidx < 0 || qtee_vfs_nodes[nidx].is_dir) {
			qtee_wr_u32(buf + 0, cmd);
			qtee_wr_i32(buf + 4, QTEE_GPFS_LINUX_ENOSPC);
			qtee_wr_u32(buf + 8, 0);
			return;
		}
		struct qtee_vfs_node *n = &qtee_vfs_nodes[nidx];
		if (backup != 0) {
			n->size = 0;
			if (n->data != NULL && n->cap > 0) {
				bzero(n->data, n->cap);
			}
		}
		size_t need = (size_t)need64;
		if (need > n->cap) {
			size_t new_cap = (need + 4095u) & ~4095ULL;
			if (new_cap > QTEE_VFS_MAX_FILE_SIZE) {
				new_cap = QTEE_VFS_MAX_FILE_SIZE;
			}
			if (qtee_vfs_total_bytes - n->cap + new_cap > QTEE_VFS_MAX_TOTAL_MEM) {
				qtee_wr_u32(buf + 0, cmd);
				qtee_wr_i32(buf + 4, QTEE_GPFS_LINUX_ENOSPC);
				qtee_wr_u32(buf + 8, 0);
				return;
			}
			uint8_t *nbuf = kalloc_data(new_cap, Z_WAITOK | Z_ZERO);
			if (nbuf == NULL) {
				qtee_wr_u32(buf + 0, cmd);
				qtee_wr_i32(buf + 4, QTEE_GPFS_LINUX_ENOMEM);
				qtee_wr_u32(buf + 8, 0);
				return;
			}
			if (n->data != NULL) {
				if (n->size > 0) {
					memcpy(nbuf, n->data, n->size);
				}
				kfree_data(n->data, n->cap);
				qtee_vfs_total_bytes -= n->cap;
			}
			n->data = nbuf;
			n->cap = new_cap;
			qtee_vfs_total_bytes += new_cap;
		}
		if (count > 0) {
			memcpy(n->data + off, buf + 0x110u, count);
		}
		if (need > n->size) {
			n->size = need;
		}
		qtee_vfs_note_mutation(n->path, nidx, false);
		qtee_wr_u32(buf + 0, cmd);
		qtee_wr_i32(buf + 4, 0);
		qtee_wr_u32(buf + 8, count);
		return;
	}

	case 2u:
	case 6u:
	case 10u: { /* gpFileRemove */
		memcpy(raw1, buf + 4, 255u);
		raw1[255] = '\0';
		if (!qtee_gpfs_norm_path(grp, raw1, path1, sizeof(path1))) {
			qtee_wr_u32(buf + 0, cmd);
			qtee_wr_i32(buf + 4, QTEE_GPFS_LINUX_EINVAL);
			return;
		}
		int idx = qtee_vfs_find(path1);
		if (idx < 0 || qtee_vfs_nodes[idx].is_dir) {
			qtee_wr_u32(buf + 0, cmd);
			qtee_wr_i32(buf + 4, QTEE_GPFS_LINUX_ENOENT);
			return;
		}
		if (qtee_vfs_nodes[idx].data != NULL) {
			kfree_data(qtee_vfs_nodes[idx].data, qtee_vfs_nodes[idx].cap);
			qtee_vfs_total_bytes -= qtee_vfs_nodes[idx].cap;
		}
		bzero(&qtee_vfs_nodes[idx], sizeof(qtee_vfs_nodes[idx]));
		qtee_vfs_note_mutation(path1, idx, true);
		qtee_wr_u32(buf + 0, cmd);
		qtee_wr_i32(buf + 4, 0);
		return;
	}

	case 3u:
	case 7u:
	case 11u: { /* gpFileRename */
		memcpy(raw1, buf + 4, 255u);
		raw1[255] = '\0';
		memcpy(raw2, buf + 0x104u, 255u);
		raw2[255] = '\0';
		if (!qtee_gpfs_norm_path(grp, raw1, path1, sizeof(path1)) ||
		    !qtee_gpfs_norm_path(grp, raw2, path2, sizeof(path2))) {
			qtee_wr_u32(buf + 0, cmd);
			qtee_wr_i32(buf + 4, QTEE_GPFS_LINUX_EINVAL);
			return;
		}
		int src = qtee_vfs_find(path1);
		if (src < 0) {
			qtee_wr_u32(buf + 0, cmd);
			qtee_wr_i32(buf + 4, QTEE_GPFS_LINUX_ENOENT);
			return;
		}
		int dst = qtee_vfs_find(path2);
		if (dst >= 0 && dst != src) {
			if (qtee_vfs_nodes[dst].data != NULL) {
				kfree_data(qtee_vfs_nodes[dst].data, qtee_vfs_nodes[dst].cap);
				qtee_vfs_total_bytes -= qtee_vfs_nodes[dst].cap;
			}
			bzero(&qtee_vfs_nodes[dst], sizeof(qtee_vfs_nodes[dst]));
		}
		strlcpy(qtee_vfs_nodes[src].path, path2, sizeof(qtee_vfs_nodes[src].path));
		qtee_vfs_note_mutation(path1, -1, true);
		qtee_vfs_note_mutation(path2, src, false);
		qtee_wr_u32(buf + 0, cmd);
		qtee_wr_i32(buf + 4, 0);
		return;
	}

	default:
		printf("qtee: gpfs listener unhandled cmd=%u\n", cmd);
		qtee_wr_u32(buf + 0, cmd);
		qtee_wr_i32(buf + 4, QTEE_GPFS_LINUX_EINVAL);
		return;
	}
}

#ifndef ANNIBALE_FP_HOST_TEST

static LCK_GRP_DECLARE(qtee_persist_lck_grp, "annibale-qtee-persist");
static LCK_MTX_DECLARE(qtee_persist_lock, &qtee_persist_lck_grp);

static int
qtee_apfs_read_blob(const char *path, uint8_t **buf_out, size_t *len_out)
{
	vfs_context_t ctx = vfs_context_kernel();
	vnode_t vp = NULLVP;
	struct vnode_attr va = {};

	*buf_out = NULL;
	*len_out = 0;
	int err = vnode_open(path, FREAD | O_NONBLOCK, 0, VNODE_LOOKUP_NOFOLLOW_ANY, &vp, ctx);
	if (err != 0) {
		return err;
	}
	VATTR_INIT(&va);
	VATTR_WANTED(&va, va_data_size);
	if (!vnode_isreg(vp) || vnode_getattr(vp, &va, ctx) != 0 ||
	    !VATTR_IS_SUPPORTED(&va, va_data_size) ||
	    va.va_data_size < sizeof(struct qtee_persist_hdr) ||
	    va.va_data_size > QTEE_PERSIST_MAX_BLOB) {
		(void)vnode_close(vp, FREAD, ctx);
		return EINVAL;
	}
	size_t sz = (size_t)va.va_data_size;
	uint8_t *buf = kalloc_data(sz, Z_WAITOK);
	if (buf == NULL) {
		(void)vnode_close(vp, FREAD, ctx);
		return ENOMEM;
	}
	int resid = 0;
	err = vn_rdwr(UIO_READ, vp, (caddr_t)buf, (int)sz, 0, UIO_SYSSPACE, 0,
	    vfs_context_ucred(ctx), &resid, vfs_context_proc(ctx));
	(void)vnode_close(vp, FREAD, ctx);
	if (err != 0 || resid != 0) {
		kfree_data(buf, sz);
		return err != 0 ? err : EIO;
	}
	*buf_out = buf;
	*len_out = sz;
	return 0;
}

static int
qtee_apfs_write_blob(const char *path, const uint8_t *buf, size_t len)
{
	vfs_context_t ctx = vfs_context_kernel();
	vnode_t dir_vp = NULLVP, vp = NULLVP;

	int err = vnode_lookup(QTEE_PERSIST_DIR_PATH, VNODE_LOOKUP_NOFOLLOW_ANY, &dir_vp, ctx);
	if (err != 0) {
		return err;
	}
	if (!vnode_isdir(dir_vp)) {
		vnode_put(dir_vp);
		return ENOTDIR;
	}
	err = vnode_open(path, FWRITE | O_NONBLOCK | O_CREAT | O_TRUNC, 0600,
	    VNODE_LOOKUP_NOFOLLOW_ANY, &vp, ctx);
	if (err == 0) {
		size_t off = 0;
		while (off < len && err == 0) {
			size_t chunk = MIN(len - off, (size_t)65536u);
			int resid = 0;
			err = vn_rdwr(UIO_WRITE, vp, (caddr_t)__DECONST(void *, buf + off), (int)chunk,
			    (off_t)off, UIO_SYSSPACE, IO_SYNC, vfs_context_ucred(ctx), &resid,
			    vfs_context_proc(ctx));
			if (err == 0 && resid != 0) {
				err = EIO;
			}
			off += chunk;
		}
		if (err == 0) {
			err = VNOP_FSYNC(vp, MNT_WAIT, ctx);
		}
		if (err == 0) {
			err = VNOP_FSYNC(dir_vp, MNT_WAIT, ctx);
		}
		int cerr = vnode_close(vp, FWRITE, ctx);
		if (err == 0) {
			err = cerr;
		}
	}
	vnode_put(dir_vp);
	return err;
}

static void
qtee_apfs_load_pair(int which, const char *path_a, const char *path_b, lck_mtx_t *vfs_mtx)
{
	uint8_t *ba = NULL, *bb = NULL;
	size_t la = 0, lb = 0;
	uint64_t ga = 0, gb = 0;
	bool va = (qtee_apfs_read_blob(path_a, &ba, &la) == 0) && qtee_vfs_validate_blob(ba, la, &ga);
	bool vb = (qtee_apfs_read_blob(path_b, &bb, &lb) == 0) && qtee_vfs_validate_blob(bb, lb, &gb);

	if (va || vb) {
		const uint8_t *pick = (va && (!vb || ga >= gb)) ? ba : bb;
		size_t pick_len = (pick == ba) ? la : lb;
		const uint8_t *alt = (pick == ba) ? bb : ba;
		size_t alt_len = (pick == ba) ? lb : la;
		bool alt_ok = (pick == ba) ? vb : va;

		lck_mtx_lock(vfs_mtx);
		int err = qtee_vfs_apply_blob_locked(which, pick, pick_len);
		if (err != 0 && alt_ok) {
			(void)qtee_vfs_apply_blob_locked(which, alt, alt_len);
		}
		lck_mtx_unlock(vfs_mtx);
	}
	if (ba != NULL) {
		kfree_data(ba, la);
	}
	if (bb != NULL) {
		kfree_data(bb, lb);
	}
}

#endif /* !ANNIBALE_FP_HOST_TEST */

#endif /* _ANNIBALE_QTEE_PERSIST_INC_ */
