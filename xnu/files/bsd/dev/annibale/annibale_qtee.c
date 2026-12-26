/*
 * annibale_qtee.c - SM8750 QTEE ShmBridge, SMCInvoke transport, QSEE listeners
 * (RPMB 0x2000, FS 0x0a, TIME 0x0b), and CPFM (qwes TA, UID 119) client.
 *
 * Services MPSS Smart Transmit (FID 1118) license verification natively via
 * QTEE using the device's own UFS RPMB W-LUN (0xC4) and UFS persist /data/pfm.
 */

#include <kern/clock.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <sys/errno.h>
#include <sys/param.h>
#include <sys/sysctl.h>
#include <sys/systm.h>
#include <vm/memory_types.h>
#include <vm/vm_kern.h>

#include "annibale_qtee.h"
#include "annibale_ufshc.h"

extern uint64_t kvtophys(vm_offset_t va);
extern void FlushPoC_DcacheRegion(vm_offset_t va, size_t length);
extern void IOSleep(unsigned int milliseconds);
extern int annibale_ufs_part_read(const char *part_name, uint64_t offset, void *buf, uint64_t len);

/* ---- SMCCC / QCOM SCM constants ---- */

#define QTEE_SMC_SHM_ENABLE     0x42000c1cULL
#define QTEE_SMC_SHM_CREATE     0x42000c1eULL

#define QTEE_SMC_QSEOS_DEREG_LID 0x72000202ULL
#define QTEE_SMC_INVOKE_LEGACY  0x72000600ULL
#define QTEE_SMC_CB_RSP         0x72000601ULL
#define QTEE_SMC_INVOKE         0x72000602ULL

#define QTEE_INVOKE_PARAM_ID    0x224ULL /* 4 args: RW, VAL, RW, VAL */
#define QTEE_CB_RSP_PARAM_ID    0x22ULL  /* 2 args: RW, VAL */

#define QTEE_PERM_RW            6u
#define QTEE_VMID_HLOS          3u
#define QTEE_SHM_NOT_SUPPORTED  4LL

#define QTEE_RESULT_INBOUND_REQ 3ULL

/* SMCInvoke object handles and operations */
#define QTEE_OBJ_NULL           0u
#define QTEE_OBJ_ROOT           1u
#define QTEE_OP_RETAIN          0xfffeu
#define QTEE_OP_RELEASE         0xffffu

#define QTEE_ROOT_OP_REG_CRED   5u
#define QTEE_ROOT_OP_REG_LEGACY 2u
#define QTEE_CLIENTENV_OP_OPEN  0u

#define QTEE_UID_APPLOADER      3u
#define QTEE_UID_REG_LISTENER   87u
#define QTEE_UID_CPFM           119u
#define QTEE_UID_NFC_SEC        0x108u

#define QTEE_APPLOADER_OP_EMBED 2u
#define QTEE_CPFM_OP_CHECK_SEC  4u
#define QTEE_CPFM_OP_CHECK_FIDS 7u
#define QTEE_NFC_SEC_OP_CHECK      1u
#define QTEE_NFC_SEC_DEV_ID        0x506u
#define QTEE_NFC_SEC_ERR_NOT_FOUND 10 /* Mink Object_ERROR_USERBASE: peripheral 0x506 not in TZ secure table (nxp-nci.ko:0x4ac) */

#define QTEE_OBJ_OK             0
#define QTEE_OBJ_ERR_INVALID    2
#define QTEE_OBJ_ERR_BADOBJ     (-2)
#define QTEE_OBJ_ERR_BUSY       (-99)

#define QTEE_KRNL_SRVR_ID       0u
#define QTEE_MEM_RGN_SRVR_ID    1u
#define QTEE_MEM_MAP_SRVR_ID    2u
#define QTEE_CBOBJ_SRVR_ID      0x10u

#define QTEE_HANDLE_MAKE_LOCAL(srvr, objid) \
	((uint32_t)((((0x8000u | ((objid) & 0x7fffu)) << 16) | ((srvr) & 0xffffu))))
#define QTEE_HANDLE_IS_LOCAL(h) (((h) & 0x80000000u) != 0)
#define QTEE_HANDLE_SRVR(h)     ((uint16_t)((h) & 0xffffu))
#define QTEE_HANDLE_OBJID(h)    ((uint16_t)(((h) >> 16) & 0x7fffu))

#define QTEE_COUNTS_PACK(bi, bo, oi, oo) \
	(((uint32_t)(bi) & 0xfu) | (((uint32_t)(bo) & 0xfu) << 4) | \
	(((uint32_t)(oi) & 0xfu) << 8) | (((uint32_t)(oo) & 0xfu) << 12))

#define QTEE_ALIGN8(x)          (((x) + 7u) & ~7u)

/* Page-aligned shared memory sizes (multiples of both 4 KB and 16 KB XNU pages). */
#define QTEE_MSG_BUF_SIZE       131072u
#define QTEE_LISTENER_BUF_SIZE  65536u
#define QTEE_NUM_LISTENERS      4u
#define QTEE_MAX_CALLBACKS      4096u
#define QTEE_MAX_ARGS           16u

struct qtee_msg_hdr {
	uint32_t tzhandle;
	uint32_t op;
	uint32_t counts;
};

union qtee_tz_arg {
	struct {
		uint32_t offset;
		uint32_t size;
	} b;
	int32_t handle;
	uint64_t raw;
} __attribute__((packed, aligned(4)));

struct qtee_cb_req {
	int32_t result;
	struct qtee_msg_hdr hdr;
	union qtee_tz_arg args[];
};

struct qtee_map_info {
	uint64_t paddr;
	uint64_t len;
	uint32_t perms;
} __attribute__((packed));

struct qtee_shm {
	uint8_t *va;
	uint64_t pa;
	size_t size;
	uint64_t bridge_handle;
	bool registered;
};

struct qtee_listener {
	uint32_t lid;
	const char *name;
	void (*dispatch)(uint8_t *buf, size_t len);
	struct qtee_shm shm;
	uint32_t reg_obj;
	uint32_t cbo_handle;
	uint32_t mem_rgn_handle;
	uint32_t mem_map_handle;
	bool active;
};

/* Include listeners (RPMB, persist ext4 VFS FS, TIME) and APFS overlay helpers. */
#include "annibale_qtee_fs.inc"
#include "annibale_qtee_persist.inc"

/* ---- TIME listener (lid 0x0b, libdrmtime.so contract) ---- */

