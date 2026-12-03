#ifndef _ANNIBALE_ADSP_APPS_STD_INC_
#define _ANNIBALE_ADSP_APPS_STD_INC_

/*
 * apps_std reverse service behind the fastrpc listeners (root PD and sensors PD), HLOS side.
 *
 * Behaviour follows quic/fastrpc src/apps_std_imp.c as built for Android (src/Makefile.am:
 * DEFAULT_DSP_SEARCH_PATHS ";/vendor/lib/rfsa/adsp;/vendor/dsp;"), method numbers follow
 * src/apps_std_skel.c (31..36 travel as method 31 with the id in the first primary word):
 *   - fopen_with_env walks the search list: an empty entry opens the name as given, any other
 *     entry tries "<dir>/adsp/<name>" and then "<dir>/<name>"; the result is the last
 *     fopen error (errno, ENOENT for a missing file).
 *   - stat opens the name through fopen_with_env("ADSP_LIBRARY_PATH", ";") and reports fstat.
 *   - getenv of a variable the daemon does not have returns -1 (ERRNO with errno 0).
 *   - fopen_with_env_fd (ext 36) walks the same list but hands back an fd and length: the daemon
 *     reads the file into rpcmem and maps it into the DSP (fastrpc_mmap FASTRPC_MAP_FD).
 *   - unknown FILE handles give EBADF; fread reports EOF only when it read less than asked.
 *
 * What the DSP images ask for:
 *   - root PD (adsp.b09): the LOWI-LP file thread opens ".//lowi//lowi_lp.conf".
 *   - sensors PD (adsp.b25, platform_fs.c sys_open): every open is
 *     fopen_with_env("ADSP_LIBRARY_PATH", ";", path, mode); sns_registry lists its directory
 *     with opendir/readdir/closedir and stats files with method 31.
 *   - sns_registry_parser.c proves its output directory writable by writing "<dir>/DIR"
 *     (fopen "w", fwrite 3 bytes, fclose; adsp.b25 0xb2360650) and loads no group when that
 *     fails, so files under the persist tree must be writable.
 *
 * Android paths live on the data volume under /private/var/annibale/: /mnt/vendor/persist/
 * (writable, like the persist partition), /vendor/ and /odm/ (read-only, like their
 * partitions).  Other names do not exist here (ENOENT); ".." is refused (EACCES).
 * Reads load the whole file at open. Buffered writes use the stream position for "w"
 * and append for "a" on fflush/fsync/fclose. Creation and truncation happen at fopen.
 */

#define APPS_STD_OP_FOPEN           0u
#define APPS_STD_OP_FFLUSH          2u
#define APPS_STD_OP_FCLOSE          3u
#define APPS_STD_OP_FREAD           4u
#define APPS_STD_OP_FWRITE          5u
#define APPS_STD_OP_FTELL           8u
#define APPS_STD_OP_FSEEK           9u
#define APPS_STD_OP_FLEN            10u
#define APPS_STD_OP_REWIND          11u
#define APPS_STD_OP_FEOF            12u
#define APPS_STD_OP_FERROR          13u
#define APPS_STD_OP_CLEARERR        14u
#define APPS_STD_OP_PRINT_STRING    15u
#define APPS_STD_OP_GETENV          16u
#define APPS_STD_OP_FOPEN_WITH_ENV  19u
#define APPS_STD_OP_FILE_EXISTS     22u
#define APPS_STD_OP_FSYNC           23u
#define APPS_STD_OP_FREMOVE         24u
#define APPS_STD_OP_OPENDIR         26u
#define APPS_STD_OP_CLOSEDIR        27u
#define APPS_STD_OP_READDIR         28u
#define APPS_STD_OP_MKDIR           29u
#define APPS_STD_OP_EXT             31u
#define APPS_STD_EXT_STAT           31u
#define APPS_STD_EXT_FOPEN_ENV_FD   36u

#define APPS_STD_SEARCH_PATH        ";/vendor/lib/rfsa/adsp;/vendor/dsp;"
#define APPS_STD_SUBSYSTEM          "adsp"
#define APPS_STD_AEE_EBADPARM       ((int32_t)0x8000040e)
#define APPS_STD_PATH_MAX           256u
#define APPS_STD_READ_MAX           0x01000000ULL  /* 16 MiB */
#define APPS_STD_WRITE_MAX          0x00100000u    /* 1 MiB buffered per open file */
#define APPS_STD_DIRENT_SIZE        264u           /* skel_method_8: ino + name[255] + bEOF */
#define APPS_STD_DIR_BASE           0x5d000000ULL
#define ADSP_FASTRPC_MAX_FDS        16u
#define ADSP_FASTRPC_FD_BASE        100
#define ADSP_FASTRPC_MAX_DIRS       4u
#define ADSP_FASTRPC_MISSING_LOGS   128u /* sns_registry drops groups of absent parts with stat+fremove each boot */

struct adsp_fastrpc_fd {
	bool           used;
	bool           writable;
	bool           append;
	bool           eof;
	uint8_t       *data;      /* read: whole file; write: bytes not yet flushed */
	uint64_t       size;      /* read: file size; write: buffered bytes */
	uint64_t       pos;       /* read: position; write: bytes written so far */
	uint64_t       cap;
	char           local[APPS_STD_PATH_MAX];
};

