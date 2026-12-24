#!/usr/bin/env python3
"""Host ASan+UBSan tests for APFS write_generation_counter, UF_TRACKED doc_id, and va_nchildren."""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
APFS_DIR = ROOT / "xnu/files/bsd/miscfs/apfs"

STUBS = r"""
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <time.h>

#ifndef __unused
#define __unused __attribute__((unused))
#endif

#define KERNEL 1
#define MAXPATHLEN 1024
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#define PROTECTION_CLASS_DEFAULT 0
#define PROTECTION_CLASS_D 4
#define APFS_INCOMPAT_CASE_INSENSITIVE 0x1u
#define APFS_SYNTH_NAMELEN 256
#define NSEC_PER_SEC 1000000000ULL

#define VOL_CAPABILITIES_FORMAT 0
#define VOL_CAPABILITIES_INTERFACES 1
#define VOL_CAP_FMT_PERSISTENTOBJECTIDS 0x00000001u
#define VOL_CAP_FMT_SYMBOLICLINKS 0x00000002u
#define VOL_CAP_FMT_HARDLINKS 0x00000004u
#define VOL_CAP_FMT_JOURNAL 0x00000008u
#define VOL_CAP_FMT_JOURNAL_ACTIVE 0x00000010u
#define VOL_CAP_FMT_SPARSE_FILES 0x00000040u
#define VOL_CAP_FMT_ZERO_RUNS 0x00000080u
#define VOL_CAP_FMT_CASE_SENSITIVE 0x00000100u
#define VOL_CAP_FMT_CASE_PRESERVING 0x00000200u
#define VOL_CAP_FMT_FAST_STATFS 0x00000400u
#define VOL_CAP_FMT_2TB_FILESIZE 0x00000800u
#define VOL_CAP_FMT_HIDDEN_FILES 0x00004000u
#define VOL_CAP_FMT_PATH_FROM_ID 0x00008000u
#define VOL_CAP_FMT_DOCUMENT_ID 0x00020000u
#define VOL_CAP_FMT_CLONE_MAPPING 0x00080000u
#define VOL_CAP_FMT_WRITE_GENERATION_COUNT 0x00100000u

#define VOL_CAP_INT_ADVLOCK 0x00000001u
#define VOL_CAP_INT_FLOCK 0x00000002u
#define VOL_CAP_INT_EXTENDED_SECURITY 0x00000004u
#define VOL_CAP_INT_EXTENDED_ATTR 0x00000008u
#define VOL_CAP_INT_CLONE 0x00010000u
#define VOL_CAP_INT_RENAME_SWAP 0x00020000u
#define VOL_CAP_INT_RENAME_EXCL 0x00040000u

#define VREG 1
#define VDIR 2
#define VLNK 3
#define VSOCK 4
#define VFIFO 5
#define VCHR 6
#define VBLK 7
#define NULLVP NULL

#define UF_TRACKED 0x00000040u
#define UF_COMPRESSED 0x00000020u

typedef struct { uint32_t capabilities[4]; uint32_t valid[4]; } vol_capabilities_attr_t;
typedef struct vnode *vnode_t;
typedef struct mount *mount_t;
typedef void *vfs_context_t;
typedef struct { uint32_t val[2]; } fsid_t;
struct vfsstatfs {
    fsid_t f_fsid;
    uint32_t f_bsize, f_iosize;
    uint64_t f_blocks, f_bfree, f_bavail, f_bused, f_files, f_ffree;
};
struct vfs_attr {
    uint64_t f_supported;
    uint64_t f_active;
    uint64_t f_objcount, f_bsize, f_iosize, f_blocks, f_bfree, f_bavail, f_bused, f_files, f_ffree, f_quota, f_reserved;
    vol_capabilities_attr_t f_capabilities;
    char f_vol_name[MAXPATHLEN];
    uint8_t f_uuid[16];
};
#define VFSATTR_IS_ACTIVE(a, f) (((a)->f_active & (1ULL << (f))) != 0)
#define VFSATTR_SET_SUPPORTED(a, f) ((a)->f_supported |= (1ULL << (f)))
#define VFSATTR_RETURN(a, f, v) do { if (VFSATTR_IS_ACTIVE(a, f)) { (a)->f = (v); VFSATTR_SET_SUPPORTED(a, f); } } while (0)
enum {
    f_objcount = 0, f_bsize, f_iosize, f_blocks, f_bfree, f_bavail, f_bused, f_files, f_ffree, f_quota, f_reserved,
    f_capabilities, f_vol_name, f_uuid
};

struct vnode_attr {
    uint64_t va_active;
    uint64_t va_supported;
    dev_t va_rdev;
    uint32_t va_nlink;
    uint64_t va_nchildren;
    uint64_t va_data_size, va_total_size, va_total_alloc, va_data_alloc;
    uint32_t va_iosize, va_uid, va_gid, va_flags, va_fsid, va_filerev, va_gen;
    uint16_t va_mode;
    uint64_t va_fileid, va_linkid, va_parentid;
    uint32_t va_write_gencount, va_dataprotect_class, va_document_id;
    int va_type;
    struct timespec va_access_time, va_modify_time, va_change_time, va_create_time;
};
enum {
    va_rdev = 0, va_nlink, va_nchildren, va_data_size, va_total_size, va_total_alloc, va_data_alloc,
    va_iosize, va_uid, va_gid, va_mode, va_flags, va_fileid, va_linkid, va_parentid, va_fsid,
    va_filerev, va_gen, va_write_gencount, va_type, va_dataprotect_class, va_document_id,
    va_access_time, va_modify_time, va_change_time, va_create_time
};
#define VATTR_IS_ACTIVE(a, f) (((a)->va_active & (1ULL << (f))) != 0)
#define VATTR_SET_SUPPORTED(a, f) ((a)->va_supported |= (1ULL << (f)))
#define VATTR_RETURN(a, f, v) do { if (VATTR_IS_ACTIVE(a, f)) { (a)->f = (v); VATTR_SET_SUPPORTED(a, f); } } while (0)

struct apfs_inode {
    uint64_t obj_id, parent_id, private_id;
    uint64_t create_time, mod_time, change_time, access_time, internal_flags;
    int32_t nchildren;
    uint32_t pclass, write_gen, bsd_flags, owner, group;
    uint16_t mode;
    uint64_t size, alloced_size;
    uint32_t rdev, doc_id;
};
struct apfs_synth { uint64_t parent, id; bool alias; char name[APFS_SYNTH_NAMELEN]; };
struct apfs_nx { uint32_t block_size; uint64_t block_count; uint8_t uuid[16]; };
struct apfs_vol { uint64_t num_files, num_dirs, num_symlinks, next_obj_id, alloc_count; uint32_t incompat; char name[64]; };
struct apfs_mount {
    struct apfs_nx am_nx;
    struct apfs_vol am_vol;
    void *am_w;
    mount_t am_mp;
    struct apfs_synth *am_synth;
    uint32_t am_nsynth;
};
struct apfs_node {
    struct apfs_mount *an_mount;
    uint64_t an_id, an_parent, an_size, an_wseq;
    bool an_orphan;
    struct apfs_inode an_ino;
};
struct vnode { int type; struct apfs_node node; };
struct vnop_getattr_args { vnode_t a_vp; struct vnode_attr *a_vap; };

static struct vfsstatfs mock_statfs = { .f_fsid = { .val = { 7, 0 } } };
static struct vfsstatfs *vfs_statfs(mount_t mp) { (void)mp; return &mock_statfs; }
#define APFS_MP(mp) ((struct apfs_mount *)(mp))
#define APFS_VP(vp) (&(vp)->node)
#define APFS_VP_MOUNT(vp) ((vp)->node.an_mount)
#define vnode_isdir(vp) ((vp)->type == VDIR)
#define vnode_vtype(vp) ((vp)->type)
#define apfs_graft_ino(am, id) ((void)(am), (id))
#define apfs_graft_vget(am, ino, id) ((void)(ino), (void)(id), (am))
static int apfs_node_vnode(struct apfs_mount *am, uint64_t id, vnode_t dvp, void *cnp, vnode_t *vpp) {
    (void)am; (void)id; (void)dvp; (void)cnp; (void)vpp; return 0;
}
static int apfs_pool_lock;
static struct apfs_mount *apfs_data_mount = NULL;
static void lck_mtx_lock(int *l) { (void)l; }
static void lck_mtx_unlock(int *l) { (void)l; }
static void apfs_lock_shared(struct apfs_mount *am) { (void)am; }
static void apfs_unlock_shared(struct apfs_mount *am) { (void)am; }
static void apfs_lock_exclusive(struct apfs_mount *am) { (void)am; }
static void apfs_unlock_exclusive(struct apfs_mount *am) { (void)am; }
static uint64_t apfs_wtx_free_blocks(void *w) { (void)w; return 1000; }
static void *apfs_wtx_of(struct apfs_mount *am) { return am->am_w; }
static int apfs_wcommit(struct apfs_mount *am, bool push, uint64_t seq, int why) { (void)am; (void)push; (void)seq; (void)why; return 0; }
static int apfs_wpush_vnode(vnode_t vp, void *ctx) { (void)vp; (void)ctx; return 0; }
static void vnode_iterate(mount_t mp, int f, int (*cb)(vnode_t, void *), void *ctx) { (void)mp; (void)f; (void)cb; (void)ctx; }
#define MNT_WAIT 1
#define APFS_WHY_SYNC 1
#define APFS_ROOT_DIR_INO_NUM 2
#define APFS_PRIV_DIR_INO_NUM 3
#define APFS_MIN_USER_INO_NUM 16
#define APFS_S_IFMT 0170000
#define APFS_S_IFREG 0100000
#define APFS_S_IFDIR 0040000
#define APFS_S_IFLNK 0120000
#define APFS_S_IFSOCK 0140000
#define APFS_S_IFIFO 0010000
#define APFS_S_IFCHR 0020000
#define APFS_S_IFBLK 0060000
#define APFS_INO_EXT_TYPE_RDEV 13
#define APFS_INO_EXT_TYPE_DSTREAM 8
#define APFS_INO_EXT_TYPE_DOCUMENT_ID 14
#define APFS_INO_EXT_TYPE_SPARSE_BYTES 15
#define APFS_INO_EXT_TYPE_NAME 4
#define APFS_XF_DO_NOT_COPY 0x1u
#define APFS_XF_CHILDREN_INHERIT 0x8u
#define APFS_INODE_NO_RSRC_FORK 0x8000u
#define APFS_INODE_HAS_RSRC_FORK 0x4000u
#define APFS_INODE_HAS_FINDER_INFO 0x100u
#define APFS_INODE_HAS_SECURITY_EA 0x40u
#define APFS_INODE_IS_SPARSE 0x200u
#define APFS_INODE_PROT_CLASS_EXPLICIT 0x8u
#define APFS_TYPE_INODE 3
#define APFS_TYPE_DIR_REC 9
#define APFS_TYPE_XATTR 4
#define APFS_TYPE_SIBLING_LINK 12
#define APFS_TYPE_SIBLING_MAP 5
#define APFS_TYPE_DSTREAM_ID 6
#define APFS_TYPE_FILE_EXTENT 8
#define APFS_TYPE_EXTENT 2
#define APFS_TYPE_SNAP_NAME 10
#define APFS_OBJ_ID_MASK 0x0fffffffffffffffULL
#define APFS_OBJ_TYPE_SHIFT 60
#define APFS_J_DREC_HASH_SHIFT 10
#define APFS_J_DREC_LEN_MASK 0x3ffu
#define APFS_DREC_TYPE_MASK 0xfu
#define APFS_DREC_EXT_TYPE_SIBLING_ID 1
#define APFS_XATTR_MAX_EMBEDDED_SIZE 3804u
#define APFS_XATTR_DATA_STREAM 0x1u
#define APFS_XATTR_DATA_EMBEDDED 0x2u
#define APFS_XATTR_FILE_SYSTEM_OWNED 0x4u
#define APFS_PEXT_KIND_SHIFT 60

static uint64_t ufs_darwin_bytes = 0, ufs_darwin_var_bytes = 0;

static inline uint16_t w_le16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static inline uint32_t w_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static inline uint64_t w_le64(const uint8_t *p) {
    return (uint64_t)w_le32(p) | ((uint64_t)w_le32(p + 4) << 32);
}
static inline void w_put_le16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static inline void w_put_le32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}
static inline void w_put_le64(uint8_t *p, uint64_t v) { w_put_le32(p, (uint32_t)v); w_put_le32(p + 4, (uint32_t)(v >> 32)); }
static void w_make_jkey(uint8_t *k, uint64_t id, uint8_t type) { w_put_le64(k, (id & APFS_OBJ_ID_MASK) | ((uint64_t)type << APFS_OBJ_TYPE_SHIFT)); }
static void *apfs_alloc(size_t n) { return calloc(1, n ? n : 1); }
static void apfs_free(void *p, size_t n) { (void)n; free(p); }
static uint64_t mock_now = 1000ULL;
static uint64_t apfs_now_ns(void) { return ++mock_now; }
static uint16_t apfs_mode_to_dtype(uint16_t m) { (void)m; return 8; }
static bool apfs_name_hash(const char *n, size_t l, bool f, uint32_t *h) { (void)n; (void)l; (void)f; *h = 1; return true; }
static bool apfs_names_equal(const char *a, size_t al, const char *b, size_t bl, bool f) {
    (void)f; return al == bl && memcmp(a, b, al) == 0;
}

#define WTX_KEYMAX 320
#define WTX_MAXLEV 4
struct wtree { bool hashed; };
struct wspace { uint64_t free_count; struct { uint32_t per_chunk; } sp; };
struct mock_nx { struct { int (*read)(void *, uint64_t, void *, size_t); int (*write)(void *, uint64_t, const void *, size_t); void *ctx; } dev; };
struct apfs_wtx {
    struct apfs_vol *vol;
    struct mock_nx *nx;
    uint32_t bs;
    bool broken;
    bool in_op;
    uint64_t ops;
    struct wtree fs, eref;
    uint8_t *vsb;
    struct { uint64_t free_count; uint32_t per_chunk; } sp;
};

/* Tiny in-memory key-value store standing in for the APFS fs B-tree. */
struct kv { uint8_t k[WTX_KEYMAX]; uint16_t kl; uint8_t v[4096]; uint16_t vl; bool used; };
static struct kv store[256];
static int wop_begin(struct apfs_wtx *w, uint64_t data_blocks) { (void)data_blocks; assert(!w->in_op); w->in_op = true; w->ops++; return 0; }
static int wop_end(struct apfs_wtx *w, int error) { assert(w->in_op); w->in_op = false; if (error) w->broken = true; return error; }
static int fail_wbt_put = 0;
static int wbt_get(struct apfs_wtx *w, struct wtree *t, const uint8_t *k, uint16_t kl, uint8_t *val, uint16_t *vl, uint16_t vcap) {
    (void)w; (void)t;
    for (int i = 0; i < 256; i++) {
        if (store[i].used && store[i].kl == kl && memcmp(store[i].k, k, kl) == 0) {
            if (vl) *vl = store[i].vl;
            if (val) memcpy(val, store[i].v, store[i].vl < vcap ? store[i].vl : vcap);
            return 0;
        }
    }
    return ENOENT;
}
static int wbt_put(struct apfs_wtx *w, struct wtree *t, const uint8_t *k, uint16_t kl, const uint8_t *v, uint16_t vl) {
    (void)w; (void)t;
    if (fail_wbt_put) {
        return fail_wbt_put;
    }
    for (int i = 0; i < 256; i++) {
        if (store[i].used && store[i].kl == kl && memcmp(store[i].k, k, kl) == 0) {
            memcpy(store[i].v, v, vl); store[i].vl = vl; return 0;
        }
    }
    for (int i = 0; i < 256; i++) {
        if (!store[i].used) {
            store[i].used = true; store[i].kl = kl; memcpy(store[i].k, k, kl);
            store[i].vl = vl; memcpy(store[i].v, v, vl); return 0;
        }
    }
    return ENOSPC;
}
static int wbt_del(struct apfs_wtx *w, struct wtree *t, const uint8_t *k, uint16_t kl) {
    (void)w; (void)t;
    for (int i = 0; i < 256; i++) {
        if (store[i].used && store[i].kl == kl && memcmp(store[i].k, k, kl) == 0) {
            store[i].used = false; return 0;
        }
    }
    return ENOENT;
}
static int wbt_next(struct apfs_wtx *w, struct wtree *t, const uint8_t *k, uint16_t kl, bool after,
    uint8_t *okey, uint16_t *okl, uint8_t *oval, uint16_t *ovl, uint16_t vcap) {
    (void)w; (void)t; (void)k; (void)kl; (void)after; (void)okey; (void)okl; (void)oval; (void)ovl; (void)vcap;
    return ENOENT;
}
static int wbt_floor(struct apfs_wtx *w, struct wtree *t, const uint8_t *k, uint16_t kl,
    uint8_t *okey, uint16_t *okl, uint8_t *oval, uint16_t *ovl, uint16_t vcap) {
    (void)w; (void)t; (void)k; (void)kl; (void)okey; (void)okl; (void)oval; (void)ovl; (void)vcap;
    return ENOENT;
}
static uint64_t wsp_free_blocks(struct apfs_wtx *w) { (void)w; return 1000; }
static int wsp_alloc(struct apfs_wtx *w, uint64_t g, uint64_t want, uint64_t *a, uint64_t *got) {
    (void)w; (void)g; (void)want; (void)a; (void)got; return ENOSPC;
}
static int wsp_free_later(struct apfs_wtx *w, uint64_t a, uint64_t c, bool vo) {
    (void)w; (void)a; (void)c; (void)vo; return 0;
}
static int apfs_readdir(struct apfs_vol *v, uint64_t id, int (*cb)(void *, const char *, size_t, uint64_t, uint8_t), void *ctx) {
    (void)v; (void)id; (void)cb; (void)ctx; return 0;
}
static int apfs_readlink(struct apfs_vol *v, uint64_t id, char *buf, size_t cap, size_t *n) {
    (void)v; (void)id; (void)buf; (void)cap; (void)n; return ENOENT;
}
static int apfs_xattr_list(struct apfs_vol *v, uint64_t id, void *cb, void *ctx) {
    (void)v; (void)id; (void)cb; (void)ctx; return 0;
}
static int apfs_xattr_read(struct apfs_vol *v, uint64_t id, const char *n, void *buf, size_t cap, size_t *out) {
    (void)v; (void)id; (void)n; (void)buf; (void)cap; (void)out; return ENOENT;
}
"""