static void
qtee_unix_to_tm(uint64_t sec, int32_t tm_out[9])
{
	int64_t days = (int64_t)(sec / 86400ULL);
	int32_t rem = (int32_t)(sec % 86400ULL);
	int64_t z = days + 719468LL;
	int64_t era = (z >= 0 ? z : z - 146096LL) / 146097LL;
	uint32_t doe = (uint32_t)(z - era * 146097LL);
	uint32_t yoe = (doe - doe / 1460u + doe / 36524u - doe / 146096u) / 365u;
	int64_t y = (int64_t)yoe + era * 400LL;
	uint32_t doy = doe - (365u * yoe + yoe / 4u - yoe / 100u);
	uint32_t mp = (5u * doy + 2u) / 153u;
	uint32_t d = doy - (153u * mp + 2u) / 5u + 1u;
	uint32_t m = mp < 10u ? mp + 3u : mp - 9u;
	if (m <= 2u) {
		y++;
	}
	bool leap = (y % 4 == 0 && (y % 100 != 0 || y % 400 == 0));
	uint32_t yday = (m >= 3u) ? (doy + (leap ? 60u : 59u)) : (doy - 306u);

	tm_out[0] = rem % 60;
	tm_out[1] = (rem / 60) % 60;
	tm_out[2] = rem / 3600;
	tm_out[3] = (int32_t)d;
	tm_out[4] = (int32_t)(m - 1u);
	tm_out[5] = (int32_t)(y - 1900);
	tm_out[6] = (int32_t)((days + 4LL) % 7LL);
	tm_out[7] = (int32_t)yday;
	tm_out[8] = 0;
}

static void
qtee_listener_dispatch_time(uint8_t *buf, size_t buf_len)
{
	uint32_t cmd = qtee_rd_u32(buf);
	clock_sec_t sec = 0;
	clock_nsec_t nsec = 0;

	if (buf_len < 64u) {
		return;
	}
	qtee_time_ops++;
	clock_get_calendar_nanotime(&sec, &nsec);

	switch (cmd) {
	case 0x302u:
		qtee_wr_u32(buf + 0, 0);
		qtee_wr_u32(buf + 4, (uint32_t)sec);
		qtee_wr_u32(buf + 8, 0);
		qtee_wr_i32(buf + 12, 0);
		return;
	case 0x303u: {
		int32_t tm[9];
		qtee_unix_to_tm((uint64_t)sec, tm);
		qtee_wr_u32(buf + 0, 0);
		for (int i = 0; i < 9; i++) {
			qtee_wr_i32(buf + 4 + i * 4, tm[i]);
		}
		qtee_wr_i32(buf + 40, 0);
		return;
	}
	case 0x304u:
		qtee_wr_u32(buf + 0, 0);
		qtee_wr_u64(buf + 4, (uint64_t)sec * 1000ULL + (uint64_t)(nsec / 1000000u));
		return;
	case 0x305u:
		qtee_wr_u32(buf + 0, 0);
		qtee_wr_u32(buf + 4, (uint32_t)sec);
		qtee_wr_u32(buf + 8, (uint32_t)nsec);
		qtee_wr_i32(buf + 12, 0);
		return;
	case 0x306u:
		qtee_wr_u32(buf + 0, 0);
		qtee_wr_i32(buf + 4, 0);
		return;
	default:
		qtee_wr_u32(buf + 0, 0);
		qtee_wr_i32(buf + 4, -1);
		return;
	}
}

static bool qtee_dyn_region_map_info(uint16_t objid, uint64_t *pa_out, uint64_t *len_out, uint32_t *map_h_out);

static LCK_GRP_DECLARE(qtee_lck_grp, "annibale-qtee");
static LCK_MTX_DECLARE(qtee_lock, &qtee_lck_grp);

static int qtee_ready_flag;
static bool qtee_shm_enabled;
static int qtee_shm_mode; /* 0=unprobed, 1=hyp-self-owner, 2=hlos-vmid */
static uint64_t qtee_invoke_smc_id = QTEE_SMC_INVOKE;

static struct qtee_shm qtee_in_shm;
static struct qtee_shm qtee_out_shm;

static uint32_t qtee_client_env;
static uint32_t qtee_app_loader;
static uint32_t qtee_qwes_ctrl;
static uint32_t qtee_cpfm_obj;

static uint64_t qtee_pfm_calls;
static uint64_t qtee_pfm_ok;
static uint64_t qtee_pfm_err;

static struct qtee_listener qtee_listeners[QTEE_NUM_LISTENERS] = {
	{ .lid = 0x2000u, .name = "rpmb", .dispatch = qtee_listener_dispatch_rpmb },
	{ .lid = 0x000au, .name = "fs",   .dispatch = qtee_listener_dispatch_fs },
	{ .lid = 0x000bu, .name = "time", .dispatch = qtee_listener_dispatch_time },
	{ .lid = 0x7000u, .name = "gpfs", .dispatch = qtee_listener_dispatch_gpfs },
};

SYSCTL_DECL(_kern_annibale);
SYSCTL_INT(_kern_annibale, OID_AUTO, qtee_ready, CTLFLAG_RD | CTLFLAG_LOCKED,
    &qtee_ready_flag, 0, "QTEE CPFM (qwes) ready state");
SYSCTL_QUAD(_kern_annibale, OID_AUTO, qtee_pfm_calls, CTLFLAG_RD | CTLFLAG_LOCKED,
    &qtee_pfm_calls, "Total QTEE CPFM license check calls");
SYSCTL_QUAD(_kern_annibale, OID_AUTO, qtee_pfm_ok, CTLFLAG_RD | CTLFLAG_LOCKED,
    &qtee_pfm_ok, "Successful QTEE CPFM license check calls");
SYSCTL_QUAD(_kern_annibale, OID_AUTO, qtee_pfm_err, CTLFLAG_RD | CTLFLAG_LOCKED,
    &qtee_pfm_err, "Failed QTEE CPFM license check calls");
SYSCTL_QUAD(_kern_annibale, OID_AUTO, qtee_rpmb_ops, CTLFLAG_RD | CTLFLAG_LOCKED,
    &qtee_rpmb_ops, "QTEE RPMB listener operations");
SYSCTL_QUAD(_kern_annibale, OID_AUTO, qtee_fs_ops, CTLFLAG_RD | CTLFLAG_LOCKED,
    &qtee_fs_ops, "QTEE FS listener operations");
SYSCTL_QUAD(_kern_annibale, OID_AUTO, qtee_gpfs_ops, CTLFLAG_RD | CTLFLAG_LOCKED,
    &qtee_gpfs_ops, "QTEE GPFS listener operations");