/* A directory snapshot: records of { uint32 ino, uint8 namlen, name, NUL }. */
struct adsp_fastrpc_dir {
	bool      used;
	uint8_t  *blob;
	uint32_t  len;
	uint32_t  at;
};

static struct adsp_fastrpc_fd adsp_fastrpc_fds[ADSP_FASTRPC_MAX_FDS];
static struct adsp_fastrpc_dir adsp_fastrpc_dirs[ADSP_FASTRPC_MAX_DIRS];
static uint32_t adsp_fastrpc_missing_logs;
static uint32_t adsp_fastrpc_open_logs;
static uint32_t adsp_fastrpc_open_count;

/*
 * Path and attribute buffers of the request being served.  Only the FastRPC service thread runs
 * apps_std, one request at a time under its service lock, so they stay off its stack ahead of the
 * VFS calls.
 */
static struct {
	char abs[APPS_STD_PATH_MAX];      /* adsp_apps_std_map(): the absolute Android name */
	char local[APPS_STD_PATH_MAX];    /* data-volume path being opened or checked */
	char cand[APPS_STD_PATH_MAX];     /* a name built from the search list */
	char list[sizeof(APPS_STD_SEARCH_PATH)];
	struct apps_std_stat_wire st;
} adsp_apps_std_buf;

static const struct {
	const char *android;
	const char *local;
	bool        writable;
} adsp_apps_std_trees[] = {
	{ "/mnt/vendor/persist/", "/private/var/annibale/persist/", true },
	{ "/vendor/", "/private/var/annibale/vendor/", false },
	{ "/odm/", "/private/var/annibale/odm/", false },
};

#ifndef ADSP_FASTRPC_HOST_TEST
#include <sys/dirent.h>
#include <sys/fcntl.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/uio.h>

extern int unlink1(vfs_context_t, vnode_t, user_addr_t, enum uio_seg, int);

static struct vnode_attr adsp_apps_std_va;   /* service thread only, like adsp_apps_std_buf */

/* The data volume holds the tree; the root (system) volume does not. */
static bool
adsp_apps_std_store_ready(void)
{
	vfs_context_t ctx = vfs_context_kernel();
	vnode_t vp = NULLVP;
	bool ready = false;

	if (rootvnode == NULLVP || vnode_lookup("/private/var/annibale", 0, &vp, ctx) != 0) {
		return false;
	}
	ready = vnode_isdir(vp) && vnode_mount(vp) != vnode_mount(rootvnode);
	vnode_put(vp);
	return ready;
}

static int
adsp_apps_std_vfs_load(const char *local, uint8_t **data_out, uint64_t *size_out)
{
	vfs_context_t ctx = vfs_context_kernel();
	vnode_t vp = NULLVP;
	struct vnode_attr *va = &adsp_apps_std_va;
	uint8_t *buf = NULL;
	int resid = 0, err;

	if ((err = vnode_lookup(local, 0, &vp, ctx)) != 0) {
		return err;
	}
	bzero(va, sizeof(*va));
	VATTR_INIT(va);
	VATTR_WANTED(va, va_data_size);
	if ((err = vnode_getattr(vp, va, ctx)) == 0) {
		if (vnode_isdir(vp)) {
			err = EISDIR;
		} else if (!vnode_isreg(vp) || va->va_data_size > APPS_STD_READ_MAX) {
			err = EFBIG;
		}
	}
	if (err == 0 && va->va_data_size > 0) {
		buf = (uint8_t *)kalloc_data((size_t)va->va_data_size, Z_WAITOK);
		err = buf == NULL ? ENOMEM : vn_rdwr(UIO_READ, vp, (caddr_t)buf, (int)va->va_data_size, 0,
		    UIO_SYSSPACE, 0, vfs_context_ucred(ctx), &resid, vfs_context_proc(ctx));
		if (err == 0 && resid != 0) {
			err = EIO;
		}
	}
	vnode_put(vp);
	if (err != 0) {
		if (buf != NULL) {
			kfree_data(buf, (size_t)va->va_data_size);
		}
		return err;
	}
	*data_out = buf;
	*size_out = buf != NULL ? va->va_data_size : 0;
	return 0;
}

static int
adsp_apps_std_vfs_write(const char *local, const uint8_t *data, uint64_t len,
    uint64_t offset, bool append, bool create, bool truncate)
{
	vfs_context_t ctx = vfs_context_kernel();
	vnode_t vp = NULLVP;
	int fmode = FWRITE | (create ? O_CREAT : 0) | (truncate ? O_TRUNC : 0);
	int resid = 0, err;

	if ((err = vnode_open(local, fmode, S_IRUSR | S_IWUSR | S_IRGRP | S_IROTH, 0, &vp, ctx)) != 0) {
		return err;
	}
	if (len > 0) {
		err = vn_rdwr(UIO_WRITE, vp, (caddr_t)(uintptr_t)data, (int)len, (off_t)offset, UIO_SYSSPACE,
		    (append ? IO_APPEND : 0) | IO_SYNC, vfs_context_ucred(ctx), &resid, vfs_context_proc(ctx));
		if (err == 0 && resid != 0) {
			err = EIO;
		}
	}
	int cerr = vnode_close(vp, FWRITE, ctx);
	return err != 0 ? err : cerr;
}

