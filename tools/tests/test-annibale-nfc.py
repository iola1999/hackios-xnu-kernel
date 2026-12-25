#!/usr/bin/env python3
"""Host ASan+UBSan tests for SN220U NFC N0 QTEE check and /dev/annibale-nfc driver.

Compiles production C sources directly:
  1. annibale_qtee.c -> N0 UID 0x108 / op 1 / dev 0x506 fail-closed 5-tuple matrix,
     unclamped raw_len check, sec_obj release, clientEnv persistence, CPFM non-regression.
  2. annibale_nfc.c (+ annibale_nfc_i2c.inc + annibale_nfc_ce.inc) -> boot-arg opt-in,
     read-only GET_INFO & CHECK_OWNER, egpio/GPIO35/GPIO74 safety, bit-level open-drain I2C,
     NACK standby retries, 2-stage NCI read, VEN reset, §5.1 silent-CE sequence, 0xA4 /
     download-mode aborts, async panel screen-state worker, and loader_return quiesce.
"""
from pathlib import Path
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
BSD = ROOT / "xnu/files/bsd"
DRIVERS = BSD / "dev/annibale"

QTEE_HARNESS_HEAD = r"""
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uintptr_t vm_offset_t;
typedef size_t vm_size_t;
typedef int kern_return_t;
#define KERN_SUCCESS 0
#define PAGE_MASK 0x3ffful
#define round_page(x) (((x) + PAGE_MASK) & ~PAGE_MASK)
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#ifndef __DECONST
#define __DECONST(t, v) ((t)(uintptr_t)(const void *)(v))
#endif
#define bzero(p, n) memset((p), 0, (n))
#define KMA_KOBJECT 1
#define KMA_ZERO 2
#define KMA_DATA 4
#define VM_KERN_MEMORY_IOKIT 3
#define kernel_map NULL
#define NSEC_PER_MSEC 1000000ull
#define LCK_GRP_DECLARE(n, s) int n __attribute__((unused))
#define LCK_MTX_DECLARE(n, g) int n
#define SYSCTL_DECL(x) extern int x
#define SYSCTL_INT(a, b, c, d, e, f, g) static int sysctl_int_##c __attribute__((unused))
#define SYSCTL_QUAD(a, b, c, d, e, f) static int sysctl_quad_##c __attribute__((unused))
#define qtee_silent_printf(...) do { if (0) printf(__VA_ARGS__); } while (0)

static int qtee_lock_depth;
static void lck_mtx_lock(int *l) { (void)l; assert(qtee_lock_depth == 0); qtee_lock_depth = 1; }
static void lck_mtx_unlock(int *l) { (void)l; assert(qtee_lock_depth == 1); qtee_lock_depth = 0; }
static void delay_for_interval(uint32_t n, uint64_t u) { (void)n; (void)u; }
void IOSleep(unsigned int ms) { (void)ms; }
void FlushPoC_DcacheRegion(vm_offset_t va, size_t len) { (void)va; (void)len; }
int annibale_ufs_part_read(const char *p, uint64_t o, void *b, uint64_t l) { (void)p; (void)o; (void)b; (void)l; return -1; }
bool annibale_scm_waitq(int64_t a, uint64_t q, uint64_t *f) { (void)a; (void)q; (void)f; return false; }

static uint8_t *alloc_slots[16];
static size_t alloc_count;
static kern_return_t kmem_alloc_contig(void *map, vm_offset_t *va, vm_size_t size, vm_offset_t mask,
    vm_offset_t top, vm_offset_t align, int flags, int tag) {
    (void)map; (void)mask; (void)top; (void)align; (void)flags; (void)tag;
    uint8_t *p = aligned_alloc(4096, size);
    assert(p != NULL && alloc_count < 16);
    memset(p, 0, size);
    alloc_slots[alloc_count++] = p;
    *va = (vm_offset_t)p;
    return KERN_SUCCESS;
}
static void kmem_free(void *map, vm_offset_t va, vm_size_t size) { (void)map; (void)va; (void)size; }
uint64_t kvtophys(vm_offset_t va) { return (uint64_t)va; }

/* Minimal stub for annibale_qtee_fs.inc */
static uint64_t qtee_rpmb_ops, qtee_fs_ops, qtee_time_ops;
static unsigned vfs_seed_calls;
static void qtee_vfs_seed_from_persist(void) { vfs_seed_calls++; }
static void qtee_listener_dispatch_rpmb(uint8_t *b, size_t l) { (void)b; (void)l; qtee_rpmb_ops++; }
static void qtee_listener_dispatch_fs(uint8_t *b, size_t l) { (void)b; (void)l; qtee_fs_ops++; }
static void qtee_listener_dispatch_time(uint8_t *b, size_t l) { (void)b; (void)l; qtee_time_ops++; }
static uint32_t qtee_rd_u32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static void qtee_wr_u32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }

/* Configurable mock QTEE SMC responder */
static struct {
    int64_t open_sr;
    int32_t open_res;
    uint32_t open_handle;
    int64_t inv_sr;
    int32_t inv_res;
    uint32_t inv_rlen;
    uint8_t inv_byte;
    unsigned nfc_open_calls;
    unsigned nfc_inv_calls;
    unsigned nfc_rel_calls;
    unsigned env_rel_calls;
    uint32_t last_counts;
    uint32_t last_dev_id;
    uint32_t last_bo_wire_size;
} mock_tz;

static int64_t mock_qtee_smc64(uint64_t smc_id, uint64_t arginfo, uint64_t a0, uint64_t a1,
    uint64_t a2, uint64_t a3, uint64_t *r1, uint64_t *r2, uint64_t *r3);
"""