SYSCTL_QUAD(_kern_annibale, OID_AUTO, qtee_time_ops, CTLFLAG_RD | CTLFLAG_LOCKED,
    &qtee_time_ops, "QTEE TIME listener operations");

/* ---- Low-level ARM SMCCC SMC64 transport ---- */

extern bool annibale_scm_waitq(int64_t answer, uint64_t queue, uint64_t *function);

static int64_t
qtee_smc64(uint64_t smc_id, uint64_t arginfo, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3,
    uint64_t *r1_out, uint64_t *r2_out, uint64_t *r3_out)
{
	uint64_t x0 = smc_id;
	uint64_t x1 = arginfo, x2 = a0, x3 = a1, x4 = a2, x5 = a3, x6 = 0;
	unsigned busy_tries = 0;

	for (unsigned tries = 0; tries < 2000u; tries++) {
		register uint64_t rx0 __asm__("x0") = x0;
		register uint64_t rx1 __asm__("x1") = x1;
		register uint64_t rx2 __asm__("x2") = x2;
		register uint64_t rx3 __asm__("x3") = x3;
		register uint64_t rx4 __asm__("x4") = x4;
		register uint64_t rx5 __asm__("x5") = x5;
		register uint64_t rx6 __asm__("x6") = x6;
		register uint64_t rx7 __asm__("x7") = 0;

		__asm__ volatile("smc #0"
		    : "+r"(rx0), "+r"(rx1), "+r"(rx2), "+r"(rx3), "+r"(rx4), "+r"(rx5), "+r"(rx6), "+r"(rx7)
		    :
		    : "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory");

		if (rx0 == 1ULL) {
			/* QCOM_SCM_INTERRUPTED: resume with session ID in x6. */
			x0 = 1ULL;
			x6 = rx6;
			delay_for_interval(1, NSEC_PER_MSEC);
			continue;
		}
		int64_t sr0 = (rx0 >> 32) == 0 ? (int64_t)(int32_t)rx0 : (int64_t)rx0;
		if (annibale_scm_waitq(sr0, rx1, &x0)) {
			x1 = 1u;
			x2 = rx2;
			x3 = x4 = x5 = x6 = 0;
			continue;
		}
		if ((sr0 == -12 || sr0 == -3145800) && busy_tries < 200u) {
			busy_tries++;
			x0 = smc_id;
			x1 = arginfo;
			x2 = a0;
			x3 = a1;
			x4 = a2;
			x5 = a3;
			x6 = 0;
			IOSleep(20);
			continue;
		}
		if (r1_out != NULL) {
			*r1_out = rx1;
		}
		if (r2_out != NULL) {
			*r2_out = rx2;
		}
		if (r3_out != NULL) {
			*r3_out = rx3;
		}
		return sr0;
	}
	return -ETIMEDOUT;
}

/* ---- ShmBridge management ---- */

static void
qtee_shm_enable(void)
{
	uint64_t r1 = 0;
	int64_t sr = qtee_smc64(QTEE_SMC_SHM_ENABLE, 0, 0, 0, 0, 0, &r1, NULL, NULL);
	int64_t st = (sr != 0) ? sr : (int64_t)(int32_t)r1;

	if (st == 0 || st == 15) {
		qtee_shm_enabled = true;
	} else if (st == QTEE_SHM_NOT_SUPPORTED) {
		qtee_shm_enabled = false;
	} else {
		/* Try ShmBridge registration anyway if TZ already enabled it earlier in boot. */
		qtee_shm_enabled = true;
	}
	printf("qtee: shmbridge enable sr=%lld r1=%lld -> enabled=%u\n",
	    (long long)sr, (long long)r1, qtee_shm_enabled ? 1u : 0u);
}

static int
qtee_shm_create_try(uint64_t pa, size_t size, int mode, uint64_t *handle_out)
{
	uint64_t a0, a1, a2, a3, r1 = 0, r2 = 0;
	int64_t sr;

	if (mode == 1) {
		/* Gunyah/Hypervisor self-owner format (support_hyp=true). */
		a0 = pa;
		a1 = pa | QTEE_PERM_RW;
		a2 = (uint64_t)size | (1ULL << 1) | ((uint64_t)QTEE_PERM_RW << 2);
		a3 = 0ULL;
	} else {
		/* Direct HLOS VMID format (support_hyp=false). */
		a0 = pa | QTEE_PERM_RW;
		a1 = pa | QTEE_PERM_RW;
		a2 = (uint64_t)size | (1ULL << 9);
		a3 = QTEE_VMID_HLOS;
	}
	sr = qtee_smc64(QTEE_SMC_SHM_CREATE, 4ULL, a0, a1, a2, a3, &r1, &r2, NULL);
	if (sr == 0 && (int32_t)r1 == 0) {
		*handle_out = r2;
		return 0;
	}
	printf("qtee: shmbridge create mode=%d pa=%#llx sz=%zu failed (sr=%lld r1=%lld)\n",
	    mode, (unsigned long long)pa, size, (long long)sr, (long long)(int32_t)r1);
	return EIO;
}