static int
adsp_apps_std_vfs_stat(const char *local, struct apps_std_stat_wire *st)
{
	vfs_context_t ctx = vfs_context_kernel();
	vnode_t vp = NULLVP;
	struct vnode_attr *va = &adsp_apps_std_va;
	int err;

	if ((err = vnode_lookup(local, 0, &vp, ctx)) != 0) {
		return err;
	}
	bzero(va, sizeof(*va));
	VATTR_INIT(va);
	VATTR_WANTED(va, va_fsid);
	VATTR_WANTED(va, va_fileid);
	VATTR_WANTED(va, va_mode);
	VATTR_WANTED(va, va_nlink);
	VATTR_WANTED(va, va_data_size);
	VATTR_WANTED(va, va_access_time);
	VATTR_WANTED(va, va_modify_time);
	VATTR_WANTED(va, va_change_time);
	err = vnode_getattr(vp, va, ctx);
	if (err == 0) {
		st->dev = va->va_fsid;
		st->ino = va->va_fileid;
		st->mode = (uint32_t)(va->va_mode & ALLPERMS) | (vnode_isdir(vp) ? S_IFDIR : S_IFREG);
		st->nlink = (uint32_t)va->va_nlink;
		st->size = va->va_data_size;
		st->atime = va->va_access_time.tv_sec;
		st->atimensec = va->va_access_time.tv_nsec;
		st->mtime = va->va_modify_time.tv_sec;
		st->mtimensec = va->va_modify_time.tv_nsec;
		st->ctime = va->va_change_time.tv_sec;
		st->ctimensec = va->va_change_time.tv_nsec;
	}
	vnode_put(vp);
	return err;
}

static int
adsp_apps_std_vfs_listdir(const char *local, uint8_t **blob_out, uint32_t *len_out)
{
	vfs_context_t ctx = vfs_context_kernel();
	vnode_t vp = NULLVP;
	uint8_t *dbuf = NULL, *blob = NULL;
	uint32_t blen = 0, bcap = 0;
	off_t off = 0;
	int eof = 0, err;

	if ((err = vnode_open(local, FREAD, 0, 0, &vp, ctx)) != 0) {
		return err;
	}
	if (!vnode_isdir(vp)) {
		(void)vnode_close(vp, FREAD, ctx);
		return ENOTDIR;
	}
	dbuf = (uint8_t *)kalloc_data(PAGE_SIZE, Z_WAITOK);
	err = dbuf == NULL ? ENOMEM : 0;
	while (err == 0 && !eof) {
		uio_t uio = uio_create(1, off, UIO_SYSSPACE, UIO_READ);
		int numdirent = 0;
		if (uio == NULL) {
			err = ENOMEM;
			break;
		}
		uio_addiov(uio, CAST_USER_ADDR_T(dbuf), PAGE_SIZE);
		err = VNOP_READDIR(vp, uio, 0, &eof, &numdirent, ctx);
		size_t got = PAGE_SIZE - (size_t)uio_resid(uio);
		off = uio_offset(uio);
		uio_free(uio);
		if (err != 0 || got == 0) {
			break;
		}
		for (size_t at = 0; at + offsetof(struct dirent, d_name) <= got;) {
			const struct dirent *de = (const struct dirent *)(const void *)(dbuf + at);
			uint32_t need = 6u + (uint32_t)de->d_namlen;
			if (de->d_reclen == 0 || at + de->d_reclen > got) {
				break;
			}
			at += de->d_reclen;
			if (de->d_ino == 0) {
				continue;
			}
			if (blen + need > bcap) {
				uint32_t ncap = bcap == 0 ? 4096u : bcap * 2u;
				uint8_t *nb = (uint8_t *)kalloc_data(ncap, Z_WAITOK);
				if (nb == NULL) {
					err = ENOMEM;
					break;
				}
				if (blob != NULL) {
					memcpy(nb, blob, blen);
					kfree_data(blob, bcap);
				}
				blob = nb;
				bcap = ncap;
			}
			uint32_t ino = (uint32_t)de->d_ino;
			memcpy(blob + blen, &ino, 4u);
			blob[blen + 4u] = (uint8_t)de->d_namlen;
			memcpy(blob + blen + 5u, de->d_name, de->d_namlen);
			blob[blen + 5u + de->d_namlen] = '\0';
			blen += need;
		}
	}
	if (dbuf != NULL) {
		kfree_data(dbuf, PAGE_SIZE);
	}
	(void)vnode_close(vp, FREAD, ctx);
	if (err != 0) {
		if (blob != NULL) {
			kfree_data(blob, bcap);
		}
		return err;
	}
	/* Hand back an exactly sized copy so that the free side knows the length. */
	*blob_out = NULL;
	if (blen > 0) {
		*blob_out = (uint8_t *)kalloc_data(blen, Z_WAITOK);
		if (*blob_out == NULL) {
			kfree_data(blob, bcap);
			return ENOMEM;
		}
		memcpy(*blob_out, blob, blen);
		kfree_data(blob, bcap);
	}
	*len_out = blen;
	return 0;
}

static int
adsp_apps_std_vfs_unlink(const char *local)
{
	return unlink1(vfs_context_kernel(), NULLVP, CAST_USER_ADDR_T(local), UIO_SYSSPACE, 0);
}
#endif /* !ADSP_FASTRPC_HOST_TEST */