QTEE_HARNESS_TAIL = r"""
static int64_t
mock_qtee_smc64(uint64_t smc_id, uint64_t arginfo, uint64_t a0, uint64_t a1,
    uint64_t a2, uint64_t a3, uint64_t *r1, uint64_t *r2, uint64_t *r3)
{
    (void)arginfo; (void)a1; (void)a2; (void)a3;
    if (r1) *r1 = 0;
    if (r2) *r2 = 0;
    if (r3) *r3 = 0;
    if (smc_id == QTEE_SMC_SHM_ENABLE) return 0;
    if (smc_id == QTEE_SMC_SHM_CREATE) { if (r2) *r2 = 0x55aa; return 0; }
    assert(smc_id == QTEE_SMC_INVOKE);

    uint8_t *buf = (uint8_t *)(uintptr_t)a0;
    struct qtee_msg_hdr *hdr = (struct qtee_msg_hdr *)buf;
    union qtee_tz_arg *args = (union qtee_tz_arg *)(buf + sizeof(*hdr));

    /* Root clientEnv open */
    if (hdr->tzhandle == QTEE_OBJ_ROOT && hdr->op == QTEE_ROOT_OP_REG_CRED) {
        args[1].handle = 100;
        if (r2) *r2 = QTEE_OBJ_OK;
        return 0;
    }
    /* Guard: persistent clientEnv must NEVER be released */
    if (hdr->tzhandle == 100 && hdr->op == QTEE_OP_RELEASE) {
        mock_tz.env_rel_calls++;
        if (r2) *r2 = QTEE_OBJ_OK;
        return 0;
    }
    /* IClientEnv_open(uid) */
    if (hdr->tzhandle == 100 && hdr->op == QTEE_CLIENTENV_OP_OPEN) {
        uint32_t uid = qtee_rd_u32(buf + args[0].b.offset);
        if (uid == QTEE_UID_NFC_SEC) {
            mock_tz.nfc_open_calls++;
            if (mock_tz.open_sr != 0) return mock_tz.open_sr;
            if (r2) *r2 = (uint64_t)(uint32_t)mock_tz.open_res;
            if (mock_tz.open_res == QTEE_OBJ_OK) args[1].handle = (int32_t)mock_tz.open_handle;
            return 0;
        }
        if (uid == QTEE_UID_REG_LISTENER) { args[1].handle = 200; if (r2) *r2 = 0; return 0; }
        if (uid == QTEE_UID_APPLOADER)    { args[1].handle = 201; if (r2) *r2 = 0; return 0; }
        if (uid == QTEE_UID_CPFM)         { args[1].handle = 202; if (r2) *r2 = 0; return 0; }
        abort();
    }
    /* NFC security-zone object */
    if (hdr->tzhandle == mock_tz.open_handle && mock_tz.open_handle != 0) {
        if (hdr->op == QTEE_OP_RELEASE) {
            mock_tz.nfc_rel_calls++;
            if (r2) *r2 = QTEE_OBJ_OK;
            return 0;
        }
        assert(hdr->op == QTEE_NFC_SEC_OP_CHECK);
        mock_tz.nfc_inv_calls++;
        mock_tz.last_counts = hdr->counts;
        assert(args[0].b.size == 4u);
        mock_tz.last_dev_id = qtee_rd_u32(buf + args[0].b.offset);
        mock_tz.last_bo_wire_size = args[1].b.size;
        if (mock_tz.inv_sr != 0) return mock_tz.inv_sr;
        if (r2) *r2 = (uint64_t)(uint32_t)mock_tz.inv_res;
        if (mock_tz.inv_res == QTEE_OBJ_OK) {
            buf[args[1].b.offset] = mock_tz.inv_byte;
            args[1].b.size = mock_tz.inv_rlen;
        }
        return 0;
    }
    /* Baseband CPFM / listener / apploader regression path */
    if (hdr->tzhandle == 200 && hdr->op == 0) { if (r2) *r2 = 0; return 0; }
    if (hdr->tzhandle == 201 && hdr->op == QTEE_APPLOADER_OP_EMBED) { args[1].handle = 203; if (r2) *r2 = 0; return 0; }
    if (hdr->tzhandle == 202 && hdr->op == QTEE_CPFM_OP_CHECK_FIDS) {
        buf[args[1].b.offset] = 0x5a;
        args[1].b.size = 1;
        if (r2) *r2 = 0;
        return 0;
    }
    abort();
}

int main(void)
{
    struct annibale_qtee_nfc_result r;

    /* 1. AP owned: clean 5-tuple (0, 0, 0, raw_len=1, sec=0), no /persist VFS seed! */
    memset(&mock_tz, 0, sizeof(mock_tz));
    mock_tz.open_handle = 301; mock_tz.inv_rlen = 1; mock_tz.inv_byte = 0;
    assert(annibale_qtee_nfc_secure_check(&r) == ANNIBALE_QTEE_NFC_AP);
    assert(r.owner == ANNIBALE_QTEE_NFC_AP && r.transport_err == 0 && r.open_res == 0 &&
           r.invoke_res == 0 && r.raw_len == 1 && r.sec_state == 0);
    assert(mock_tz.last_counts == 0x11u && mock_tz.last_dev_id == 0x506u && mock_tz.last_bo_wire_size == 1u);
    assert(mock_tz.nfc_rel_calls == 1 && mock_tz.env_rel_calls == 0 && vfs_seed_calls == 0);

    /* 2. SECURE owned: sec_state=1 */
    mock_tz.inv_byte = 1;
    assert(annibale_qtee_nfc_secure_check(&r) == ANNIBALE_QTEE_NFC_SECURE);
    assert(r.owner == ANNIBALE_QTEE_NFC_SECURE && r.raw_len == 1 && r.sec_state == 1);
    assert(mock_tz.nfc_rel_calls == 2 && mock_tz.env_rel_calls == 0);

    /* 3. open_res=12 (vendor quirk -> MUST fail closed as UNKNOWN!) */
    mock_tz.open_res = 12; mock_tz.inv_byte = 0;
    assert(annibale_qtee_nfc_secure_check(&r) == ANNIBALE_QTEE_NFC_UNKNOWN);
    assert(r.open_res == 12 && r.invoke_res == -1 && r.owner == ANNIBALE_QTEE_NFC_UNKNOWN);
    assert(mock_tz.nfc_rel_calls == 2); /* handle not opened */

    /* 4. invoke_res=10 (factory nxp-nci.ko:0x4ac secure_peripheral_not_found -> AP-owned, still release sec_obj!) */
    mock_tz.open_res = 0; mock_tz.inv_res = 10; mock_tz.inv_rlen = 0;
    assert(annibale_qtee_nfc_secure_check(&r) == ANNIBALE_QTEE_NFC_AP);
    assert(r.open_res == 0 && r.invoke_res == 10 && r.raw_len == 0 && r.owner == ANNIBALE_QTEE_NFC_AP);
    assert(mock_tz.nfc_rel_calls == 3);

    /* 4b. Other non-zero invoke_res=11 -> MUST still fail closed as UNKNOWN, still release sec_obj! */
    mock_tz.open_res = 0; mock_tz.inv_res = 11;
    assert(annibale_qtee_nfc_secure_check(&r) == ANNIBALE_QTEE_NFC_UNKNOWN);
    assert(r.open_res == 0 && r.invoke_res == 11 && r.owner == ANNIBALE_QTEE_NFC_UNKNOWN);
    assert(mock_tz.nfc_rel_calls == 4);

    /* 5. raw_len=0 with invoke_res=0 -> UNKNOWN */
    mock_tz.inv_res = 0; mock_tz.inv_rlen = 0;
    assert(annibale_qtee_nfc_secure_check(&r) == ANNIBALE_QTEE_NFC_UNKNOWN);
    assert(r.raw_len == 0 && r.sec_state == 0xffffffffu && mock_tz.nfc_rel_calls == 5);

    /* 6. raw_len=2 with byte 0 -> UNKNOWN (catches unclamped rlen > wire size 1!) */
    mock_tz.inv_rlen = 2; mock_tz.inv_byte = 0;
    assert(annibale_qtee_nfc_secure_check(&r) == ANNIBALE_QTEE_NFC_UNKNOWN);
    assert(r.raw_len == 2 && r.sec_state == 0 && mock_tz.last_bo_wire_size == 1u && mock_tz.nfc_rel_calls == 6);

    /* 7. Invalid sec_state=2 -> UNKNOWN */
    mock_tz.inv_rlen = 1; mock_tz.inv_byte = 2;
    assert(annibale_qtee_nfc_secure_check(&r) == ANNIBALE_QTEE_NFC_UNKNOWN);
    assert(r.sec_state == 2 && mock_tz.nfc_rel_calls == 7);

    /* 8. Transport error on open -> UNKNOWN */
    mock_tz.open_sr = -5; mock_tz.inv_byte = 0;
    assert(annibale_qtee_nfc_secure_check(&r) == ANNIBALE_QTEE_NFC_UNKNOWN);
    assert(r.transport_err == EIO && mock_tz.nfc_rel_calls == 7);

    /* 9. Transport error on invoke -> UNKNOWN, sec_obj still released! */
    mock_tz.open_sr = 0; mock_tz.inv_sr = -5;
    assert(annibale_qtee_nfc_secure_check(&r) == ANNIBALE_QTEE_NFC_UNKNOWN);
    assert(r.transport_err == EIO && mock_tz.nfc_rel_calls == 8);

    /* 10. Null sec_obj on open_res=0 -> UNKNOWN */
    mock_tz.inv_sr = 0; mock_tz.open_handle = 0;
    assert(annibale_qtee_nfc_secure_check(&r) == ANNIBALE_QTEE_NFC_UNKNOWN);
    assert(mock_tz.nfc_rel_calls == 8 && mock_tz.env_rel_calls == 0);

    /* 11. Baseband CPFM non-regression: annibale_qtee_init() seeds persist & reuses clientEnv */
    assert(annibale_qtee_init() == 0);
    assert(annibale_qtee_ready() && vfs_seed_calls == 1 && mock_tz.env_rel_calls == 0);
    uint8_t req[4] = { 1, 2, 3, 4 }, resp[8] = { 0 };
    size_t resp_len = 0;
    assert(annibale_qtee_pfm_check(false, req, sizeof(req), resp, sizeof(resp), &resp_len) == 0);
    assert(resp_len == 1 && resp[0] == 0x5a);

    for (size_t i = 0; i < alloc_count; i++) free(alloc_slots[i]);
    printf("qtee-nfc: 10 fail-closed N0 cases + CPFM non-regression PASS\n");
    return 0;
}
"""