static int
qtee_shm_alloc(struct qtee_shm *shm, size_t size)
{
	vm_offset_t va = 0;
	size_t alloc_sz = round_page(size);

	bzero(shm, sizeof(*shm));
	if (kmem_alloc_contig(kernel_map, &va, alloc_sz, PAGE_MASK, 0, 0,
	    KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		return ENOMEM;
	}
	uint64_t pa = kvtophys(va);
	if (pa == 0) {
		kmem_free(kernel_map, va, alloc_sz);
		return EFAULT;
	}
	FlushPoC_DcacheRegion(va, alloc_sz);

	shm->va = (uint8_t *)va;
	shm->pa = pa;
	shm->size = alloc_sz;

	if (qtee_shm_enabled) {
		int e = EIO;
		if (qtee_shm_mode != 0) {
			e = qtee_shm_create_try(pa, alloc_sz, qtee_shm_mode, &shm->bridge_handle);
		} else {
			if (qtee_shm_create_try(pa, alloc_sz, 1, &shm->bridge_handle) == 0) {
				qtee_shm_mode = 1;
				e = 0;
			} else if (qtee_shm_create_try(pa, alloc_sz, 2, &shm->bridge_handle) == 0) {
				qtee_shm_mode = 2;
				e = 0;
			}
		}
		if (e == 0) {
			shm->registered = true;
		} else {
			/* Keep buffer usable even if ShmBridge is disabled in TZ. */
			qtee_shm_enabled = false;
		}
	}
	return 0;
}

/* ---- Inbound callback dispatcher (KRNL / MEM_MAP / CListenerCBO) ---- */

static void
qtee_handle_inbound_cb(void)
{
	struct qtee_cb_req *cb = (struct qtee_cb_req *)qtee_out_shm.va;
	uint32_t h = cb->hdr.tzhandle;
	uint32_t op = cb->hdr.op & 0xffffu;
	uint32_t counts = cb->hdr.counts;

	if (!QTEE_HANDLE_IS_LOCAL(h)) {
		printf("qtee: inbound cb for non-local handle=%#x op=%u\n", h, op);
		cb->result = QTEE_OBJ_ERR_BADOBJ;
		return;
	}

	uint16_t srvr = QTEE_HANDLE_SRVR(h);
	uint16_t objid = QTEE_HANDLE_OBJID(h);

	if (srvr == QTEE_KRNL_SRVR_ID) {
		switch (op) {
		case 0u: { /* MAP_REGION */
			if (counts != QTEE_COUNTS_PACK(0, 1, 1, 1) ||
			    cb->args[0].b.offset + sizeof(struct qtee_map_info) > qtee_out_shm.size) {
				cb->result = QTEE_OBJ_ERR_INVALID;
				return;
			}
			uint32_t rgn_h = (uint32_t)cb->args[1].handle;
			uint16_t rgn_idx = QTEE_HANDLE_OBJID(rgn_h);
			if (!QTEE_HANDLE_IS_LOCAL(rgn_h) || QTEE_HANDLE_SRVR(rgn_h) != QTEE_MEM_RGN_SRVR_ID ||
			    rgn_idx < 1u) {
				cb->result = QTEE_OBJ_ERR_BADOBJ;
				return;
			}
			uint64_t rgn_pa = 0;
			uint64_t rgn_len = 0;
			uint32_t map_h = 0;
			if (rgn_idx <= QTEE_NUM_LISTENERS) {
				struct qtee_listener *l = &qtee_listeners[rgn_idx - 1u];
				rgn_pa = l->shm.pa;
				rgn_len = l->shm.size;
				map_h = l->mem_map_handle;
			} else {
				if (!qtee_dyn_region_map_info(rgn_idx, &rgn_pa, &rgn_len, &map_h)) {
					cb->result = QTEE_OBJ_ERR_BADOBJ;
					return;
				}
			}
			struct qtee_map_info info;
			info.paddr = rgn_pa;
			info.len = rgn_len;
			info.perms = QTEE_PERM_RW;
			memcpy(qtee_out_shm.va + cb->args[0].b.offset, &info, sizeof(info));
			cb->args[2].handle = (int32_t)map_h;
			cb->result = QTEE_OBJ_OK;
			printf("qtee: cb MAP_REGION objid=%u pa=%#llx sz=%llu -> map=%#x\n",
			    rgn_idx, (unsigned long long)rgn_pa, (unsigned long long)rgn_len, map_h);
			return;
		}
		case 1u: /* YIELD */
			cb->result = QTEE_OBJ_OK;
			return;
		case 2u: { /* SLEEP */
			if (counts == QTEE_COUNTS_PACK(1, 0, 0, 0) &&
			    cb->args[0].b.size >= sizeof(uint32_t) &&
			    cb->args[0].b.offset + sizeof(uint32_t) <= qtee_out_shm.size) {
				uint32_t ms = qtee_rd_u32(qtee_out_shm.va + cb->args[0].b.offset);
				IOSleep(MIN(ms, 5000u));
				cb->result = QTEE_OBJ_OK;
			} else {
				cb->result = QTEE_OBJ_ERR_INVALID;
			}
			return;
		}
		default:
			cb->result = QTEE_OBJ_ERR_INVALID;
			return;
		}
	}

	if (srvr == QTEE_MEM_MAP_SRVR_ID || srvr == QTEE_MEM_RGN_SRVR_ID) {
		cb->result = (op == QTEE_OP_RELEASE || op == QTEE_OP_RETAIN) ? QTEE_OBJ_OK : QTEE_OBJ_ERR_INVALID;
		return;
	}

	if (srvr == QTEE_CBOBJ_SRVR_ID && objid >= 1u && objid <= QTEE_NUM_LISTENERS) {
		struct qtee_listener *l = &qtee_listeners[objid - 1u];
		if (op == 0u) {
			FlushPoC_DcacheRegion((vm_offset_t)l->shm.va, l->shm.size);
			l->dispatch(l->shm.va, l->shm.size);
			FlushPoC_DcacheRegion((vm_offset_t)l->shm.va, l->shm.size);
			/* Match CListenerCBO_invoke (counts == 0x4020): align OB[0] size, zero OB[1] & OO[0..3]. */
			if (counts == 0x4020u) {
				cb->args[0].b.size &= ~3u;
				if (cb->args[1].b.size >= 4u &&
				    cb->args[1].b.offset + 4u <= qtee_out_shm.size) {
					qtee_wr_u32(qtee_out_shm.va + cb->args[1].b.offset, 0);
				}
				for (int i = 2; i < 6; i++) {
					cb->args[i].handle = 0;
				}
			}
			cb->result = QTEE_OBJ_OK;
			return;
		}
		if (op == 1u || op == QTEE_OP_RETAIN || op == QTEE_OP_RELEASE) {
			cb->result = QTEE_OBJ_OK;
			return;
		}
		cb->result = QTEE_OBJ_ERR_INVALID;
		return;
	}

	printf("qtee: inbound cb unknown srvr=%u objid=%u op=%u\n", srvr, objid, op);
	cb->result = QTEE_OBJ_ERR_BADOBJ;
}

/* ---- SMCInvoke object invocation ---- */

struct qtee_buf_arg {
	void *ptr;
	size_t size;
	size_t out_len;
	size_t raw_len;
};

static int
qtee_invoke(uint32_t obj, uint32_t op,
    struct qtee_buf_arg *bi, uint32_t n_bi,
    struct qtee_buf_arg *bo, uint32_t n_bo,
    const uint32_t *oi, uint32_t n_oi,
    uint32_t *oo, uint32_t n_oo,
    int32_t *obj_result_out)
{
	uint32_t n_total = n_bi + n_bo + n_oi + n_oo;
	if (n_total > QTEE_MAX_ARGS || qtee_in_shm.va == NULL || qtee_out_shm.va == NULL) {
		return EINVAL;
	}

	bzero(qtee_in_shm.va, qtee_in_shm.size);
	bzero(qtee_out_shm.va, qtee_out_shm.size);

	struct qtee_msg_hdr *hdr = (struct qtee_msg_hdr *)qtee_in_shm.va;
	union qtee_tz_arg *args = (union qtee_tz_arg *)(qtee_in_shm.va + sizeof(*hdr));
	size_t off = QTEE_ALIGN8(sizeof(*hdr) + (size_t)n_total * sizeof(*args));
	uint32_t idx = 0;

	hdr->tzhandle = obj;
	hdr->op = op;
	hdr->counts = QTEE_COUNTS_PACK(n_bi, n_bo, n_oi, n_oo);

	for (uint32_t i = 0; i < n_bi; i++, idx++) {
		if (off + bi[i].size > qtee_in_shm.size) {
			return E2BIG;
		}
		args[idx].b.offset = (uint32_t)off;
		args[idx].b.size = (uint32_t)bi[i].size;
		if (bi[i].size > 0 && bi[i].ptr != NULL) {
			memcpy(qtee_in_shm.va + off, bi[i].ptr, bi[i].size);
		}
		off += QTEE_ALIGN8(bi[i].size);
	}
	for (uint32_t i = 0; i < n_bo; i++, idx++) {
		if (off + bo[i].size > qtee_in_shm.size) {
			return E2BIG;
		}
		bo[i].out_len = 0;
		bo[i].raw_len = 0;
		args[idx].b.offset = (uint32_t)off;
		args[idx].b.size = (uint32_t)bo[i].size;
		off += QTEE_ALIGN8(bo[i].size);
	}
	for (uint32_t i = 0; i < n_oi; i++, idx++) {
		args[idx].handle = (int32_t)oi[i];
	}
	for (uint32_t i = 0; i < n_oo; i++, idx++) {
		args[idx].handle = 0;
	}

	FlushPoC_DcacheRegion((vm_offset_t)qtee_in_shm.va, qtee_in_shm.size);
	FlushPoC_DcacheRegion((vm_offset_t)qtee_out_shm.va, qtee_out_shm.size);

	uint64_t resp_type = 0, r2 = 0, r3 = 0;
	int64_t sr = qtee_smc64(qtee_invoke_smc_id, QTEE_INVOKE_PARAM_ID,
	    qtee_in_shm.pa, qtee_in_shm.size, qtee_out_shm.pa, qtee_out_shm.size,
	    &resp_type, &r2, &r3);
	if (sr == -1 && qtee_invoke_smc_id == QTEE_SMC_INVOKE) {
		qtee_invoke_smc_id = QTEE_SMC_INVOKE_LEGACY;
		sr = qtee_smc64(qtee_invoke_smc_id, QTEE_INVOKE_PARAM_ID,
		    qtee_in_shm.pa, qtee_in_shm.size, qtee_out_shm.pa, qtee_out_shm.size,
		    &resp_type, &r2, &r3);
	}
	if (sr != 0) {
		printf("qtee: smc invoke obj=%u op=%u failed sr=%lld\n", obj, op, (long long)sr);
		return EIO;
	}

	uint32_t cb_iter = 0;
	while (resp_type == QTEE_RESULT_INBOUND_REQ) {
		if (++cb_iter > QTEE_MAX_CALLBACKS) {
			printf("qtee: exceeded max inbound callbacks (%u)\n", QTEE_MAX_CALLBACKS);
			return ELOOP;
		}
		FlushPoC_DcacheRegion((vm_offset_t)qtee_out_shm.va, qtee_out_shm.size);
		qtee_handle_inbound_cb();
		FlushPoC_DcacheRegion((vm_offset_t)qtee_out_shm.va, qtee_out_shm.size);

		sr = qtee_smc64(QTEE_SMC_CB_RSP, QTEE_CB_RSP_PARAM_ID,
		    qtee_out_shm.pa, qtee_out_shm.size, 0, 0,
		    &resp_type, &r2, &r3);
		if (sr != 0) {
			printf("qtee: smc cb_rsp failed sr=%lld\n", (long long)sr);
			return EIO;
		}
	}

	FlushPoC_DcacheRegion((vm_offset_t)qtee_in_shm.va, qtee_in_shm.size);
	int32_t obj_res = (int32_t)r2;
	if (obj_result_out != NULL) {
		*obj_result_out = obj_res;
	}
	if (obj_res != QTEE_OBJ_OK) {
		printf("qtee: invoke obj=%u op=%u counts=%#x -> resp_type=%llu res=%d r3=%#llx cbs=%u\n",
		    obj, op, hdr->counts, (unsigned long long)resp_type, obj_res, (unsigned long long)r3, cb_iter);
		return 0;
	}

	for (uint32_t i = 0; i < n_bo; i++) {
		uint32_t ai = n_bi + i;
		uint32_t roff = args[ai].b.offset;
		uint32_t rlen = args[ai].b.size;
		if (roff > qtee_in_shm.size || rlen > qtee_in_shm.size - roff) {
			return EPROTO;
		}
		bo[i].raw_len = (size_t)rlen;
		size_t copy_len = MIN((size_t)rlen, bo[i].size);
		if (copy_len > 0 && bo[i].ptr != NULL) {
			memcpy(bo[i].ptr, qtee_in_shm.va + roff, copy_len);
		}
		bo[i].out_len = copy_len;
	}
	for (uint32_t i = 0; i < n_oo; i++) {
		uint32_t ai = n_bi + n_bo + n_oi + i;
		oo[i] = (uint32_t)args[ai].handle;
	}
	return 0;
}

static int
qtee_client_env_open(uint32_t uid, uint32_t *obj_out)
{
	uint32_t uid_le = uid;
	struct qtee_buf_arg bi = { .ptr = &uid_le, .size = sizeof(uid_le) };
	int32_t res = -1;
	int e = qtee_invoke(qtee_client_env, QTEE_CLIENTENV_OP_OPEN,
	    &bi, 1, NULL, 0, NULL, 0, obj_out, 1, &res);
	if (e != 0 || res != QTEE_OBJ_OK || *obj_out == QTEE_OBJ_NULL) {
		printf("qtee: IClientEnv_open(uid=%u) failed (e=%d res=%d obj=%u)\n",
		    uid, e, res, *obj_out);
		return e != 0 ? e : EIO;
	}
	return 0;
}

/*
 * Step 1 of QTEE setup: ShmBridge buffers + persistent root clientEnv.
 * Must be called with qtee_lock held. Deliberately omits qtee_vfs_seed_from_persist()
 * so standalone callers (such as NFC N0 ownership check) do not depend on UFS /persist.
 */
static int
qtee_ensure_client_env_locked(void)
{
	if (qtee_in_shm.va == NULL && qtee_out_shm.va == NULL) {
		qtee_shm_enable();
	}
	if (qtee_in_shm.va == NULL && qtee_shm_alloc(&qtee_in_shm, QTEE_MSG_BUF_SIZE) != 0) {
		printf("qtee: failed to allocate in shared buffer\n");
		return ENOMEM;
	}
	if (qtee_out_shm.va == NULL && qtee_shm_alloc(&qtee_out_shm, QTEE_MSG_BUF_SIZE) != 0) {
		printf("qtee: failed to allocate out shared buffer\n");
		return ENOMEM;
	}

	/* Obtain root clientEnv (try op=5 REG_WITH_CREDENTIALS, fall back to op=2). */
	if (qtee_client_env == QTEE_OBJ_NULL) {
		uint32_t cred = QTEE_OBJ_NULL;
		int32_t res = -1;
		int e = qtee_invoke(QTEE_OBJ_ROOT, QTEE_ROOT_OP_REG_CRED,
		    NULL, 0, NULL, 0, &cred, 1, &qtee_client_env, 1, &res);
		if (e == 0 && res == QTEE_OBJ_ERR_INVALID) {
			e = qtee_invoke(QTEE_OBJ_ROOT, QTEE_ROOT_OP_REG_LEGACY,
			    NULL, 0, NULL, 0, &cred, 1, &qtee_client_env, 1, &res);
		}
		if (e != 0 || res != QTEE_OBJ_OK || qtee_client_env == QTEE_OBJ_NULL) {
			printf("qtee: root clientEnv open failed (e=%d res=%d)\n", e, res);
			return e != 0 ? e : EIO;
		}
		printf("qtee: clientEnv opened (handle=%u shm_mode=%d)\n", qtee_client_env, qtee_shm_mode);
	}
	return 0;
}

/* ---- Public initialization & CPFM API ---- */

int
annibale_qtee_init(void)
{
	lck_mtx_lock(&qtee_lock);
	if (qtee_ready_flag) {
		lck_mtx_unlock(&qtee_lock);
		return 0;
	}

	qtee_vfs_seed_from_persist();

	/* 1. Ensure ShmBridge buffers and persistent root clientEnv are open. */
	int env_err = qtee_ensure_client_env_locked();
	if (env_err != 0) {
		lck_mtx_unlock(&qtee_lock);
		return env_err;
	}

	/* 2. Register QSEE listeners: RPMB (0x2000), FS (0x0a), TIME (0x0b), GPFS (0x7000). */
	for (uint32_t i = 0; i < QTEE_NUM_LISTENERS; i++) {
		struct qtee_listener *l = &qtee_listeners[i];
		if (l->active) {
			continue;
		}
		if (l->shm.va == NULL && qtee_shm_alloc(&l->shm, QTEE_LISTENER_BUF_SIZE) != 0) {
			printf("qtee: listener %s shm alloc failed\n", l->name);
			lck_mtx_unlock(&qtee_lock);
			return ENOMEM;
		}
		l->cbo_handle = QTEE_HANDLE_MAKE_LOCAL(QTEE_CBOBJ_SRVR_ID, i + 1u);
		l->mem_rgn_handle = QTEE_HANDLE_MAKE_LOCAL(QTEE_MEM_RGN_SRVR_ID, i + 1u);
		l->mem_map_handle = QTEE_HANDLE_MAKE_LOCAL(QTEE_MEM_MAP_SRVR_ID, i + 1u);

		if (qtee_client_env_open(QTEE_UID_REG_LISTENER, &l->reg_obj) != 0) {
			lck_mtx_unlock(&qtee_lock);
			return EIO;
		}
		uint32_t lid = l->lid;
		struct qtee_buf_arg bi = { .ptr = &lid, .size = sizeof(lid) };
		uint32_t oi[2] = { l->cbo_handle, l->mem_rgn_handle };
		int32_t res = -1;
		int e = qtee_invoke(l->reg_obj, 0u, &bi, 1, NULL, 0, oi, 2, NULL, 0, &res);
		if (e == 0 && res == QTEE_OBJ_ERR_BUSY) {
			/* UEFI QseeComDxe leaves legacy QSEOS listeners registered when ExitBootServices is skipped. */
			uint64_t dr1 = 0, dr2 = 0, dr3 = 0;
			int64_t dsr = qtee_smc64(QTEE_SMC_QSEOS_DEREG_LID, 1ULL, lid, 0, 0, 0, &dr1, &dr2, &dr3);
			printf("qtee: QSEOS deregister lid=%#x -> sr=%lld r1=%lld r2=%#llx r3=%#llx\n",
			    lid, (long long)dsr, (long long)(int32_t)dr1,
			    (unsigned long long)dr2, (unsigned long long)dr3);
			res = -1;
			e = qtee_invoke(l->reg_obj, 0u, &bi, 1, NULL, 0, oi, 2, NULL, 0, &res);
		}
		if (e != 0 || res != QTEE_OBJ_OK) {
			printf("qtee: register listener %s (lid=%#x) failed (e=%d res=%d)\n",
			    l->name, l->lid, e, res);
			continue;
		}
		l->active = true;
		printf("qtee: listener %s (lid=%#x) registered (reg=%u pa=%#llx sz=%zu)\n",
		    l->name, l->lid, l->reg_obj, (unsigned long long)l->shm.pa, l->shm.size);
	}

	/* 3. Load embedded qwes TA (hosts CPFM UID 119). */
	if (qtee_qwes_ctrl == QTEE_OBJ_NULL) {
		if (qtee_app_loader == QTEE_OBJ_NULL &&
		    qtee_client_env_open(QTEE_UID_APPLOADER, &qtee_app_loader) != 0) {
			lck_mtx_unlock(&qtee_lock);
			return EIO;
		}
		char app_name[4] = { 'q', 'w', 'e', 's' };
		struct qtee_buf_arg bi = { .ptr = app_name, .size = sizeof(app_name) };
		int32_t res = -1;
		int e = qtee_invoke(qtee_app_loader, QTEE_APPLOADER_OP_EMBED,
		    &bi, 1, NULL, 0, NULL, 0, &qtee_qwes_ctrl, 1, &res);
		if (e != 0 || res != QTEE_OBJ_OK || qtee_qwes_ctrl == QTEE_OBJ_NULL) {
			printf("qtee: IAppLoader_loadEmbedded(qwes) failed (e=%d res=%d ctrl=%u)\n",
			    e, res, qtee_qwes_ctrl);
			/* Continue to try CPFM open in case qwes was already loaded by TZ. */
		} else {
			printf("qtee: embedded qwes TA loaded (ctrl=%u)\n", qtee_qwes_ctrl);
		}
	}

	/* 4. Open CPFM (LicenseManager, UID 119). */
	if (qtee_cpfm_obj == QTEE_OBJ_NULL) {
		if (qtee_client_env_open(QTEE_UID_CPFM, &qtee_cpfm_obj) != 0) {
			lck_mtx_unlock(&qtee_lock);
			return EIO;
		}
	}

	qtee_ready_flag = 1;
	printf("qtee: CPFM (UID 119) ready (handle=%u rpmb_ops=%llu fs_ops=%llu time_ops=%llu)\n",
	    qtee_cpfm_obj, qtee_rpmb_ops, qtee_fs_ops, qtee_time_ops);
	lck_mtx_unlock(&qtee_lock);
	return 0;
}

bool
annibale_qtee_ready(void)
{
	return qtee_ready_flag != 0;
}

int
annibale_qtee_pfm_check(bool is_secure, const uint8_t *req, size_t req_len,
    uint8_t *resp_out, size_t resp_cap, size_t *resp_len_out)
{
	if (req == NULL || req_len == 0 || resp_out == NULL || resp_cap == 0 || resp_len_out == NULL) {
		return -EINVAL;
	}
	*resp_len_out = 0;

	if (!qtee_ready_flag) {
		int ie = annibale_qtee_init();
		if (ie != 0) {
			return -ie;
		}
	}

	lck_mtx_lock(&qtee_lock);
	qtee_pfm_calls++;
	uint32_t op = is_secure ? QTEE_CPFM_OP_CHECK_SEC : QTEE_CPFM_OP_CHECK_FIDS;
	int32_t res = -1;
	int e = EIO;

	for (unsigned attempt = 0; attempt < 5u; attempt++) {
		struct qtee_buf_arg bi = { .ptr = __DECONST(uint8_t *, req), .size = req_len };
		struct qtee_buf_arg bo = { .ptr = resp_out, .size = resp_cap, .out_len = 0 };

		res = -1;
		e = qtee_invoke(qtee_cpfm_obj, op, &bi, 1, &bo, 1, NULL, 0, NULL, 0, &res);
		if (e == 0 && res == QTEE_OBJ_OK) {
			*resp_len_out = bo.out_len;
			qtee_pfm_ok++;
			lck_mtx_unlock(&qtee_lock);
			return 0;
		}
		if (e == 0 && res == QTEE_OBJ_ERR_BUSY && attempt + 1u < 5u) {
			IOSleep(1000);
			continue;
		}
		break;
	}

	qtee_pfm_err++;
	printf("qtee: CPFM op=%u failed (e=%d res=%d rpmb_ops=%llu fs_ops=%llu time_ops=%llu)\n",
	    op, e, res, qtee_rpmb_ops, qtee_fs_ops, qtee_time_ops);
	lck_mtx_unlock(&qtee_lock);
	return e != 0 ? -e : (res != 0 ? res : -EIO);
}

enum annibale_qtee_nfc_owner
annibale_qtee_nfc_secure_check(struct annibale_qtee_nfc_result *res_out)
{
	struct annibale_qtee_nfc_result r = {
		.owner = ANNIBALE_QTEE_NFC_UNKNOWN,
		.transport_err = 0,
		.open_res = -1,
		.invoke_res = -1,
		.raw_len = 0,
		.sec_state = 0xffffffffu,
	};
	uint32_t sec_obj = QTEE_OBJ_NULL;

	lck_mtx_lock(&qtee_lock);

	int env_err = qtee_ensure_client_env_locked();
	if (env_err != 0) {
		r.transport_err = env_err;
		goto out;
	}

	uint32_t uid_le = QTEE_UID_NFC_SEC;
	struct qtee_buf_arg bi_uid = { .ptr = &uid_le, .size = sizeof(uid_le) };
	int32_t open_res = -1;
	int e = qtee_invoke(qtee_client_env, QTEE_CLIENTENV_OP_OPEN,
	    &bi_uid, 1, NULL, 0, NULL, 0, &sec_obj, 1, &open_res);
	r.transport_err = e;
	r.open_res = open_res;
	if (e != 0 || open_res != QTEE_OBJ_OK || sec_obj == QTEE_OBJ_NULL) {
		goto out;
	}

	uint32_t dev_le = QTEE_NFC_SEC_DEV_ID;
	uint8_t sec_byte = 0xffu;
	struct qtee_buf_arg bi_dev = { .ptr = &dev_le, .size = sizeof(dev_le) };
	struct qtee_buf_arg bo_sec = { .ptr = &sec_byte, .size = sizeof(sec_byte), .out_len = 0, .raw_len = 0 };
	int32_t invoke_res = -1;
	e = qtee_invoke(sec_obj, QTEE_NFC_SEC_OP_CHECK,
	    &bi_dev, 1, &bo_sec, 1, NULL, 0, NULL, 0, &invoke_res);
	r.transport_err = e;
	r.invoke_res = invoke_res;
	r.raw_len = (uint32_t)bo_sec.raw_len;
	if (e == 0 && invoke_res == QTEE_OBJ_OK && bo_sec.out_len == 1u) {
		r.sec_state = (uint32_t)sec_byte;
	}

	/*
	 * Fail-closed policy matched to factory K90 nxp-nci.ko (0x334..0x500):
	 *   - (0, 0, 0, raw_len=1, sec_state=0) -> AP
	 *   - (0, 0, 0, raw_len=1, sec_state=1) -> SECURE
	 *   - (0, 0, 10, ...) -> AP (nxp-nci.ko:0x4ac: secure_peripheral_not_found=1;
	 *     verified live on K90 Round 1: obj=11 op=1 -> res=10)
	 *   - All other outcomes (incl. open_res=12, other invoke_res, raw_len!=1
	 *     when invoke_res==0, transport_err!=0) stay fail-closed UNKNOWN.
	 */
	if (r.transport_err == 0 && r.open_res == QTEE_OBJ_OK) {
		if (r.invoke_res == QTEE_OBJ_OK && r.raw_len == 1u) {
			if (r.sec_state == 0u) {
				r.owner = ANNIBALE_QTEE_NFC_AP;
			} else if (r.sec_state == 1u) {
				r.owner = ANNIBALE_QTEE_NFC_SECURE;
			}
		} else if (r.invoke_res == QTEE_NFC_SEC_ERR_NOT_FOUND) {
			r.owner = ANNIBALE_QTEE_NFC_AP;
		}
	}

out:
	/* Always release transient sec_obj; never release persistent qtee_client_env. */
	if (sec_obj != QTEE_OBJ_NULL) {
		int32_t rel_res = 0;
		int rel_err = qtee_invoke(sec_obj, QTEE_OP_RELEASE,
		    NULL, 0, NULL, 0, NULL, 0, NULL, 0, &rel_res);
		if (rel_err != 0 || rel_res != QTEE_OBJ_OK) {
			printf("qtee: nfc sec_obj=%u release failed (e=%d res=%d)\n",
			    sec_obj, rel_err, rel_res);
		}
	}
	printf("qtee: nfc_secure_check owner=%u (transport_err=%d open_res=%d invoke_res=%d raw_len=%u sec_state=%#x)\n",
	    (unsigned)r.owner, r.transport_err, r.open_res, r.invoke_res, r.raw_len, r.sec_state);
	lck_mtx_unlock(&qtee_lock);

	if (res_out != NULL) {
		*res_out = r;
	}
	return r.owner;
}

int
annibale_qtee_vfs_load_apfs(void)
{
	lck_mtx_lock(&qtee_persist_lock);
	if (qtee_apfs_loaded) {
		lck_mtx_unlock(&qtee_persist_lock);
		return 0;
	}
	vfs_context_t ctx = vfs_context_kernel();
	vnode_t dir_vp = NULLVP;
	int err = vnode_lookup(QTEE_PERSIST_DIR_PATH, VNODE_LOOKUP_NOFOLLOW_ANY, &dir_vp, ctx);
	if (err != 0) {
		lck_mtx_unlock(&qtee_persist_lock);
		return err;
	}
	bool is_dir = vnode_isdir(dir_vp);
	vnode_put(dir_vp);
	if (!is_dir) {
		lck_mtx_unlock(&qtee_persist_lock);
		return ENOTDIR;
	}

	lck_mtx_lock(&qtee_lock);
	qtee_vfs_seed_from_persist();
	lck_mtx_unlock(&qtee_lock);

	qtee_apfs_load_pair(1, QTEE_PERSIST_OVL_A, QTEE_PERSIST_OVL_B, &qtee_lock);
	qtee_apfs_load_pair(0, QTEE_PERSIST_SFS_A, QTEE_PERSIST_SFS_B, &qtee_lock);

	lck_mtx_lock(&qtee_lock);
	qtee_sfs_dirty = false;
	qtee_ovl_dirty = false;
	lck_mtx_unlock(&qtee_lock);
	qtee_apfs_loaded = true;
	lck_mtx_unlock(&qtee_persist_lock);
	return 0;
}

int
annibale_qtee_vfs_flush_apfs(void)
{
	int err = 0;

	lck_mtx_lock(&qtee_persist_lock);
	uint8_t *sfs_blob = NULL, *ovl_blob = NULL;
	size_t sfs_len = 0, ovl_len = 0;
	uint64_t next_sfs_gen = 0, next_ovl_gen = 0;

	lck_mtx_lock(&qtee_lock);
	if (qtee_sfs_dirty) {
		next_sfs_gen = qtee_sfs_gen + 1u;
		sfs_blob = qtee_vfs_serialize_tree_locked(0, next_sfs_gen, &sfs_len);
		if (sfs_blob != NULL) {
			qtee_sfs_dirty = false;
		}
	}
	if (qtee_ovl_dirty) {
		next_ovl_gen = qtee_ovl_gen + 1u;
		ovl_blob = qtee_vfs_serialize_tree_locked(1, next_ovl_gen, &ovl_len);
		if (ovl_blob != NULL) {
			qtee_ovl_dirty = false;
		}
	}
	lck_mtx_unlock(&qtee_lock);

	if (sfs_blob != NULL) {
		const char *dst = ((next_sfs_gen & 1u) != 0) ? QTEE_PERSIST_SFS_A : QTEE_PERSIST_SFS_B;
		int we = qtee_apfs_write_blob(dst, sfs_blob, sfs_len);
		kfree_data(sfs_blob, sfs_len);
		lck_mtx_lock(&qtee_lock);
		if (we == 0) {
			qtee_sfs_gen = next_sfs_gen;
		} else {
			printf("qtee: apfs write %s (%zu B) failed: %d\n", dst, sfs_len, we);
			qtee_sfs_dirty = true;
			err = we;
		}
		lck_mtx_unlock(&qtee_lock);
	}
	if (ovl_blob != NULL) {
		const char *dst = ((next_ovl_gen & 1u) != 0) ? QTEE_PERSIST_OVL_A : QTEE_PERSIST_OVL_B;
		int we = qtee_apfs_write_blob(dst, ovl_blob, ovl_len);
		kfree_data(ovl_blob, ovl_len);
		lck_mtx_lock(&qtee_lock);
		if (we == 0) {
			qtee_ovl_gen = next_ovl_gen;
		} else {
			printf("qtee: apfs write %s (%zu B) failed: %d\n", dst, ovl_len, we);
			qtee_ovl_dirty = true;
			if (err == 0) {
				err = we;
			}
		}
		lck_mtx_unlock(&qtee_lock);
	}
	lck_mtx_unlock(&qtee_persist_lock);
	return err;
}

bool
annibale_qtee_vfs_has_bge_bins(void)
{
	static const char *const bins[4] = {
		"/persist/fingerprint/meta/bge_00000000.dat",
		"/persist/fingerprint/meta/bge_00000100.dat",
		"/persist/fingerprint/meta/bge_00000200.dat",
		"/persist/fingerprint/meta/bge_00000300.dat",
	};
	bool ok = true;

	lck_mtx_lock(&qtee_lock);
	for (uint32_t i = 0; i < 4u; i++) {
		int idx = qtee_vfs_find(bins[i]);
		if (idx < 0 || qtee_vfs_nodes[idx].is_dir || qtee_vfs_nodes[idx].size == 0) {
			ok = false;
			break;
		}
	}
	lck_mtx_unlock(&qtee_lock);
	return ok;
}

#include "annibale_qtee_compat.inc"

static bool
qtee_dyn_region_map_info(uint16_t objid, uint64_t *pa_out, uint64_t *len_out, uint32_t *map_h_out)
{
	struct qtee_dyn_region *dr = qtee_dyn_region_by_objid(objid);
	if (dr == NULL) {
		return false;
	}
	*pa_out = dr->shm.pa;
	*len_out = dr->shm.size;
	*map_h_out = dr->mem_map_handle;
	return true;
}