/* Android name (absolute, or relative to the daemon's working directory "/") -> data volume. */
static int
adsp_apps_std_map(const char *name, char *local, size_t local_sz, bool *writable)
{
	char *abs = adsp_apps_std_buf.abs;
	int n = snprintf(abs, APPS_STD_PATH_MAX, "%s%s", name[0] == '/' ? "" : "/", name);

	if (n <= 0 || (size_t)n >= APPS_STD_PATH_MAX) {
		return ENAMETOOLONG;
	}
	for (const char *p = abs; *p != '\0'; p++) {
		if (p[0] == '/' && p[1] == '.' && p[2] == '.' && (p[3] == '/' || p[3] == '\0')) {
			return EACCES;
		}
	}
	for (uint32_t i = 0; i < sizeof(adsp_apps_std_trees) / sizeof(adsp_apps_std_trees[0]); i++) {
		size_t plen = strlen(adsp_apps_std_trees[i].android);
		if (strncmp(abs, adsp_apps_std_trees[i].android, plen) == 0) {
			n = snprintf(local, local_sz, "%s%s", adsp_apps_std_trees[i].local, abs + plen);
			if (n <= 0 || (size_t)n >= local_sz) {
				return ENAMETOOLONG;
			}
			*writable = adsp_apps_std_trees[i].writable;
			return 0;
		}
	}
	return ENOENT;
}

static void
adsp_fastrpc_log_missing(const char *op, const char *path, int32_t err)
{
	if (adsp_fastrpc_missing_logs < ADSP_FASTRPC_MISSING_LOGS) {
		adsp_fastrpc_missing_logs++;
		say("fastrpc: apps_std %s '%s' -> %d\n", op, path ? path : "(null)", err);
	}
}

static void
adsp_fastrpc_fd_release(struct adsp_fastrpc_fd *slot)
{
	if (slot->data != NULL && slot->cap > 0) {
		kfree_data(slot->data, (size_t)slot->cap);
	}
	memset(slot, 0, sizeof(*slot));
}

static void
adsp_fastrpc_close_all_fds(void)
{
	for (uint32_t i = 0; i < ADSP_FASTRPC_MAX_FDS; i++) {
		if (adsp_fastrpc_fds[i].used) {
			adsp_fastrpc_fd_release(&adsp_fastrpc_fds[i]);
		}
	}
	for (uint32_t i = 0; i < ADSP_FASTRPC_MAX_DIRS; i++) {
		if (adsp_fastrpc_dirs[i].used && adsp_fastrpc_dirs[i].blob != NULL) {
			kfree_data(adsp_fastrpc_dirs[i].blob, adsp_fastrpc_dirs[i].len);
		}
		memset(&adsp_fastrpc_dirs[i], 0, sizeof(adsp_fastrpc_dirs[i]));
	}
}

static struct adsp_fastrpc_fd *
adsp_fastrpc_fd_get(int32_t fd)
{
	if (fd < ADSP_FASTRPC_FD_BASE || fd >= (int32_t)(ADSP_FASTRPC_FD_BASE + ADSP_FASTRPC_MAX_FDS)) {
		return NULL;
	}
	struct adsp_fastrpc_fd *slot = &adsp_fastrpc_fds[fd - ADSP_FASTRPC_FD_BASE];
	return slot->used ? slot : NULL;
}

/* apps_std_fopen() for one candidate name. */
static int32_t
adsp_apps_std_fopen1(const char *name, const char *mode, int32_t *fd_out)
{
	char *local = adsp_apps_std_buf.local;
	bool writable = false, wr = (mode[0] == 'w' || mode[0] == 'a');
	int32_t err = adsp_apps_std_map(name, local, APPS_STD_PATH_MAX, &writable);
	uint32_t i;

	if (err != 0) {
		return err;
	}
	if (mode[0] != 'r' && !wr) {
		return EINVAL;
	}
	if (strchr(mode, '+') != NULL && mode[0] == 'r') {
		/* Read/update of an existing file: no DSP image here asks for it. */
		return ENOTSUP;
	}
	for (i = 0; i < ADSP_FASTRPC_MAX_FDS && adsp_fastrpc_fds[i].used; i++) {
	}
	if (i == ADSP_FASTRPC_MAX_FDS) {
		return EMFILE;
	}
	struct adsp_fastrpc_fd *slot = &adsp_fastrpc_fds[i];
	if (wr) {
		if (!writable) {
			return EROFS;
		}
		err = adsp_apps_std_vfs_write(local, NULL, 0, 0, false, true, mode[0] == 'w');
	} else {
		err = adsp_apps_std_vfs_load(local, &slot->data, &slot->size);
		slot->cap = slot->data != NULL ? slot->size : 0;
	}
	if (err != 0) {
		return err;
	}
	slot->used = true;
	slot->writable = wr;
	slot->append = mode[0] == 'a';
	(void)strlcpy(slot->local, local, sizeof(slot->local));
	*fd_out = (int32_t)(ADSP_FASTRPC_FD_BASE + i);
	adsp_fastrpc_open_count++;
	if (adsp_fastrpc_open_logs < ADSP_FASTRPC_MISSING_LOGS || (adsp_fastrpc_open_count & 63u) == 0) {
		adsp_fastrpc_open_logs++;
		say("fastrpc: apps_std open #%u '%s' %s size=%llu fd=%d\n", adsp_fastrpc_open_count, name, mode,
		    (unsigned long long)slot->size, *fd_out);
	}
	return 0;
}