def extract():
    write_h = (APFS_DIR / "apfs_write.h").read_text()
    wfs = (APFS_DIR / "apfs_wfs.inc").read_text()
    wops = (APFS_DIR / "apfs_wops.inc").read_text()
    wxattr = (APFS_DIR / "apfs_wxattr.inc").read_text()
    wclone = (APFS_DIR / "apfs_wclone.inc").read_text()
    vfsops = (APFS_DIR / "apfs_vfsops.c").read_text()
    sync_inc = (APFS_DIR / "apfs_vfsops_sync.inc").read_text()
    vnops = (APFS_DIR / "apfs_vnops.c").read_text()

    wattr_blk = write_h[write_h.index("struct apfs_wnew {"):write_h.index("#ifndef KERNEL")]
    wfs_blk = wfs[wfs.index("#define WXF_MAX"):wfs.index("static void\nwvsb_add(")]
    wfs_tail = wfs[wfs.index("static void\nwvsb_add("):wfs.index("/* ------------------------------------------------------------------ directory entries */")]
    wd_blk = wfs[wfs.index("/* ------------------------------------------------------------------ directory entries */"):]

    wcount_blk = wops[wops.index("static uint16_t\nwmode_dtype("):wops.index("/* ------------------------------------------------------------------ hard links */")]
    # Skip apfs_w_map which relies on block writes; include apfs_w_setattr, wi_stream, wi_resize, apfs_w_truncate
    setattr_start = wops.index("int\napfs_w_setattr(")
    truncate_end = wops.index("int\napfs_w_map(")
    setattr_trunc = wops[setattr_start:truncate_end]

    wx_blk = wxattr[wxattr.index("static uint64_t\nwx_flag("):]
    wcl_blk = wclone[wclone.index("#define WCL_MAX_ITEMS"):wclone.index("static int\nwcl_xattr_count(")]
    wcl_make = wclone[wclone.index("/* One object of the tree,"):wclone.index("int\napfs_w_clone(")]
    write_fn = wops[wops.index("/* The host tool's file data"):wops.index("#endif /* !KERNEL */")]

    nchildren_fn = vfsops[vfsops.index("uint64_t\napfs_dir_nchildren("):vfsops.index("/* ------------------------------------------------------------------ mount & vfsops */")]
    vfs_getattr = sync_inc[sync_inc.index("static void\napfs_container_space("):sync_inc.index("/* sync(2)")]
    vnop_getattr = vnops[vnops.index("static int\napfs_vnop_getattr("):vnops.index("/* ------------------------------------------------------------------ reading */")]

    return "\n".join([
        wattr_blk, wfs_blk, wfs_tail, wd_blk, wcount_blk,
        setattr_trunc,
        "int apfs_w_map(struct apfs_wtx *w, uint64_t id, uint64_t off, uint64_t len, bool alloc, uint64_t *phys, uint64_t *run) { (void)w; (void)id; (void)off; (void)len; (void)alloc; *phys = 1; *run = 4096; return 0; }",
        write_fn, wx_blk, wcl_blk,
        "static int wcl_data(struct apfs_wtx *w, struct winode *si, uint64_t dst, uint8_t *buf) { (void)w; (void)si; (void)dst; (void)buf; return 0; }",
        "static int wcl_xattrs(struct apfs_wtx *w, uint64_t src, uint64_t dst, uint8_t *buf) { (void)w; (void)src; (void)dst; (void)buf; return 0; }",
        wcl_make, nchildren_fn, vfs_getattr, vnop_getattr,
    ])