NFC_HARNESS_HEAD = r"""
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/types.h>
#include <sys/annibale_nfc.h>
#include <sys/annibale_rest.h>
#include "annibale_qtee.h"

#undef __unused
#define __unused __attribute__((unused))
#ifndef ERESTART
#define ERESTART (-1)
#endif
typedef uintptr_t vm_offset_t;
typedef size_t vm_size_t;
typedef int kern_return_t;
typedef int wait_result_t;
typedef void *thread_t;
typedef const volatile void *event_t;
struct proc;
struct uio { uint8_t *buf; size_t len; size_t pos; };

#define KERN_SUCCESS 0
#define THREAD_NULL NULL
#define PZERO 0
#define PCATCH 0x100
#define IO_NDELAY 0x04
#define NSEC_PER_USEC 1000ull
#define NSEC_PER_MSEC 1000000ull
#define DEVFS_CHAR 0
#define UID_ROOT 0
#define GID_WHEEL 0
#define bzero(p, n) memset((p), 0, (n))
#define LCK_GRP_DECLARE(n, s) int n __unused
#define LCK_MTX_DECLARE(n, g) int n
#define os_atomic_load(p, o) (*(p))
#define os_atomic_store(p, v, o) (*(p) = (v))
#define os_atomic_xchg(p, v, o) __atomic_exchange_n((p), (v), __ATOMIC_SEQ_CST)
#define THREAD_UNINT 0
#define THREAD_AWAKENED 0
#define THREAD_CONTINUE_NULL NULL
#define nfc_silent_printf(...) do { if (0) printf(__VA_ARGS__); } while (0)

struct cdevsw {
    void *d_open, *d_close, *d_read, *d_write, *d_ioctl, *d_stop, *d_reset, *d_select, *d_mmap, *d_strategy;
    int d_type;
};
#define eno_stop NULL
#define eno_reset NULL
#define eno_select NULL
#define eno_mmap NULL
#define eno_strat NULL

static user_ssize_t uio_resid(struct uio *u) { return (user_ssize_t)(u->len - u->pos); }
static int uiomove(caddr_t cp, int n, struct uio *u) {
    assert(n >= 0 && u->pos + (size_t)n <= u->len);
    memcpy(cp, u->buf + u->pos, (size_t)n); /* direction set per call via uio_is_read */
    return 0;
}
static bool uio_read_dir;
static int uiomove_dir(caddr_t cp, int n, struct uio *u) {
    assert(n >= 0 && u->pos + (size_t)n <= u->len);
    if (uio_read_dir) memcpy(u->buf + u->pos, cp, (size_t)n);
    else memcpy(cp, u->buf + u->pos, (size_t)n);
    u->pos += (size_t)n;
    return 0;
}
#define uiomove uiomove_dir

static int lock_held;
static void lck_mtx_lock(int *l) { (void)l; assert(!lock_held); lock_held = 1; }
static void lck_mtx_unlock(int *l) { (void)l; assert(lock_held); lock_held = 0; }

static int boot_arg_nfc = -1;
static int dev_nodes, dev_mode, dev_uid, dev_gid, removed_majors;
static bool make_node_fail;
static bool annibale_platform_is_annibale(void) { return true; }
static bool PE_parse_boot_argn(const char *n, void *v, size_t s) {
    assert(!strcmp(n, "nfc"));
    if (boot_arg_nfc < 0) return false;
    memcpy(v, &boot_arg_nfc, s);
    return true;
}
static int cdevsw_add(int i, const struct cdevsw *d) { (void)i; (void)d; return 41; }
static int cdevsw_remove(int i, const struct cdevsw *d) { (void)i; (void)d; removed_majors++; return 0; }
static void *devfs_make_node(dev_t d, int c, int u, int g, int mode, const char *n) {
    (void)d; (void)c;
    assert(!strcmp(n, "annibale-nfc"));
    if (make_node_fail) return NULL;
    dev_nodes++; dev_uid = u; dev_gid = g; dev_mode = mode;
    return &dev_nodes;
}

static bool nfc_busy_now;
static unsigned nfc_busy_transitions;
void annibale_busy(enum annibale_busy who, bool busy) {
    assert(who == ANNIBALE_BUSY_NFC);
    if (nfc_busy_now != busy) nfc_busy_transitions++;
    nfc_busy_now = busy;
}
static bool panel_off_state;
bool annibale_panel_is_off(void) { return panel_off_state; }

static unsigned wakeups, worker_starts, worker_assert_waits, worker_clear_waits, worker_blocks;
static bool inject_panel_in_assert_wait;
static bool stop_worker_on_block;
static void (*panel_inject_cb)(bool on);
static void thread_wakeup(event_t e) { (void)e; wakeups++; }
static void wakeup(void *e) { (void)e; wakeups++; }
static void assert_wait(event_t e, int how) {
    (void)e; (void)how;
    worker_assert_waits++;
    if (inject_panel_in_assert_wait && panel_inject_cb) {
        inject_panel_in_assert_wait = false;
        panel_inject_cb(false); /* simulate concurrent panel toggle during assert_wait window */
    }
}
static void clear_wait(thread_t t, int r) { (void)t; (void)r; worker_clear_waits++; }
static void thread_block(void *c) {
    (void)c;
    worker_blocks++;
    if (stop_worker_on_block) {
        extern void host_set_worker_stop(void);
        host_set_worker_stop();
    }
}
static kern_return_t kernel_thread_start(void (*fn)(void *, wait_result_t), void *arg, thread_t *th) {
    (void)fn; (void)arg;
    worker_starts++;
    *th = (thread_t)&worker_starts;
    return KERN_SUCCESS;
}
static void thread_set_thread_name(thread_t t, const char *n) { (void)t; assert(!strcmp(n, "annibale-nfc")); }
static void thread_deallocate(thread_t t) { (void)t; }
static kern_return_t thread_terminate(thread_t t) { (void)t; return KERN_SUCCESS; }
static thread_t current_thread(void) { return (thread_t)&worker_starts; }

/* ---- Simulated time, QTEE, TLMM, GCC, and bit-level open-drain I2C + SN220U ---- */
static uint64_t sim_now_ns;
static bool inject_signal_eintr;
static int msleep_calls;
static uint64_t mach_absolute_time(void) { return sim_now_ns; }
static void nanoseconds_to_absolutetime(uint64_t ns, uint64_t *t) { *t = ns; }
static void absolutetime_to_nanoseconds(uint64_t t, uint64_t *ns) { *ns = t; }

static struct annibale_qtee_nfc_result mock_qtee_res;
static unsigned qtee_calls;
enum annibale_qtee_nfc_owner annibale_qtee_nfc_secure_check(struct annibale_qtee_nfc_result *out) {
    qtee_calls++;
    if (out) *out = mock_qtee_res;
    return mock_qtee_res.owner;
}

#define BUS_VA  0x10000000ul
#define IRQ_VA  0x20000000ul
#define GCC_VA  0x30000000ul

static vm_offset_t ml_io_map(vm_offset_t p, vm_size_t s) {
    if (p == 0x0f120000ul) { assert(s == 0x4000ul); return BUS_VA; }
    if (p == 0x0f14b000ul) { assert(s == 0x1000ul); return IRQ_VA; }
    if (p == 0x00118000ul) { assert(s == 0x1000ul); return GCC_VA; }
    abort(); /* GPIO74 or any other address MUST NEVER be mapped! */
}

static uint32_t tlmm_cfg[5], tlmm_io[5]; /* idx 0=32, 1=33, 2=34, 3=35, 4=75 */
static uint32_t gcc_se0_cbcr = 0x80000000u;
static int cbcr_drop_at_sample = -1, cbcr_reads;
static unsigned mmio_reads, mmio_writes;
static bool ven_readback_fault;
static uint32_t ven_log[8], ven_log_n;
static uint64_t ven_delay_ms_log[8];

/* Bit-level I2C slave simulator for SN220U (7-bit 0x28: W=0x50, R=0x51) */
enum { I2C_IDLE, I2C_ADDR, I2C_TX, I2C_RX };
static struct {
    bool prev_sda, prev_scl;
    bool slave_sda_low;
    int phase;
    int next_phase;
    uint8_t shift;
    int bit_idx;
    bool in_ack;
    bool master_nacked;
    int addr_nack_countdown;
    int fail_tx_byte_idx; /* -1 = never */
    int fail_rx_stage2_after_hdr;
    bool drop_irq_after_hdr;
    int irq_prewait_ticks;
    uint8_t tx_buf[300];
    size_t tx_len;
    uint8_t tx_history[32][64];
    size_t tx_hist_lens[32];
    size_t tx_hist_count;
    uint8_t rx_q[32][260];
    size_t rx_q_lens[32];
    size_t rx_q_head, rx_q_tail;
    size_t rx_cur_off;
    bool rx_stage2_pending;
} i2c;

static void sn_queue_rx(const uint8_t *pkt, size_t len) {
    assert(i2c.rx_q_tail < 32 && len <= 260);
    memcpy(i2c.rx_q[i2c.rx_q_tail], pkt, len);
    i2c.rx_q_lens[i2c.rx_q_tail] = len;
    i2c.rx_q_tail++;
}
static void sn_clear_queues(void) {
    i2c.tx_hist_count = 0; i2c.rx_q_head = 0; i2c.rx_q_tail = 0;
    i2c.rx_cur_off = 0; i2c.rx_stage2_pending = false;
    i2c.addr_nack_countdown = 0; i2c.fail_tx_byte_idx = -1;
    i2c.fail_rx_stage2_after_hdr = 0; i2c.drop_irq_after_hdr = false;
    i2c.irq_prewait_ticks = 0;
}
static bool sn_has_rx(void) { return i2c.rx_q_head < i2c.rx_q_tail; }

/* Configurable NCI responder hook called on every complete I2C write to 0x50 */
static void (*sn_on_tx_hook)(const uint8_t *pkt, size_t len);

static bool pin_ap_enabled(int idx) {
    return ((tlmm_cfg[idx] & (1u << 11)) == 0) || ((tlmm_cfg[idx] & (1u << 12)) != 0);
}
static bool pin_drives_low(int idx) {
    bool oe = (tlmm_cfg[idx] & (1u << 9)) != 0;
    bool out = (tlmm_io[idx] & (1u << 1)) != 0;
    if (idx <= 1 && oe) assert(!out); /* SDA/SCL MUST NEVER drive push-pull high! */
    return pin_ap_enabled(idx) && oe && !out;
}
static bool pin_pulls_high(int idx) {
    return pin_ap_enabled(idx) && (tlmm_cfg[idx] & 0x3u) == 3u;
}
static bool bus_sda(void) { return pin_pulls_high(0) && !pin_drives_low(0) && !i2c.slave_sda_low; }
static bool bus_scl(void) { return pin_pulls_high(1) && !pin_drives_low(1); }

static void i2c_step(void) {
    bool sda = bus_sda(), scl = bus_scl();
    bool prev_sda = i2c.prev_sda, prev_scl = i2c.prev_scl;
    i2c.prev_sda = sda; i2c.prev_scl = scl;

    if (prev_scl && scl && prev_sda && !sda) { /* START */
        i2c.phase = I2C_ADDR; i2c.next_phase = I2C_IDLE;
        i2c.bit_idx = 0; i2c.shift = 0; i2c.in_ack = false; i2c.master_nacked = false;
        i2c.slave_sda_low = false; i2c.tx_len = 0;
        return;
    }
    if (prev_scl && scl && !prev_sda && sda) { /* STOP */
        if (i2c.phase == I2C_TX && i2c.tx_len > 0) {
            if (i2c.tx_hist_count < 32) {
                size_t c = i2c.tx_len < 64 ? i2c.tx_len : 64;
                memcpy(i2c.tx_history[i2c.tx_hist_count], i2c.tx_buf, c);
                i2c.tx_hist_lens[i2c.tx_hist_count] = i2c.tx_len;
                i2c.tx_hist_count++;
            }
            if (sn_on_tx_hook) sn_on_tx_hook(i2c.tx_buf, i2c.tx_len);
        }
        if (i2c.phase == I2C_RX && sn_has_rx()) {
            size_t total = i2c.rx_q_lens[i2c.rx_q_head];
            if (i2c.rx_cur_off >= total) {
                i2c.rx_q_head++; i2c.rx_cur_off = 0; i2c.rx_stage2_pending = false;
            } else if (i2c.rx_cur_off == 3u) {
                i2c.rx_stage2_pending = true;
            }
        }
        i2c.phase = I2C_IDLE; i2c.next_phase = I2C_IDLE; i2c.slave_sda_low = false;
        return;
    }
    if (!prev_scl && scl) { /* SCL rising edge */
        if (i2c.phase == I2C_ADDR || i2c.phase == I2C_TX) {
            if (!i2c.in_ack) {
                i2c.shift = (uint8_t)((i2c.shift << 1) | (sda ? 1u : 0u));
                if (++i2c.bit_idx == 8) i2c.in_ack = true;
            }
        } else if (i2c.phase == I2C_RX) {
            if (!i2c.in_ack) {
                if (++i2c.bit_idx == 8) i2c.in_ack = true;
            } else {
                i2c.master_nacked = sda;
                i2c.rx_cur_off++;
            }
        }
    } else if (prev_scl && !scl) { /* SCL falling edge: slave updates SDA */
        i2c.slave_sda_low = false;
        if (i2c.phase == I2C_ADDR) {
            if (i2c.in_ack && i2c.bit_idx == 8) {
                bool ack = false;
                i2c.next_phase = I2C_IDLE;
                if (i2c.shift == 0x50u) {
                    if (i2c.addr_nack_countdown > 0) { i2c.addr_nack_countdown--; ack = false; }
                    else { ack = true; i2c.next_phase = I2C_TX; }
                } else if (i2c.shift == 0x51u) {
                    if (i2c.rx_stage2_pending && i2c.fail_rx_stage2_after_hdr) {
                        i2c.fail_rx_stage2_after_hdr = 0; ack = false;
                    } else if (sn_has_rx()) {
                        ack = true; i2c.next_phase = I2C_RX;
                    }
                }
                i2c.slave_sda_low = ack;
                i2c.bit_idx = 9;
            } else if (i2c.bit_idx == 9) {
                i2c.phase = i2c.next_phase;
                i2c.in_ack = false; i2c.bit_idx = 0; i2c.shift = 0;
                if (i2c.phase == I2C_RX && sn_has_rx() && i2c.rx_cur_off < i2c.rx_q_lens[i2c.rx_q_head]) {
                    uint8_t byte = i2c.rx_q[i2c.rx_q_head][i2c.rx_cur_off];
                    i2c.slave_sda_low = ((byte & 0x80u) == 0);
                }
            }
        } else if (i2c.phase == I2C_TX) {
            if (i2c.in_ack && i2c.bit_idx == 8) {
                bool ack = true;
                if (i2c.fail_tx_byte_idx >= 0 && (int)i2c.tx_len == i2c.fail_tx_byte_idx) {
                    ack = false; i2c.fail_tx_byte_idx = -1;
                } else if (i2c.tx_len < sizeof(i2c.tx_buf)) {
                    i2c.tx_buf[i2c.tx_len++] = i2c.shift;
                }
                i2c.slave_sda_low = ack;
                i2c.bit_idx = 9;
            } else if (i2c.bit_idx == 9) {
                i2c.in_ack = false; i2c.bit_idx = 0; i2c.shift = 0;
            }
        } else if (i2c.phase == I2C_RX) {
            if (i2c.in_ack && i2c.bit_idx == 8) {
                /* 8th bit just finished: release SDA so master drives ACK/NACK */
                i2c.slave_sda_low = false;
                i2c.bit_idx = 9;
            } else if (i2c.bit_idx == 9) {
                /* Master ACK/NACK clock finished: drive bit 7 of next byte if ACKed */
                i2c.in_ack = false; i2c.bit_idx = 0;
                if (!i2c.master_nacked && sn_has_rx() && i2c.rx_cur_off < i2c.rx_q_lens[i2c.rx_q_head]) {
                    uint8_t byte = i2c.rx_q[i2c.rx_q_head][i2c.rx_cur_off];
                    i2c.slave_sda_low = ((byte & 0x80u) == 0);
                }
            } else if (!i2c.in_ack && sn_has_rx() && i2c.rx_cur_off < i2c.rx_q_lens[i2c.rx_q_head]) {
                uint8_t byte = i2c.rx_q[i2c.rx_q_head][i2c.rx_cur_off];
                bool bit = ((byte >> (7 - i2c.bit_idx)) & 1u) != 0;
                i2c.slave_sda_low = !bit;
            }
        }
    }
}

static uint32_t mock_mmio_rd(vm_offset_t a) {
    mmio_reads++;
    if (a == GCC_VA + 4u) {
        cbcr_reads++;
        if (cbcr_drop_at_sample >= 0 && cbcr_reads >= cbcr_drop_at_sample) return 0x00000001u;
        return gcc_se0_cbcr;
    }
    if (a == IRQ_VA) return tlmm_cfg[4];
    if (a == IRQ_VA + 4u) {
        bool irq = i2c.irq_prewait_ticks > 0 || (sn_has_rx() && !(i2c.drop_irq_after_hdr && i2c.rx_stage2_pending));
        return irq ? 1u : 0u;
    }
    assert(a >= BUS_VA && a < BUS_VA + 0x4000u);
    uint32_t idx = (uint32_t)((a - BUS_VA) / 0x1000u);
    uint32_t off = (uint32_t)((a - BUS_VA) & 0xfffu);
    assert(idx < 4u && (off == 0 || off == 4u));
    if (off == 0) return tlmm_cfg[idx];
    if (idx == 0) return (tlmm_io[0] & ~1u) | (bus_sda() ? 1u : 0u);
    if (idx == 1) return (tlmm_io[1] & ~1u) | (bus_scl() ? 1u : 0u);
    if (idx == 2) {
        uint32_t in_bit = (pin_ap_enabled(2) && (tlmm_cfg[2] & (1u << 9))) ? ((tlmm_io[2] >> 1) & 1u) : 0u;
        if (ven_readback_fault) in_bit ^= 1u;
        return (tlmm_io[2] & ~1u) | in_bit;
    }
    return tlmm_io[idx];
}

static void mock_mmio_wr(vm_offset_t a, uint32_t v) {
    mmio_writes++;
    /* STRICT SAFETY: NEVER write GCC, GPIO35 (idx 3), GPIO75 (IRQ_VA), or GPIO74! */
    assert(a >= BUS_VA && a < BUS_VA + 0x3000u);
    uint32_t idx = (uint32_t)((a - BUS_VA) / 0x1000u);
    uint32_t off = (uint32_t)((a - BUS_VA) & 0xfffu);
    assert(idx < 3u && (off == 0 || off == 4u));
    if (off == 0) {
        /* RO bit 11 (EGPIO_PRESENT) and bits [31:14] must remain unchanged. */
        assert((v & ~0x33ffu) == (tlmm_cfg[idx] & ~0x33ffu));
        tlmm_cfg[idx] = v;
        if (idx == 2 && (v & (1u << 9)) && ven_log_n < 8) {
            assert(pin_ap_enabled(2)); /* EGPIO_ENABLE must be 1 when driving VEN! */
            ven_log[ven_log_n] = (tlmm_io[2] >> 1) & 1u;
            ven_delay_ms_log[ven_log_n] = 0;
            ven_log_n++;
        }
    } else {
        tlmm_io[idx] = v;
    }
    if (idx <= 1) i2c_step();
}

static void delay_for_interval(uint32_t n, uint64_t unit) {
    sim_now_ns += (uint64_t)n * unit;
    if (unit == NSEC_PER_MSEC && ven_log_n > 0 && ven_log_n <= 8 && ven_delay_ms_log[ven_log_n - 1] == 0) {
        ven_delay_ms_log[ven_log_n - 1] = n;
    }
    if (unit == NSEC_PER_MSEC && i2c.irq_prewait_ticks > 0) i2c.irq_prewait_ticks--;
}

static void (*msleep_on_sleep_hook)(void);
static int msleep(void *chan, int *mtx, int pri, const char *wmsg, struct timespec *ts) {
    (void)chan; (void)wmsg;
    assert(lock_held);
    msleep_calls++;
    lck_mtx_unlock(mtx);
    if (msleep_on_sleep_hook) {
        void (*fn)(void) = msleep_on_sleep_hook;
        msleep_on_sleep_hook = NULL;
        fn();
    }
    if ((pri & PCATCH) && inject_signal_eintr) {
        inject_signal_eintr = false;
        lck_mtx_lock(mtx);
        return EINTR;
    }
    if (ts) sim_now_ns += (uint64_t)ts->tv_sec * 1000000000ull + (uint64_t)ts->tv_nsec;
    lck_mtx_lock(mtx);
    return EWOULDBLOCK;
}
"""