/* fopen_from_dirlist() over the Android default list (the daemon has no ADSP_LIBRARY_PATH). */
static int32_t
adsp_apps_std_fopen_env(const char *env, const char *delim, const char *name, const char *mode,
    int32_t *fd_out)
{
	char *list = adsp_apps_std_buf.list, *cand = adsp_apps_std_buf.cand;
	size_t dlen = strlen(delim);
	int32_t err = ENOENT;

	if (strncmp(env, "ADSP_LIBRARY_PATH", 17) != 0 && strncmp(env, "DSP_LIBRARY_PATH", 16) != 0) {
		return APPS_STD_AEE_EBADPARM;
	}
	if (dlen == 0) {
		return APPS_STD_AEE_EBADPARM;
	}
	memcpy(list, APPS_STD_SEARCH_PATH, sizeof(APPS_STD_SEARCH_PATH));
	for (char *dir = list; dir != NULL;) {
		char *pos = strnstr(dir, delim, strlen(dir) + 1);
		if (pos != NULL) {
			*pos = '\0';
		}
		for (uint32_t pass = 0; pass < 2u; pass++) {
			int n = dir[0] == '\0' ? snprintf(cand, APPS_STD_PATH_MAX, "%s", name) :
			    (pass == 0 ? snprintf(cand, APPS_STD_PATH_MAX, "%s/%s/%s", dir, APPS_STD_SUBSYSTEM, name) :
			    snprintf(cand, APPS_STD_PATH_MAX, "%s/%s", dir, name));
			err = (n <= 0 || (size_t)n >= APPS_STD_PATH_MAX) ? ENAMETOOLONG : adsp_apps_std_fopen1(cand, mode, fd_out);
			if (err == 0) {
				return 0;
			}
		}
		dir = pos != NULL ? pos + dlen : NULL;
	}
	return err;
}

static int32_t
adsp_apps_std_flush(struct adsp_fastrpc_fd *slot)
{
	int32_t err = 0;

	if (slot->writable && slot->size > 0) {
		uint64_t offset = slot->append ? 0 : slot->pos - slot->size;
		err = adsp_apps_std_vfs_write(slot->local, slot->data, slot->size, offset, slot->append, false, false);
		/* A positional retry overwrites any prefix accepted before an error. */
		if (err == 0 || slot->append) {
			slot->size = 0;
		}
	}
	return err;
}

static int32_t
adsp_apps_std_fwrite(struct adsp_fastrpc_fd *slot, const uint8_t *buf, uint32_t len)
{
	if (!slot->writable) {
		return EBADF;
	}
	if (!slot->append && slot->pos > (uint64_t)INT64_MAX - len) {
		return EFBIG;
	}
	if (slot->size + len > slot->cap) {
		uint64_t ncap = slot->cap == 0 ? 4096u : slot->cap;
		while (ncap < slot->size + len) {
			ncap *= 2u;
		}
		if (ncap > APPS_STD_WRITE_MAX) {
			int32_t err = adsp_apps_std_flush(slot);
			if (err != 0 || len > APPS_STD_WRITE_MAX) {
				return err != 0 ? err : EFBIG;
			}
			ncap = slot->cap >= len ? slot->cap : APPS_STD_WRITE_MAX;
		}
		if (ncap != slot->cap) {
			uint8_t *nb = (uint8_t *)kalloc_data((size_t)ncap, Z_WAITOK);
			if (nb == NULL) {
				return ENOMEM;
			}
			if (slot->data != NULL) {
				memcpy(nb, slot->data, (size_t)slot->size);
				kfree_data(slot->data, (size_t)slot->cap);
			}
			slot->data = nb;
			slot->cap = ncap;
		}
	}
	memcpy(slot->data + slot->size, buf, len);
	slot->size += len;
	slot->pos += len;
	return 0;
}

static bool
adsp_sbuf_str_ok(const struct adsp_fastrpc_rev_arg *arg, uint32_t expected_len)
{
	return expected_len > 0 && expected_len <= arg->len && arg->pv != NULL &&
	       arg->pv[expected_len - 1u] == '\0';
}

/* A string argument i (>= 1) whose length is word w of the primary input. */
static const char *
adsp_sbuf_str(const struct adsp_fastrpc_rev_arg *pra, uint32_t i, uint32_t w)
{
	uint32_t len = 0;

	if (pra[0].len < (w + 1u) * 4u) {
		return NULL;
	}
	memcpy(&len, pra[0].pv + w * 4u, 4u);
	return adsp_sbuf_str_ok(&pra[i], len) ? (const char *)pra[i].pv : NULL;
}

