/*
 * Host doubles for tools/tests/test-adsp-fastrpc-probe.py, included by its harness before the
 * annibale_adsp_*.inc files: the kernel VM and boot-arg calls of the FastRPC invoke-buffer code and
 * the data volume behind the apps_std VFS hooks.
 */

/* Kernel VM and boot-arg calls of the invoke-buffer code.  Nothing contiguous is left below 4 GiB
 * (vm_page_find_contiguous on s2m); the lowdma slots map onto the host arrays. */
typedef uintptr_t vm_offset_t;
typedef uint32_t ppnum_t;
typedef int kern_return_t;
#define KERN_SUCCESS 0
#define PAGE_SHIFT 12
#define PAGE_MASK (PAGE_SIZE - 1u)
#define KMA_KOBJECT 1
#define KMA_ZERO 2
#define KMA_DATA 4
#define VM_KERN_MEMORY_IOKIT 0
#define VM_WIMG_DEFAULT 0u
static int g_kernel_map;
#define kernel_map (&g_kernel_map)
static uint64_t g_map_fail_pa = 1u;
static uint32_t g_contig_calls = 0;
static bool PE_parse_boot_argn(const char *name, void *out, int size) {
    assert(size == 8);
    memcpy(out, strcmp(name, "lowdma") == 0 ? &g_lowdma[0] : &g_lowdma[1], 8u);
    return g_lowdma[0] != 0;
}
static vm_offset_t ml_io_map_unmappable(vm_offset_t pa, size_t size, unsigned wimg) {
    (void)wimg;
    if (pa == g_map_fail_pa) return 0;
    if (pa == g_fake_heap_pa && size == sizeof(g_heap_mem)) return (vm_offset_t)g_heap_mem;
    if (pa == g_fake_buf_pa && size == sizeof(g_invoke_mem)) return (vm_offset_t)g_invoke_mem;
    assert(pa == g_fake_sns_pa && size == sizeof(g_sns_mem));
    return (vm_offset_t)g_sns_mem;
}
static void ml_io_unmap(vm_offset_t va, size_t size) { assert(va != 0 && size != 0); }
static kern_return_t kmem_alloc_contig(int *map, vm_offset_t *addr, size_t size, uint64_t mask, ppnum_t max_pnum,
    ppnum_t pnum_mask, int flags, int tag) {
    (void)map; (void)addr; (void)size; (void)mask; (void)max_pnum; (void)pnum_mask; (void)flags; (void)tag;
    g_contig_calls++;
    return 3; /* KERN_NO_SPACE */
}
static uint64_t kvtophys(vm_offset_t va) { (void)va; return 0; }
static void kmem_free(int *map, vm_offset_t addr, size_t size) { (void)map; assert(addr != 0 && size != 0); }
static struct { uint32_t cnt, v0, v1, perm; } g_tz_calls[4];
static uint32_t g_tz_call_count = 0;
static uint32_t g_tz_succeed_on_idx = 0u;

/* In-memory data volume behind the apps_std VFS hooks; lookups collapse "//" and "/./" like namei. */
#define VOL "/private/var/annibale"
struct fs_node { bool used, dir; char path[160]; uint8_t data[64]; uint64_t size; uint32_t ino; };
static struct fs_node g_fs[24];
static uint32_t g_fs_ino = 16u;
static bool g_store_ready = false;
static char g_vfs_trace[8][160];
static uint32_t g_vfs_trace_n = 0;
static uint32_t g_vfs_calls = 0;   /* every VFS hook, to prove the receive path makes none */
static const char k_sensors_list[] = "ambient_light\nproximity\n";
static const char k_gls_cfg[] = "{\"config\":{\"bus\":13}}\n";