NFC_HARNESS_TAIL = r"""
void host_set_worker_stop(void) { nfc_worker_stop = true; }
static void host_sim_stop_during_read(void) {
    /* Simulate annibale_nfc_stop() running while a userland nfc_read() is parked in msleep. */
    nfc_stopping = true;
    nfc_in_stop_preserve = true;
    nfc_info.generation++;
}

static int call_ioctl(u_long cmd, void *data) { return nfc_ioctl(0, cmd, (caddr_t)data, 0, NULL); }
static int call_write(const uint8_t *buf, size_t len) {
    uint8_t copy[300];
    if (len > 0) memcpy(copy, buf, len);
    struct uio u = { .buf = copy, .len = len, .pos = 0 };
    uio_read_dir = false;
    return nfc_write(0, &u, 0);
}
static int call_read(uint8_t *buf, size_t cap, size_t *got, int ioflag) {
    struct uio u = { .buf = buf, .len = cap, .pos = 0 };
    uio_read_dir = true;
    int e = nfc_read(0, &u, ioflag);
    if (got) *got = u.pos;
    return e;
}

static bool responder_inject_a4, responder_inject_dl;
static void sn220u_ce_responder(const uint8_t *pkt, size_t len) {
    if (len == 4 && pkt[0] == 0x20 && pkt[1] == 0x00) {
        assert(pkt[3] == 0x00); /* NEVER reset config (0x01)! */
        if (responder_inject_dl) {
            static const uint8_t dl[] = { 0x00, 0x04, 0x02, 0x00, 0x00 };
            sn_queue_rx(dl, sizeof(dl));
            return;
        }
        static const uint8_t rsp[] = { 0x40, 0x00, 0x01, 0x00 };
        sn_queue_rx(rsp, sizeof(rsp));
        if (responder_inject_a4) {
            static const uint8_t a4[] = { 0x60, 0x00, 0x02, 0xa4, 0x00 };
            sn_queue_rx(a4, sizeof(a4));
        } else {
            static const uint8_t ntf[] = { 0x60, 0x00, 0x09, 0x02, 0x00, 0x20, 0x02, 0x04, 0x01, 0x02, 0x03, 0x04 };
            sn_queue_rx(ntf, sizeof(ntf));
        }
        return;
    }
    if (len == 5 && pkt[0] == 0x20 && pkt[1] == 0x01 && pkt[3] == 0x00 && pkt[4] == 0x00) {
        static const uint8_t rsp[] = { 0x40, 0x01, 0x05, 0x00, 0x03, 0x1e, 0x03, 0x00 };
        sn_queue_rx(rsp, sizeof(rsp));
        return;
    }
    if (len == 3 && pkt[0] == 0x21 && pkt[1] == 0x02) {
        static const uint8_t rsp[] = { 0x41, 0x02, 0x01, 0x00 };
        static const uint8_t ntf1[] = { 0x61, 0x02, 0x07, 0x01, 0x01, 0x00, 0x03, 0xc0, 0x3b, 0x00 };
        static const uint8_t ntf2[] = { 0x61, 0x02, 0x06, 0x00, 0x01, 0x12, 0x02, 0xc0, 0x3b };
        sn_queue_rx(rsp, sizeof(rsp));
        sn_queue_rx(ntf1, sizeof(ntf1));
        sn_queue_rx(ntf2, sizeof(ntf2));
        return;
    }
    if (len == 3 && pkt[0] == 0x22 && pkt[1] == 0x00) {
        static const uint8_t rsp[] = { 0x42, 0x00, 0x02, 0x00, 0x03 };
        static const uint8_t hci[] = { 0x62, 0x00, 0x05, 0x01, 0x00, 0x01, 0x00, 0x00 }; /* skip 0x01 */
        static const uint8_t t4t[] = { 0x62, 0x00, 0x05, 0x10, 0x00, 0x01, 0x05, 0x00 }; /* skip 0x10 */
        static const uint8_t ese[] = { 0x62, 0x00, 0x05, 0xc0, 0x01, 0x01, 0x00, 0x00 }; /* pick 0xC0 */
        sn_queue_rx(rsp, sizeof(rsp));
        sn_queue_rx(hci, sizeof(hci));
        sn_queue_rx(t4t, sizeof(t4t));
        sn_queue_rx(ese, sizeof(ese));
        return;
    }
    if (len == 5 && pkt[0] == 0x22 && pkt[1] == 0x01 && pkt[3] == 0xc0 && pkt[4] == 0x01) {
        static const uint8_t rsp[] = { 0x42, 0x01, 0x01, 0x00 };
        static const uint8_t req[] = { 0x61, 0x0a, 0x11, 0x03,
            0x00, 0x03, 0xc0, 0x80, 0x04,
            0x00, 0x03, 0xc0, 0x81, 0x04,
            0x00, 0x03, 0xc0, 0x82, 0x03 };
        static const uint8_t ntf[] = { 0x62, 0x01, 0x01, 0x00 };
        sn_queue_rx(rsp, sizeof(rsp));
        sn_queue_rx(req, sizeof(req));
        sn_queue_rx(ntf, sizeof(ntf));
        return;
    }
    if (pkt[0] == 0x21 && pkt[1] == 0x01) {
        /* Enforce SN220U strict NCI 2.0 routing precedence: AID(2) >= PROTO(1) >= TECH(0) descending. */
        uint8_t status = 0x00;
        if (len < 5) {
            status = 0x03;
        } else {
            uint8_t prev_rank = 0xff;
            size_t off = 5;
            for (uint8_t i = 0; i < pkt[4]; i++) {
                if (off + 2 > len || off + 2 + pkt[off + 1] > len) { status = 0x03; break; }
                uint8_t base = pkt[off] & 0x0fu;
                uint8_t rank = (base == 0x02u) ? 3u : (base == 0x01u) ? 2u : (base == 0x00u) ? 1u : 0u;
                if (rank > prev_rank) { status = 0x03; break; }
                prev_rank = rank;
                off += 2u + pkt[off + 1];
            }
            if (off != len) status = 0x03;
        }
        uint8_t rsp[4] = { 0x41, 0x01, 0x01, status };
        sn_queue_rx(rsp, sizeof(rsp));
        return;
    }
    if (pkt[0] == 0x21 && pkt[1] == 0x03) {
        static const uint8_t rsp[] = { 0x41, 0x03, 0x01, 0x00 };
        sn_queue_rx(rsp, sizeof(rsp));
        return;
    }
    if (pkt[0] == 0x21 && pkt[1] == 0x06) {
        static const uint8_t rsp[] = { 0x41, 0x06, 0x01, 0x00 };
        sn_queue_rx(rsp, sizeof(rsp));
        return;
    }
    if (len == 4 && pkt[0] == 0x20 && pkt[1] == 0x09) {
        static const uint8_t rsp[] = { 0x40, 0x09, 0x01, 0x00 };
        sn_queue_rx(rsp, sizeof(rsp));
        return;
    }
}

int main(void)
{
    struct annibale_nfc_info info;
    struct annibale_nfc_ce_cfg ce_cfg;
    uint8_t rx[300];
    size_t got = 0;

    /* Exact K90 Round 1 cold pin state: 0x801 (EGPIO_PRESENT=1, EGPIO_ENABLE=0, PULL_DOWN=1) on 32-35, 0x1 on 75 */
    tlmm_cfg[0] = 0x00000801u; tlmm_cfg[1] = 0x00000801u; tlmm_cfg[2] = 0x00000801u;
    tlmm_cfg[3] = 0x00000801u; tlmm_cfg[4] = 0x00000001u;
    tlmm_io[0] = 0u; tlmm_io[1] = 0u; tlmm_io[2] = 0u; tlmm_io[3] = 0u; tlmm_io[4] = 0u;
    i2c.prev_sda = false; i2c.prev_scl = false;

    /* 1. Boot-arg opt-in (default 0) and devfs_make_node failure revokes major */
    boot_arg_nfc = -1; annibale_nfc_init(); assert(dev_nodes == 0);
    boot_arg_nfc = 0;  annibale_nfc_init(); assert(dev_nodes == 0);
    boot_arg_nfc = 1; make_node_fail = true; annibale_nfc_init(); assert(dev_nodes == 0 && removed_majors == 1);
    make_node_fail = false; annibale_nfc_init();
    assert(dev_nodes == 1 && dev_mode == 0600 && dev_uid == UID_ROOT && dev_gid == GID_WHEEL);

    /* 2. Exclusive open + strictly read-only GET_INFO cache */
    assert(nfc_open(0, 0, 0, NULL) == 0);
    assert(nfc_open(0, 0, 0, NULL) == EBUSY);
    assert(call_ioctl(ANNIBALE_NFC_IOC_GET_INFO, &info) == 0);
    assert(info.version == 1 && info.owner == ANNIBALE_NFC_OWNER_UNKNOWN && info.state == ANNIBALE_NFC_STATE_OFF);
    assert(info.timeout_ms == 2000 && mmio_reads == 0 && mmio_writes == 0 && qtee_calls == 0);

    /* 3. Gate blocks RESET/write/read before N0 check */
    assert(call_ioctl(ANNIBALE_NFC_IOC_RESET, NULL) == EACCES && mmio_writes == 0);
    uint8_t dummy_cmd[4] = { 0x20, 0x00, 0x01, 0x00 };
    assert(call_write(dummy_cmd, sizeof(dummy_cmd)) == EACCES && mmio_writes == 0);
    assert(call_read(rx, 258, &got, 0) == EACCES && mmio_writes == 0);
    assert(call_read(rx, 257, &got, 0) == EMSGSIZE);

    /* 4. N0 CHECK_OWNER: strictly zero MMIO writes; tests pin FUNC conflict, SE0 clock, SECURE, UNKNOWN, AP (res=10) */
    mock_qtee_res = (struct annibale_qtee_nfc_result){ ANNIBALE_QTEE_NFC_AP, 0, 0, 10, 0, 0xffffffffu };
    tlmm_cfg[0] = 0x00000809u; /* FUNC=2 conflict on GPIO32 */
    assert(call_ioctl(ANNIBALE_NFC_IOC_CHECK_OWNER, &info) == 0);
    assert(mmio_writes == 0 && info.egpio_blocked_mask == 1u && info.state == ANNIBALE_NFC_STATE_OFF);
    assert(call_ioctl(ANNIBALE_NFC_IOC_RESET, NULL) == EBUSY && mmio_writes == 0);
    tlmm_cfg[0] = 0x00000801u;

    cbcr_drop_at_sample = 50; cbcr_reads = 0;
    assert(call_ioctl(ANNIBALE_NFC_IOC_CHECK_OWNER, &info) == 0);
    assert(mmio_writes == 0 && info.se0_clk_seen_on == 1u && info.state == ANNIBALE_NFC_STATE_OFF);
    assert(call_ioctl(ANNIBALE_NFC_IOC_RESET, NULL) == EBUSY && mmio_writes == 0);
    cbcr_drop_at_sample = -1;

    mock_qtee_res = (struct annibale_qtee_nfc_result){ ANNIBALE_QTEE_NFC_SECURE, 0, 0, 0, 1, 1 };
    assert(call_ioctl(ANNIBALE_NFC_IOC_CHECK_OWNER, &info) == 0);
    assert(mmio_writes == 0 && info.owner == ANNIBALE_NFC_OWNER_SECURE && call_ioctl(ANNIBALE_NFC_IOC_RESET, NULL) == EBUSY);

    /* Clean AP N0 pass with K90 Round 1 readings (cfg=0x801, invoke_res=10, se0_cbcr=0x88004000) */
    mock_qtee_res = (struct annibale_qtee_nfc_result){ ANNIBALE_QTEE_NFC_AP, 0, 0, 10, 0, 0xffffffffu };
    assert(call_ioctl(ANNIBALE_NFC_IOC_CHECK_OWNER, &info) == 0);
    assert(mmio_writes == 0 && info.owner == ANNIBALE_NFC_OWNER_AP && info.state == ANNIBALE_NFC_STATE_OWNED);
    assert(info.egpio_blocked_mask == 0 && info.se0_clk_seen_on == 0 && info.gpio_cfg[0] == 0x00000801u);

    /* Subsequent failed CHECK_OWNER clears stale AP ownership */
    mock_qtee_res = (struct annibale_qtee_nfc_result){ ANNIBALE_QTEE_NFC_UNKNOWN, 0, 12, -1, 0, 0xffffffffu };
    assert(call_ioctl(ANNIBALE_NFC_IOC_CHECK_OWNER, &info) == 0);
    assert(info.owner == ANNIBALE_NFC_OWNER_UNKNOWN && info.state == ANNIBALE_NFC_STATE_OFF && info.qtee_open_res == 12);
    assert(call_ioctl(ANNIBALE_NFC_IOC_RESET, NULL) == EACCES && mmio_writes == 0);

    /* Restore clean AP ownership */
    mock_qtee_res = (struct annibale_qtee_nfc_result){ ANNIBALE_QTEE_NFC_AP, 0, 0, 0, 1, 0 };
    assert(call_ioctl(ANNIBALE_NFC_IOC_CHECK_OWNER, &info) == 0 && info.owner == ANNIBALE_NFC_OWNER_AP);

    /* 5. SET_TIMEOUT bounds */
    uint32_t to = 0; assert(call_ioctl(ANNIBALE_NFC_IOC_SET_TIMEOUT, &to) == EINVAL);
    to = 5001; assert(call_ioctl(ANNIBALE_NFC_IOC_SET_TIMEOUT, &to) == EINVAL);
    to = 500;  assert(call_ioctl(ANNIBALE_NFC_IOC_SET_TIMEOUT, &to) == 0);

    /* 6. VEN RESET: high(10ms) -> low(20ms) -> high(10ms) + readback + drain spontaneous 60 00 */
    sn_clear_queues();
    static const uint8_t spont_reset[] = { 0x60, 0x00, 0x02, 0x01, 0x00 };
    sn_queue_rx(spont_reset, sizeof(spont_reset));
    ven_log_n = 0;
    assert(call_ioctl(ANNIBALE_NFC_IOC_RESET, NULL) == 0);
    assert(ven_log_n == 3 && ven_log[0] == 1 && ven_log[1] == 0 && ven_log[2] == 1);
    assert(ven_delay_ms_log[0] == 10 && ven_delay_ms_log[1] == 20 && ven_delay_ms_log[2] == 10);
    assert(!nfc_busy_now && !sn_has_rx() && tlmm_cfg[0] == 0x00003803u && tlmm_cfg[1] == 0x00003803u);
    assert(tlmm_cfg[3] == 0x00000801u && tlmm_cfg[4] == 0x00000001u); /* GPIO35 & GPIO75 untouched! */

    /* VEN readback mismatch fails closed */
    ven_readback_fault = true;
    assert(call_ioctl(ANNIBALE_NFC_IOC_RESET, NULL) == EIO);
    assert(call_ioctl(ANNIBALE_NFC_IOC_GET_INFO, &info) == 0 && info.state == ANNIBALE_NFC_STATE_FAULT && !nfc_busy_now);
    ven_readback_fault = false;
    assert(call_ioctl(ANNIBALE_NFC_IOC_RESET, NULL) == 0);

    /* 7. Open-drain I2C write: validation, CORE_RESET(0x01) guard, IRQ pre-wait, NACK retries, pin save/restore */
    uint8_t bad_pkt[4] = { 0x20, 0x00, 0x02, 0x00 };
    assert(call_write(bad_pkt, 2) == EINVAL && call_write(bad_pkt, 4) == EINVAL);
    uint8_t reset_wipe[4] = { 0x20, 0x00, 0x01, 0x01 };
    uint8_t reset_wipe2[4] = { 0x20, 0x00, 0x01, 0x02 };
    uint8_t reset_wipe_pbf[4] = { 0x30, 0x00, 0x01, 0x01 };
    unsigned writes_pre_guard = mmio_writes;
    assert(call_write(reset_wipe, 4) == EPERM);
    assert(call_write(reset_wipe2, 4) == EPERM);
    assert(call_write(reset_wipe_pbf, 4) == EPERM);
    assert(mmio_writes == writes_pre_guard); /* zero bus touches! */
    sn_clear_queues();
    i2c.irq_prewait_ticks = 2;
    i2c.addr_nack_countdown = 3;
    assert(call_write(dummy_cmd, sizeof(dummy_cmd)) == 0);
    assert(i2c.tx_hist_count == 1 && i2c.tx_hist_lens[0] == 4 && !memcmp(i2c.tx_history[0], dummy_cmd, 4));
    assert(call_ioctl(ANNIBALE_NFC_IOC_GET_INFO, &info) == 0 && info.i2c_nack_retries == 3 && info.tx_packets == 1);
    assert(!nfc_busy_now && tlmm_cfg[0] == 0x00003803u && tlmm_cfg[1] == 0x00003803u);

    /* 8. Raw read: nonblock EAGAIN, timeout ETIMEDOUT, signal EINTR (none desync), 2-stage NCI read */
    assert(call_read(rx, 258, &got, IO_NDELAY) == EAGAIN);
    assert(call_read(rx, 258, &got, 0) == ETIMEDOUT);
    inject_signal_eintr = true;
    assert(call_read(rx, 258, &got, 0) == EINTR);
    assert(call_ioctl(ANNIBALE_NFC_IOC_GET_INFO, &info) == 0 && info.state == ANNIBALE_NFC_STATE_READY && info.timeouts == 1);

    /* 2-stage NCI read: IRQ drops after 3B header, Stage 2 reads payload without waiting for 2nd IRQ! */
    static const uint8_t pkt8[] = { 0x40, 0x01, 0x05, 0x00, 0xaa, 0xbb, 0xcc, 0xdd };
    sn_queue_rx(pkt8, sizeof(pkt8));
    i2c.drop_irq_after_hdr = true;
    assert(call_read(rx, 258, &got, 0) == 0 && got == 8 && !memcmp(rx, pkt8, 8) && !nfc_busy_now);
    i2c.drop_irq_after_hdr = false;

    /* Stage 2 short read -> DESYNCED + short_io++ */
    sn_queue_rx(pkt8, sizeof(pkt8));
    i2c.fail_rx_stage2_after_hdr = 1;
    assert(call_read(rx, 258, &got, 0) == EIO);
    assert(call_ioctl(ANNIBALE_NFC_IOC_GET_INFO, &info) == 0 && info.state == ANNIBALE_NFC_STATE_DESYNCED && info.short_io == 1);
    assert(call_write(dummy_cmd, sizeof(dummy_cmd)) == EIO); /* blocked until RESET */

    /* Payload NACK on write -> NO retry, DESYNCED + short_io++ */
    sn_clear_queues();
    assert(call_ioctl(ANNIBALE_NFC_IOC_RESET, NULL) == 0);
    i2c.fail_tx_byte_idx = 2;
    assert(call_write(dummy_cmd, sizeof(dummy_cmd)) == EIO);
    assert(call_ioctl(ANNIBALE_NFC_IOC_GET_INFO, &info) == 0 && info.state == ANNIBALE_NFC_STATE_DESYNCED && info.short_io == 2);

    /* 9. Silent-CE engine: 0xA4 abort, download-mode abort, full happy path */
    sn_on_tx_hook = sn220u_ce_responder;
    memset(&ce_cfg, 0, sizeof(ce_cfg));
    responder_inject_a4 = true; sn_clear_queues();
    assert(call_ioctl(ANNIBALE_NFC_IOC_CE_START, &ce_cfg) == EIO);
    assert(call_ioctl(ANNIBALE_NFC_IOC_GET_INFO, &info) == 0 && info.ce_clock_lost_count == 1 && info.state == ANNIBALE_NFC_STATE_FAULT);
    responder_inject_a4 = false;

    responder_inject_dl = true; sn_clear_queues();
    assert(call_ioctl(ANNIBALE_NFC_IOC_CE_START, &ce_cfg) == EPROTO);
    assert(call_ioctl(ANNIBALE_NFC_IOC_GET_INFO, &info) == 0 && info.state == ANNIBALE_NFC_STATE_FAULT);
    responder_inject_dl = false;

    /* Full silent-CE start */
    sn_clear_queues();
    memset(&ce_cfg, 0, sizeof(ce_cfg));
    panel_off_state = false;
    assert(call_ioctl(ANNIBALE_NFC_IOC_CE_START, &ce_cfg) == 0);
    assert(ce_cfg.ese_id == 0xc0u && ce_cfg.power_state == 0x3bu && worker_starts == 1);
    /* Verify exact wire packets for all 8 steps (NCI 2.0 AID -> PROTO -> TECH precedence!) */
    static const uint8_t want_route[] = {
        0x21, 0x01, 0x1a, 0x00, 0x05,
        0x12, 0x02, 0xc0, 0x3b,
        0x01, 0x03, 0xc0, 0x3b, 0x04,
        0x00, 0x03, 0xc0, 0x3b, 0x00,
        0x00, 0x03, 0xc0, 0x3b, 0x01,
        0x00, 0x03, 0xc0, 0x3b, 0x02
    };
    static const uint8_t want_disc[] = { 0x21, 0x03, 0x07, 0x03, 0x80, 0x01, 0x81, 0x01, 0x82, 0x01 };
    static const uint8_t want_pwr_on[] = { 0x20, 0x09, 0x01, 0x00 };
    assert(i2c.tx_hist_count == 8);
    assert(i2c.tx_hist_lens[5] == sizeof(want_route) && !memcmp(i2c.tx_history[5], want_route, sizeof(want_route)));
    assert(i2c.tx_hist_lens[6] == sizeof(want_disc) && !memcmp(i2c.tx_history[6], want_disc, sizeof(want_disc)));
    assert(i2c.tx_hist_lens[7] == sizeof(want_pwr_on) && !memcmp(i2c.tx_history[7], want_pwr_on, sizeof(want_pwr_on)));
    assert(call_ioctl(ANNIBALE_NFC_IOC_GET_INFO, &info) == 0);
    assert(info.state == ANNIBALE_NFC_STATE_CE_ACTIVE && info.ce_ese_id == 0xc0u && info.ce_screen_state == 0u);
    assert(info.ce_power_updates == 1 && info.ce_nfcee_count == 3 && info.ce_routing_entries == 5 && !nfc_busy_now);

    /* 10. Panel hook while user open (paused) vs after close (CE stays alive, async worker updates) */
    size_t tx_before = i2c.tx_hist_count;
    annibale_nfc_panel(false);
    assert(i2c.tx_hist_count == tx_before); /* NEVER I2C inside panel callback! */
    lck_mtx_lock(&nfc_lock); nfc_worker_service_once_locked(); lck_mtx_unlock(&nfc_lock);
    assert(i2c.tx_hist_count == tx_before); /* worker paused while user fd open! */

    /* close() keeps CE_ACTIVE alive and wakes worker */
    assert(nfc_close(0, 0, 0, NULL) == 0);
    lck_mtx_lock(&nfc_lock); nfc_worker_service_once_locked(); lck_mtx_unlock(&nfc_lock);
    static const uint8_t want_pwr_off[] = { 0x20, 0x09, 0x01, 0x03 };
    assert(i2c.tx_hist_count == tx_before + 1 && !memcmp(i2c.tx_history[tx_before], want_pwr_off, 4));
    assert(nfc_info.ce_screen_state == 3u && nfc_info.ce_power_updates == 2 && !nfc_busy_now);

    /* Wake panel + drain pending 61 09 RF_NFCEE_ACTION_NTF */
    static const uint8_t act_ntf[] = { 0x61, 0x09, 0x04, 0xc0, 0x00, 0x01, 0x00 };
    sn_queue_rx(act_ntf, sizeof(act_ntf));
    annibale_nfc_panel(true);
    lck_mtx_lock(&nfc_lock); nfc_worker_service_once_locked(); lck_mtx_unlock(&nfc_lock);
    assert(nfc_info.ce_screen_state == 0u && nfc_info.ce_power_updates == 3 && !sn_has_rx() && !nfc_busy_now);

    /* 10b. Worker thread assert_wait + clear_wait lost-wakeup prevention test */
    panel_inject_cb = annibale_nfc_panel;
    inject_panel_in_assert_wait = true;
    stop_worker_on_block = true;
    worker_assert_waits = 0; worker_clear_waits = 0; worker_blocks = 0;
    nfc_worker_stop = false;
    nfc_worker_thread(NULL, 0);
    /* First assert_wait injected panel(false) -> clear_wait caught it, sent 20 09 01 03, then blocked once */
    assert(worker_clear_waits == 1 && worker_blocks == 1 && nfc_info.ce_screen_state == 3u && nfc_info.ce_power_updates == 4);
    nfc_worker_stop = false; stop_worker_on_block = false;

    /* CE_STOP -> 21 06 01 00 -> READY, then re-enable CE for stop test */
    assert(nfc_open(0, 0, 0, NULL) == 0);
    assert(call_ioctl(ANNIBALE_NFC_IOC_CE_STOP, NULL) == 0);
    assert(call_ioctl(ANNIBALE_NFC_IOC_GET_INFO, &info) == 0 && info.state == ANNIBALE_NFC_STATE_READY);

    /* 10c. Shutdown race: blocked userland nfc_read() aborts on generation bump even if nfc_in_stop_preserve==true */
    sn_clear_queues();
    msleep_on_sleep_hook = host_sim_stop_during_read;
    assert(call_read(rx, 258, &got, 0) == EIO);
    nfc_stopping = false; nfc_in_stop_preserve = false;

    memset(&ce_cfg, 0, sizeof(ce_cfg)); sn_clear_queues();
    assert(call_ioctl(ANNIBALE_NFC_IOC_CE_START, &ce_cfg) == 0 && nfc_close(0, 0, 0, NULL) == 0);

    /* 11. Graceful annibale_nfc_stop() bumps generation, preserves Switched-Off CE, clears busy, restores pins */
    sn_clear_queues();
    uint32_t gen_before_stop = nfc_info.generation;
    annibale_nfc_stop();
    assert(nfc_info.generation == gen_before_stop + 1u);
    assert(i2c.tx_hist_count == 2 && i2c.tx_history[0][0] == 0x21 && i2c.tx_history[0][1] == 0x06);
    assert(i2c.tx_hist_lens[1] == sizeof(want_disc) && !memcmp(i2c.tx_history[1], want_disc, sizeof(want_disc)));
    assert(!nfc_busy_now && tlmm_cfg[0] == 0x00000801u && tlmm_cfg[1] == 0x00000801u);

    /* 12. Lockless annibale_nfc_quiesce(): no-op when unborrowed, restores cold 0x801 when borrowed */
    unsigned writes_before = mmio_writes;
    annibale_nfc_quiesce();
    assert(mmio_writes == writes_before);

    nfc_cold_sda_cfg = 0x00000801u; nfc_cold_scl_cfg = 0x00000801u;
    nfc_cold_pins_saved = true;
    tlmm_cfg[0] = 0x00003803u; tlmm_cfg[1] = 0x00003803u;
    nfc_pins_borrowed = true;
    annibale_nfc_quiesce();
    assert(!nfc_pins_borrowed && !nfc_cold_pins_saved && tlmm_cfg[0] == 0x00000801u && tlmm_cfg[1] == 0x00000801u);

    printf("nfc-driver: N0/egpio/I2C/VEN/CE/panel/quiesce ALL PASS\n");
    return 0;
}
"""