/* stat through the search list (Android: fopen_with_env("ADSP_LIBRARY_PATH", ";") and fstat). */
static int32_t
adsp_apps_std_stat(const char *name, struct apps_std_stat_wire *st)
{
	char *cand = adsp_apps_std_buf.cand, *local = adsp_apps_std_buf.local, *list = adsp_apps_std_buf.list;
	bool writable = false;
	int32_t err = ENOENT;

	memset(st, 0, sizeof(*st));
	memcpy(list, APPS_STD_SEARCH_PATH, sizeof(APPS_STD_SEARCH_PATH));
	for (char *dir = list; dir != NULL && err != 0;) {
		char *pos = strchr(dir, ';');
		if (pos != NULL) {
			*pos = '\0';
		}
		for (uint32_t pass = 0; pass < 2u && err != 0; pass++) {
			int n = dir[0] == '\0' ? snprintf(cand, APPS_STD_PATH_MAX, "%s", name) :
			    (pass == 0 ? snprintf(cand, APPS_STD_PATH_MAX, "%s/%s/%s", dir, APPS_STD_SUBSYSTEM, name) :
			    snprintf(cand, APPS_STD_PATH_MAX, "%s/%s", dir, name));
			err = (n <= 0 || (size_t)n >= APPS_STD_PATH_MAX) ? ENAMETOOLONG :
			    adsp_apps_std_map(cand, local, APPS_STD_PATH_MAX, &writable);
			if (err == 0) {
				err = adsp_apps_std_vfs_stat(local, st);
			}
		}
		dir = pos != NULL ? pos + 1 : NULL;
	}
	return err;
}

static int32_t
adsp_apps_std_dir_op(uint32_t op, struct adsp_fastrpc_rev_arg *pra, uint32_t nin)
{
	if (op == APPS_STD_OP_OPENDIR) {
		const char *name = adsp_sbuf_str(pra, 1u, 0u);
		char *local = adsp_apps_std_buf.local;
		bool writable = false;
		uint32_t i;
		if (name == NULL || pra[nin].len < 8u) {
			return EINVAL;
		}
		for (i = 0; i < ADSP_FASTRPC_MAX_DIRS && adsp_fastrpc_dirs[i].used; i++) {
		}
		int32_t err = i == ADSP_FASTRPC_MAX_DIRS ? EMFILE : adsp_apps_std_map(name, local, APPS_STD_PATH_MAX, &writable);
		if (err == 0) {
			err = adsp_apps_std_vfs_listdir(local, &adsp_fastrpc_dirs[i].blob, &adsp_fastrpc_dirs[i].len);
		}
		if (err != 0) {
			adsp_fastrpc_log_missing("opendir", name, err);
			return err;
		}
		adsp_fastrpc_dirs[i].used = true;
		adsp_fastrpc_dirs[i].at = 0;
		uint64_t h = APPS_STD_DIR_BASE + i;
		memcpy(pra[nin].pv, &h, 8u);
		say("fastrpc: apps_std opendir '%s' (%u B of entries)\n", name, adsp_fastrpc_dirs[i].len);
		return 0;
	}
	uint64_t h = 0;
	if (pra[0].len < 8u) {
		return EINVAL;
	}
	memcpy(&h, pra[0].pv, 8u);
	if (h < APPS_STD_DIR_BASE || h >= APPS_STD_DIR_BASE + ADSP_FASTRPC_MAX_DIRS ||
	    !adsp_fastrpc_dirs[h - APPS_STD_DIR_BASE].used) {
		return EINVAL;
	}
	struct adsp_fastrpc_dir *d = &adsp_fastrpc_dirs[h - APPS_STD_DIR_BASE];
	if (op == APPS_STD_OP_CLOSEDIR) {
		if (d->blob != NULL) {
			kfree_data(d->blob, d->len);
		}
		memset(d, 0, sizeof(*d));
		return 0;
	}
	if (pra[nin].len < APPS_STD_DIRENT_SIZE) {
		return EINVAL;
	}
	int32_t b_eof = 1;
	if (d->at + 6u <= d->len) {
		uint8_t namlen = d->blob[d->at + 4u];
		memcpy(pra[nin].pv, d->blob + d->at, 4u);
		memcpy(pra[nin].pv + 4u, d->blob + d->at + 5u, namlen < 254u ? namlen : 254u);
		d->at += 6u + namlen;
		b_eof = 0;
	}
	memcpy(pra[nin].pv + 260u, &b_eof, 4u);
	return 0;
}

/*
 * fopen_with_env_fd: a name found nowhere on the search list gets the native ENOENT.  Handing out
 * an existing file needs a FASTRPC_MAP_FD mapping into the DSP, which this side has not got yet.
 */
static int32_t
adsp_apps_std_fopen_env_fd(uint32_t handle, struct adsp_fastrpc_rev_arg *pra, uint32_t nin, uint32_t nout)
{
	const char *var = adsp_sbuf_str(pra, 1u, 1u), *name = adsp_sbuf_str(pra, 3u, 3u);
	int32_t err;

	if (nin != 5u || nout != 1u || pra[nin].len < 8u || var == NULL || name == NULL ||
	    adsp_sbuf_str(pra, 2u, 2u) == NULL || adsp_sbuf_str(pra, 4u, 4u) == NULL) {
		return EINVAL;
	}
	err = (strncmp(var, "ADSP_LIBRARY_PATH", 17) != 0 && strncmp(var, "DSP_LIBRARY_PATH", 16) != 0) ?
	    APPS_STD_AEE_EBADPARM : adsp_apps_std_stat(name, &adsp_apps_std_buf.st);
	if (err == 0) {
		say("fastrpc: apps_std handle %#x fopen_with_env_fd '%s' exists, fd mapping not served -> ENOSYS\n",
		    handle, name);
		return ENOSYS;
	}
	adsp_fastrpc_log_missing("fopen_with_env_fd", name, err);
	return err;
}