static void fs_norm(const char *in, char *out) {
    size_t o = 0;
    for (const char *p = in; *p != '\0' && o + 1u < 160u;) {
        if (p[0] == '/' && p[1] == '/') { p++; continue; }
        if (p[0] == '/' && p[1] == '.' && (p[2] == '/' || p[2] == '\0')) { p += 2; continue; }
        out[o++] = *p++;
    }
    out[o] = '\0';
}
static struct fs_node *fs_find(const char *path) {
    char n[160];
    fs_norm(path, n);
    for (uint32_t i = 0; i < 24u; i++) {
        if (g_fs[i].used && strcmp(g_fs[i].path, n) == 0) return &g_fs[i];
    }
    return NULL;
}
static struct fs_node *fs_add(const char *path, bool dir, const void *data, uint64_t size) {
    uint32_t i = 0;
    while (i < 24u && g_fs[i].used) i++;
    assert(i < 24u && size <= sizeof(g_fs[i].data));
    struct fs_node *f = &g_fs[i];
    memset(f, 0, sizeof(*f));
    f->used = true;
    f->dir = dir;
    f->ino = ++g_fs_ino;
    fs_norm(path, f->path);
    if (size > 0) memcpy(f->data, data, size);
    f->size = size;
    return f;
}
static bool adsp_apps_std_store_ready(void) { g_vfs_calls++; return g_store_ready; }
static int adsp_apps_std_vfs_load(const char *local, uint8_t **data_out, uint64_t *size_out) {
    struct fs_node *f = fs_find(local);
    g_vfs_calls++;
    if (g_vfs_trace_n < 8u) snprintf(g_vfs_trace[g_vfs_trace_n++], sizeof(g_vfs_trace[0]), "%s", local);
    if (f == NULL) return ENOENT;
    if (f->dir) return EISDIR;
    *data_out = NULL;
    if (f->size > 0) {
        *data_out = (uint8_t *)kalloc_data(f->size, Z_WAITOK);
        memcpy(*data_out, f->data, f->size);
    }
    *size_out = f->size;
    return 0;
}
static bool g_short_write;
static int adsp_apps_std_vfs_write(const char *local, const uint8_t *data, uint64_t len,
    uint64_t offset, bool append, bool create, bool truncate) {
    struct fs_node *f = fs_find(local);
    g_vfs_calls++;
    if (f == NULL) {
        char parent[160];
        fs_norm(local, parent);
        *strrchr(parent, '/') = '\0';
        const struct fs_node *p = fs_find(parent);
        if (!create || p == NULL || !p->dir) return ENOENT;
        f = fs_add(local, false, NULL, 0);
    }
    if (f->dir) return EISDIR;
    if (truncate) f->size = 0;
    if (append) offset = f->size;
    bool short_write = len > 1u && g_short_write;
    if (short_write) {
        g_short_write = false;
        len /= 2u;
    }
    if (offset > sizeof(f->data) || len > sizeof(f->data) - offset) return EFBIG;
    if (len > 0) {
        if (offset > f->size) memset(f->data + f->size, 0, offset - f->size);
        memcpy(f->data + offset, data, len);
        if (offset + len > f->size) f->size = offset + len;
    }
    return short_write ? EIO : 0;
}
/* Records { u32 ino, u8 namlen, name, NUL } for ".", ".." and the direct children, like VNOP_READDIR. */
static int adsp_apps_std_vfs_listdir(const char *local, uint8_t **blob_out, uint32_t *len_out) {
    const struct fs_node *d = fs_find(local);
    g_vfs_calls++;
    uint8_t buf[1024];
    uint32_t len = 0;
    if (d == NULL) return ENOENT;
    if (!d->dir) return ENOTDIR;
    size_t dl = strlen(d->path);
    for (uint32_t i = 0; i < 26u; i++) {
        const struct fs_node *c = i < 2u ? d : &g_fs[i - 2u];
        const char *name = i == 0 ? "." : (i == 1u ? ".." : c->path + dl + 1u);
        if (i >= 2u && (!c->used || strncmp(c->path, d->path, dl) != 0 || c->path[dl] != '/' ||
            strchr(c->path + dl + 1u, '/') != NULL)) continue;
        uint8_t nl = (uint8_t)strlen(name);
        assert(len + 6u + nl <= sizeof(buf));
        memcpy(buf + len, &c->ino, 4u);
        buf[len + 4u] = nl;
        memcpy(buf + len + 5u, name, nl + 1u);
        len += 6u + nl;
    }
    *blob_out = (uint8_t *)kalloc_data(len, Z_WAITOK);
    memcpy(*blob_out, buf, len);
    *len_out = len;
    return 0;
}
static int adsp_apps_std_vfs_unlink(const char *local) {
    struct fs_node *f = fs_find(local);
    g_vfs_calls++;
    if (f == NULL) return ENOENT;
    if (f->dir) return EPERM;
    f->used = false;
    return 0;
}
struct apps_std_stat_wire;
static int adsp_apps_std_vfs_stat(const char *local, struct apps_std_stat_wire *st);