def build_qtee_source():
    src = (DRIVERS / "annibale_qtee.c").read_text()
    src = re.sub(r'^#include <[^>]+>\n', '', src, flags=re.M)
    src = src.replace('#include "annibale_ufshc.h"\n', '')
    src = src.replace('#include "annibale_qtee_fs.inc"\n', '')
    src = re.sub(r'^extern [^;]+;\n', '', src, flags=re.M)
    src, n = re.subn(
        r'static int64_t\nqtee_smc64\(.*?\n}\n',
        'static int64_t qtee_smc64(uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f, uint64_t *r1, uint64_t *r2, uint64_t *r3) { return mock_qtee_smc64(a, b, c, d, e, f, r1, r2, r3); }\n',
        src, count=1, flags=re.S,
    )
    assert(n == 1)
    src = src.replace("printf(", "qtee_silent_printf(")
    return QTEE_HARNESS_HEAD + src + QTEE_HARNESS_TAIL


def build_nfc_source():
    nfc_c = (DRIVERS / "annibale_nfc.c").read_text()
    i2c_inc = (DRIVERS / "annibale_nfc_i2c.inc").read_text()
    ce_inc = (DRIVERS / "annibale_nfc_ce.inc").read_text()

    nfc_c = re.sub(r'^#include <[^>]+>\n', '', nfc_c, flags=re.M)
    nfc_c = nfc_c.replace('#include "annibale_qtee.h"\n', '')
    nfc_c = re.sub(r'^extern [^;]+;\n', '', nfc_c, flags=re.M)
    i2c_inc, n = re.subn(
        r'static uint32_t\nnfc_mmio_rd\(.*?\n}\n\nstatic void\nnfc_mmio_wr\(.*?\n}\n',
        'static uint32_t nfc_mmio_rd(vm_offset_t a) { return mock_mmio_rd(a); }\n'
        'static void nfc_mmio_wr(vm_offset_t a, uint32_t v) { mock_mmio_wr(a, v); }\n',
        i2c_inc, count=1, flags=re.S,
    )
    assert n == 1
    nfc_c = nfc_c.replace('#include "annibale_nfc_i2c.inc"', i2c_inc)
    nfc_c = nfc_c.replace('#include "annibale_nfc_ce.inc"', ce_inc)
    nfc_c = nfc_c.replace("printf(", "nfc_silent_printf(")
    return NFC_HARNESS_HEAD + nfc_c + NFC_HARNESS_TAIL


def main():
    flags = [
        "-std=gnu11", "-g", "-O1", "-Wall", "-Wextra", "-Werror",
        "-Wno-unused-function", "-Wno-unused-parameter",
        "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
        f"-I{BSD}", f"-I{DRIVERS}",
    ]
    with tempfile.TemporaryDirectory(prefix="annibale-nfc-test-") as tmp:
        tmp = Path(tmp)
        for name, code in (("test_qtee_nfc", build_qtee_source()), ("test_nfc_driver", build_nfc_source())):
            src_path = tmp / f"{name}.c"
            bin_path = tmp / name
            src_path.write_text(code)
            subprocess.run(["cc", *flags, "-o", str(bin_path), str(src_path)], check=True)
            subprocess.run([str(bin_path)], check=True, timeout=30)


if __name__ == "__main__":
    main()