/* Name-based methods: fopen, fopen_with_env, fileExists, fremove, mkdir, stat. */
static int32_t
adsp_apps_std_name_op(uint32_t op, struct adsp_fastrpc_rev_arg *pra, uint32_t nin, uint32_t nout)
{
	if (op == APPS_STD_OP_FOPEN || op == APPS_STD_OP_FOPEN_WITH_ENV) {
		bool env = (op == APPS_STD_OP_FOPEN_WITH_ENV);
		const char *name = adsp_sbuf_str(pra, env ? 3u : 1u, env ? 2u : 0u);
		const char *mode = adsp_sbuf_str(pra, env ? 4u : 2u, env ? 3u : 1u);
		const char *var = env ? adsp_sbuf_str(pra, 1u, 0u) : "";
		const char *delim = env ? adsp_sbuf_str(pra, 2u, 1u) : "";
		int32_t fd = -1, err;
		if (nin != (env ? 5u : 3u) || nout != 1u || pra[nin].len < 4u || name == NULL || mode == NULL ||
		    var == NULL || delim == NULL) {
			return EINVAL;
		}
		err = env ? adsp_apps_std_fopen_env(var, delim, name, mode, &fd) : adsp_apps_std_fopen1(name, mode, &fd);
		if (err != 0) {
			adsp_fastrpc_log_missing(env ? var : "fopen", name, err);
			return err;
		}
		memcpy(pra[nin].pv, &fd, 4u);
		return 0;
	}
	const char *name = adsp_sbuf_str(pra, 1u, op == APPS_STD_OP_EXT ? 1u : 0u);
	char *local = adsp_apps_std_buf.local;
	bool writable = false;
	int32_t err;
	if (name == NULL || nin != 2u) {
		return EINVAL;
	}
	if (op == APPS_STD_OP_EXT) {
		if (nout != 1u || pra[nin].len < sizeof(struct apps_std_stat_wire)) {
			return EINVAL;
		}
		err = adsp_apps_std_stat(name, &adsp_apps_std_buf.st);
		if (err == 0) {
			memcpy(pra[nin].pv, &adsp_apps_std_buf.st, sizeof(adsp_apps_std_buf.st));
		} else {
			adsp_fastrpc_log_missing("stat", name, err);
		}
		return err;
	}
	err = adsp_apps_std_map(name, local, APPS_STD_PATH_MAX, &writable);
	if (op == APPS_STD_OP_FILE_EXISTS) {
		if (nout != 1u || pra[nin].len < 1u) {
			return EINVAL;
		}
		pra[nin].pv[0] = (err == 0 && adsp_apps_std_vfs_stat(local, &adsp_apps_std_buf.st) == 0) ? 1u : 0u;
		return 0;
	}
	if (err == 0 && !writable) {
		err = EROFS;
	}
	if (err == 0 && op == APPS_STD_OP_FREMOVE) {
		err = adsp_apps_std_vfs_unlink(local);
	} else if (err == 0) {
		/* mkdir: the registry and calibration directories already exist on the data volume. */
		err = adsp_apps_std_vfs_stat(local, &adsp_apps_std_buf.st) == 0 ? EEXIST : ENOTSUP;
	}
	if (err != 0) {
		adsp_fastrpc_log_missing(op == APPS_STD_OP_FREMOVE ? "fremove" : "mkdir", name, err);
	}
	return err;
}