TESTS = r"""
static int mock_dev_read(void *ctx, uint64_t off, void *buf, size_t n) { (void)ctx; (void)off; memset(buf, 0, n); return 0; }
static int mock_dev_write(void *ctx, uint64_t off, const void *buf, size_t n) { (void)ctx; (void)off; (void)buf; (void)n; return 0; }
static void load_inode(struct apfs_wtx *w, uint64_t id, struct winode *out, struct apfs_inode *ino) {
    assert(wi_load(w, id, out) == 0);
    memset(ino, 0, sizeof(*ino));
    ino->obj_id = id;
    ino->parent_id = w_le64(out->f + WINO_PARENT);
    ino->nchildren = (int32_t)w_le32(out->f + WINO_NLINK);
    ino->write_gen = w_le32(out->f + WINO_WGEN);
    ino->bsd_flags = w_le32(out->f + WINO_BSDFLAGS);
    ino->mode = w_le16(out->f + WINO_MODE);
    struct wxf *dx = wi_xf(out, APFS_INO_EXT_TYPE_DOCUMENT_ID);
    if (dx && dx->len == 4) ino->doc_id = w_le32(dx->data);
}

int main(void) {
    uint8_t vsb[4096] = {0};
    w_put_le32(vsb + VSB_NEXT_DOC_ID, 100);
    struct apfs_vol vol = { .next_obj_id = 20 };
    struct mock_nx nx_dev = { .dev = { .read = mock_dev_read, .write = mock_dev_write } };
    struct apfs_wtx w = { .vol = &vol, .nx = &nx_dev, .bs = 4096, .vsb = vsb };

    /* Seed root directory inode 2. */
    struct winode root = { .id = APFS_ROOT_DIR_INO_NUM };
    w_put_le16(root.f + WINO_MODE, APFS_S_IFDIR | 0755);
    assert(wi_store(&w, &root) == 0);

    /* 1. Create initializes write_generation_counter to 1 and bumps directory nchildren + write_gen. */
    struct apfs_wnew nw = { .mode = APFS_S_IFREG | 0644 };
    uint64_t fid = 0;
    assert(apfs_w_create(&w, APFS_ROOT_DIR_INO_NUM, "a.txt", 5, &nw, &fid) == 0);

    struct winode wi = {0};
    struct apfs_inode ino = {0};
    load_inode(&w, fid, &wi, &ino);
    assert(ino.write_gen == 1 && ino.doc_id == 0);

    struct winode rwi = {0};
    struct apfs_inode rino = {0};
    load_inode(&w, APFS_ROOT_DIR_INO_NUM, &rwi, &rino);
    assert(rino.nchildren == 1 && rino.write_gen == 1);

    /* 2. Initial setattr with APFS_WA_NOWGEN + UF_TRACKED keeps wgen == 1 and allocates doc_id. */
    struct apfs_wattr init_attr = {
        .set = APFS_WA_FLAGS | APFS_WA_MTIME | APFS_WA_NOWGEN,
        .flags = UF_TRACKED,
        .mtime = 5555,
    };
    assert(apfs_w_setattr(&w, fid, &init_attr) == 0);
    load_inode(&w, fid, &wi, &ino);
    assert(ino.write_gen == 1);
    assert(ino.bsd_flags == UF_TRACKED);
    assert(ino.doc_id == 100);
    assert(w_le32(vsb + VSB_NEXT_DOC_ID) == 101);

    /* Re-applying UF_TRACKED preserves existing doc_id without burning VSB_NEXT_DOC_ID. */
    struct apfs_wattr mod_attr = { .set = APFS_WA_FLAGS, .flags = UF_TRACKED | 0x2 };
    assert(apfs_w_setattr(&w, fid, &mod_attr) == 0);
    load_inode(&w, fid, &wi, &ino);
    assert(ino.write_gen == 2);
    assert(ino.doc_id == 100);
    assert(w_le32(vsb + VSB_NEXT_DOC_ID) == 101);

    /* Pure atime update does not bump write_gen; mtime/mode setattr does. */
    struct apfs_wattr atime_only = { .set = APFS_WA_ATIME, .atime = 7777 };
    assert(apfs_w_setattr(&w, fid, &atime_only) == 0);
    load_inode(&w, fid, &wi, &ino);
    assert(ino.write_gen == 2);

    /* 3. Truncate: size change increments write_gen; same-size keeps it unchanged. */
    assert(apfs_w_truncate(&w, fid, 4096) == 0);
    load_inode(&w, fid, &wi, &ino);
    assert(ino.write_gen == 3);
    assert(apfs_w_truncate(&w, fid, 4096) == 0);
    load_inode(&w, fid, &wi, &ino);
    assert(ino.write_gen == 3);

    /* 4. Write: zero-length write preserves write_gen; non-zero write increments write_gen. */
    assert(apfs_w_write(&w, fid, 0, "a", 0) == 0);
    load_inode(&w, fid, &wi, &ino);
    assert(ino.write_gen == 3);
    assert(apfs_w_write(&w, fid, 0, "hello", 5) == 0);
    load_inode(&w, fid, &wi, &ino);
    assert(ino.write_gen == 4);

    /* 5. Setxattr and rmxattr increment write_gen. */
    assert(apfs_w_setxattr(&w, fid, "user.tag", "ok", 2, 0) == 0);
    load_inode(&w, fid, &wi, &ino);
    assert(ino.write_gen == 5);
    assert(apfs_w_rmxattr(&w, fid, "user.tag") == 0);
    load_inode(&w, fid, &wi, &ino);
    assert(ino.write_gen == 6);

    /* 5. Wraparound skips 0 (Darwin invalid generation). */
    w_put_le32(wi.f + WINO_WGEN, UINT32_MAX);
    wi_bump_wgen(&wi);
    assert(w_le32(wi.f + WINO_WGEN) == 1);

    /* 6. clonefile via wcl_make allocates a fresh doc_id when source has UF_TRACKED. */
    struct wcl_item items[1] = { { .src = fid, .parent = WCL_NONE, .namelen = 5, .name = "b.txt" } };
    struct wcl ctx = { .w = &w, .items = items, .n = 1 };
    struct winode si = {0};
    struct apfs_wattr top = {0};
    uint8_t buf[64] = {0};
    assert(wcl_make(&ctx, 0, APFS_ROOT_DIR_INO_NUM, &top, 0, &si, buf) == 0);
    uint64_t cid = items[0].made;
    assert(cid != 0 && cid != fid);
    load_inode(&w, cid, &wi, &ino);
    assert(ino.bsd_flags == (UF_TRACKED | 0x2));
    assert(ino.doc_id == 101);
    assert(ino.write_gen == 1);
    assert(w_le32(vsb + VSB_NEXT_DOC_ID) == 102);
    load_inode(&w, APFS_ROOT_DIR_INO_NUM, &rwi, &rino);
    assert(rino.nchildren == 2 && rino.write_gen == 2);

    /* 7. apfs_vfs_getattr advertises VOL_CAP_FMT_WRITE_GENERATION_COUNT on writable mounts. */
    struct apfs_mount am = {
        .am_nx = { .block_size = 4096, .block_count = 1024 },
        .am_vol = { .name = "Data" },
        .am_w = &w,
    };
    am.am_mp = (mount_t)&am;
    struct vfs_attr vfa = { .f_active = (1ULL << f_capabilities) };
    assert(apfs_vfs_getattr(am.am_mp, &vfa, NULL) == 0);
    assert(vfa.f_capabilities.valid[VOL_CAPABILITIES_FORMAT] & VOL_CAP_FMT_WRITE_GENERATION_COUNT);
    assert(vfa.f_capabilities.capabilities[VOL_CAPABILITIES_FORMAT] & VOL_CAP_FMT_WRITE_GENERATION_COUNT);

    am.am_w = NULL;
    memset(&vfa.f_capabilities, 0, sizeof(vfa.f_capabilities));
    assert(apfs_vfs_getattr(am.am_mp, &vfa, NULL) == 0);
    assert(vfa.f_capabilities.valid[VOL_CAPABILITIES_FORMAT] & VOL_CAP_FMT_WRITE_GENERATION_COUNT);
    assert(!(vfa.f_capabilities.capabilities[VOL_CAPABILITIES_FORMAT] & VOL_CAP_FMT_WRITE_GENERATION_COUNT));

    /* 8. apfs_vnop_getattr returns va_write_gencount, va_document_id, and dir va_nchildren (+ synth). */
    struct apfs_synth synth[2] = {
        { .parent = APFS_ROOT_DIR_INO_NUM, .id = 0x0FFFFFFFFFFFF001ULL, .name = "s1" },
        { .parent = 999, .id = 0x0FFFFFFFFFFFF002ULL, .name = "other" },
    };
    am.am_synth = synth;
    am.am_nsynth = 2;

    struct vnode dir_vp = { .type = VDIR, .node = { .an_mount = &am, .an_id = APFS_ROOT_DIR_INO_NUM, .an_ino = rino } };
    struct vnode_attr dva = { .va_active = (1ULL << va_nchildren) | (1ULL << va_write_gencount) };
    struct vnop_getattr_args dgap = { .a_vp = &dir_vp, .a_vap = &dva };
    assert(apfs_vnop_getattr(&dgap) == 0);
    assert((dva.va_supported & (1ULL << va_nchildren)) != 0);
    assert(dva.va_nchildren == 3); /* 2 on-disk children + 1 matching synthetic entry */
    assert(dva.va_write_gencount == 2);

    struct vnode reg_vp = { .type = VREG, .node = { .an_mount = &am, .an_id = cid, .an_ino = ino } };
    struct vnode_attr fva = { .va_active = (1ULL << va_nchildren) | (1ULL << va_write_gencount) | (1ULL << va_document_id) };
    struct vnop_getattr_args fgap = { .a_vp = &reg_vp, .a_vap = &fva };
    assert(apfs_vnop_getattr(&fgap) == 0);
    assert((fva.va_supported & (1ULL << va_nchildren)) == 0);
    assert(fva.va_write_gencount == 1);
    assert(fva.va_document_id == 101);

    /* 9a. Error inside wi_ensure_docid during apfs_w_setattr still calls wop_end and leaves VSB_NEXT_DOC_ID intact. */
    uint64_t fid2 = 0;
    assert(apfs_w_create(&w, APFS_ROOT_DIR_INO_NUM, "c.txt", 5, &nw, &fid2) == 0);
    assert(wi_load(&w, fid2, &wi) == 0);
    for (int x = 0; wi.nxf < WXF_MAX; x++) {
        uint8_t dummy = (uint8_t)x;
        assert(wi_xf_set(&wi, (uint8_t)(20 + x), 0, &dummy, 1) == 0);
    }
    assert(wi_store(&w, &wi) == 0);
    struct apfs_wattr fail_attr = { .set = APFS_WA_FLAGS | APFS_WA_NOWGEN, .flags = UF_TRACKED };
    assert(apfs_w_setattr(&w, fid2, &fail_attr) == EINVAL);
    assert(!w.in_op && w.broken);
    assert(w_le32(vsb + VSB_NEXT_DOC_ID) == 102);

    /* 9b. Error inside wi_store also closes the transaction via wop_end. */
    w.broken = false;
    fail_wbt_put = EIO;
    assert(apfs_w_setattr(&w, fid, &fail_attr) == EIO);
    fail_wbt_put = 0;
    assert(!w.in_op && w.broken);

    puts("PASS: APFS write_gen, UF_TRACKED doc_id, and va_nchildren contract tests passed");
    return 0;
}
"""


def main():
    prod = extract()
    with tempfile.TemporaryDirectory(prefix="apfs-contracts-") as directory:
        cfile = Path(directory) / "test.c"
        binary = Path(directory) / "test"
        cfile.write_text(STUBS + "\n" + prod + "\n" + TESTS)
        subprocess.run(
            [os.environ.get("CC", "cc"), "-std=c11", "-Wall", "-Wextra", "-Werror",
             "-Wno-unused-function", "-fsanitize=address,undefined", str(cfile), "-o", str(binary)],
            check=True,
        )
        subprocess.run([str(binary)], check=True)


if __name__ == "__main__":
    main()