static int32_t
adsp_fastrpc_handle_apps_std(uint32_t handle, uint32_t sc, struct adsp_fastrpc_rev_arg *pra)
{
	uint32_t nin = ADSP_SC_INBUFS(sc);
	uint32_t nout = ADSP_SC_OUTBUFS(sc);
	uint32_t op = ADSP_SC_METHOD(sc);
	uint32_t mid = op;

	if (op == APPS_STD_OP_EXT && nin >= 1u && pra[0].len >= 4u) {
		memcpy(&mid, pra[0].pv, 4u);
	}
	switch (op) {
	case APPS_STD_OP_FOPEN:
	case APPS_STD_OP_FOPEN_WITH_ENV:
	case APPS_STD_OP_FILE_EXISTS:
	case APPS_STD_OP_FREMOVE:
	case APPS_STD_OP_MKDIR:
		return adsp_apps_std_name_op(op, pra, nin, nout);
	case APPS_STD_OP_OPENDIR:
	case APPS_STD_OP_CLOSEDIR:
	case APPS_STD_OP_READDIR:
		return adsp_apps_std_dir_op(op, pra, nin);
	case APPS_STD_OP_EXT:
		if (mid == APPS_STD_EXT_STAT) {
			return adsp_apps_std_name_op(op, pra, nin, nout);
		}
		if (mid == APPS_STD_EXT_FOPEN_ENV_FD) {
			return adsp_apps_std_fopen_env_fd(handle, pra, nin, nout);
		}
		break;
	case APPS_STD_OP_PRINT_STRING: {
		const char *s = nin == 2u ? adsp_sbuf_str(pra, 1u, 0u) : NULL;
		if (s == NULL) {
			return EINVAL;
		}
		say("fastrpc: dsp print: %.160s\n", s);
		return 0;
	}
	case APPS_STD_OP_GETENV: {
		const char *var = nin == 2u ? adsp_sbuf_str(pra, 1u, 0u) : NULL;
		if (var == NULL || nout != 2u) {
			return EINVAL;
		}
		/* The daemons run without ADSP_LIBRARY_PATH / DSP_LIBRARY_PATH or any other DSP variable. */
		adsp_fastrpc_log_missing("getenv", var, -1);
		return -1;
	}
	default:
		break;
	}
	if (op > APPS_STD_OP_CLEARERR && op != APPS_STD_OP_FSYNC) {
		say("fastrpc: apps_std handle %#x method %u (ext %u) in=%u out=%u not served -> ENOSYS\n",
		    handle, op, mid, nin, nout);
		return ENOSYS;
	}

	/* FILE methods: the handle is the first primary word. */
	int32_t fd = 0;
	if (nin < 1u || pra[0].len < 4u) {
		return EINVAL;
	}
	memcpy(&fd, pra[0].pv, 4u);
	struct adsp_fastrpc_fd *slot = adsp_fastrpc_fd_get(fd);
	if (slot == NULL) {
		return EBADF;
	}
	int32_t outv = 0, err = 0;
	switch (op) {
	case APPS_STD_OP_FCLOSE:
		err = adsp_apps_std_flush(slot);
		adsp_fastrpc_fd_release(slot);
		return err;
	case APPS_STD_OP_FFLUSH:
	case APPS_STD_OP_FSYNC:
		return adsp_apps_std_flush(slot);
	case APPS_STD_OP_REWIND:
	case APPS_STD_OP_CLEARERR:
		if (op == APPS_STD_OP_REWIND && !slot->writable) {
			slot->pos = 0;
		}
		slot->eof = false;
		return 0;
	case APPS_STD_OP_FREAD: {
		uint32_t want = 0;
		if (nout != 2u || pra[0].len < 8u || pra[nin].len < 8u) {
			return EINVAL;
		}
		memcpy(&want, pra[0].pv + 4u, 4u);
		if (want > pra[nin + 1u].len || slot->writable) {
			return slot->writable ? EBADF : EINVAL;
		}
		uint64_t avail = slot->pos < slot->size ? slot->size - slot->pos : 0ULL;
		uint32_t take = (uint32_t)(avail < want ? avail : want);
		if (take > 0) {
			memcpy(pra[nin + 1u].pv, slot->data + slot->pos, take);
			slot->pos += take;
		}
		slot->eof = take < want;
		outv = slot->eof ? 1 : 0;
		memcpy(pra[nin].pv, &take, 4u);
		memcpy(pra[nin].pv + 4u, &outv, 4u);
		return 0;
	}
	case APPS_STD_OP_FWRITE: {
		uint32_t len = 0;
		if (nin != 2u || nout != 1u || pra[0].len < 8u || pra[nin].len < 8u) {
			return EINVAL;
		}
		memcpy(&len, pra[0].pv + 4u, 4u);
		if (len > pra[1].len || (len > 0 && pra[1].pv == NULL)) {
			return EINVAL;
		}
		if ((err = adsp_apps_std_fwrite(slot, pra[1].pv, len)) != 0) {
			return err;
		}
		memcpy(pra[nin].pv, &len, 4u);
		memcpy(pra[nin].pv + 4u, &outv, 4u);
		return 0;
	}
	case APPS_STD_OP_FLEN: {
		uint64_t len = slot->writable ? slot->pos : slot->size;
		if (nout != 1u || pra[nin].len < 8u) {
			return EINVAL;
		}
		memcpy(pra[nin].pv, &len, 8u);
		return 0;
	}
	case APPS_STD_OP_FTELL:
	case APPS_STD_OP_FEOF:
	case APPS_STD_OP_FERROR:
		if (nout != 1u || pra[nin].len < 4u) {
			return EINVAL;
		}
		outv = op == APPS_STD_OP_FTELL ? (int32_t)slot->pos : (op == APPS_STD_OP_FEOF ? (slot->eof ? 1 : 0) : 0);
		memcpy(pra[nin].pv, &outv, 4u);
		return 0;
	case APPS_STD_OP_FSEEK: {
		int32_t off = 0, whence = 0;
		if (pra[0].len < 12u) {
			return EINVAL;
		}
		memcpy(&off, pra[0].pv + 4u, 4u);
		memcpy(&whence, pra[0].pv + 8u, 4u);
		int64_t base = whence == 0 ? 0 : (whence == 1 ? (int64_t)slot->pos :
		    (whence == 2 ? (int64_t)(slot->writable ? slot->pos : slot->size) : -1));
		if (base < 0 || (off > 0 && base > INT64_MAX - off) || base + off < 0 ||
		    (slot->writable && base + off != (int64_t)slot->pos)) {
			return EINVAL;
		}
		slot->pos = (uint64_t)(base + off);
		slot->eof = false;
		return 0;
	}
	default:
		say("fastrpc: apps_std handle %#x method %u in=%u out=%u not served -> ENOSYS\n", handle, op, nin, nout);
		return ENOSYS;
	}
}

#endif /* _ANNIBALE_ADSP_APPS_STD_INC_ */
