/*
 * annibale_nfc.c - NXP SN220U NFC controller driver for REDMI K90 (annibale, SM8750):
 * /dev/annibale-nfc (mode 0600, root:wheel, opt-in via boot-arg nfc=1).
 *
 * Implements Direction 3 (docs/analysis/2026-12-25-nfc-access-card-feasibility.md §4-6):
 *   - N0 read-only QTEE ownership check (UID 0x108, op 1, dev 0x506) + TLMM/CBCR snapshot
 *   - Dedicated open-drain bitbang I2C on GPIO32/33 with per-transaction pin save/restore
 *   - Raw NCI 2.x packet read/write + VEN cold-reset ioctl for userland diagnostics
 *   - Kernel silent-tap eSE Listen routing engine + non-blocking panel screen-state hook
 *   - Graceful loader_stop_poll/timer shutdown and lockless loader_return() quiesce
 *
 *   nfc=1   registers /dev/annibale-nfc (default 0 during bring-up)
 */

#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <miscfs/devfs/devfs.h>
#include <os/atomic_private.h>
#include <pexpert/pexpert.h>
#include <sys/annibale_input.h>
#include <sys/annibale_nfc.h>
#include <sys/annibale_rest.h>
#include <sys/conf.h>
#include <sys/errno.h>
#include <sys/fcntl.h>
#include <sys/systm.h>
#include <sys/uio.h>
#include <sys/vnode.h>

#include "annibale_qtee.h"

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern kern_return_t thread_terminate(thread_t thread);

static LCK_GRP_DECLARE(nfc_lck_grp, "annibale-nfc");
static LCK_MTX_DECLARE(nfc_lock, &nfc_lck_grp);

static struct annibale_nfc_info nfc_info;
static bool nfc_initialized;
static bool nfc_user_open;
static bool nfc_stopping;
static bool nfc_in_stop_preserve;
static uint32_t nfc_rx_wait_chan;

#include "annibale_nfc_i2c.inc"
#include "annibale_nfc_ce.inc"

static int
nfc_gate_check_locked(void)
{
	if (nfc_stopping) {
		nfc_info.last_errno = ENXIO;
		return ENXIO;
	}
	if (nfc_info.owner == ANNIBALE_NFC_OWNER_UNKNOWN) {
		nfc_info.last_errno = EACCES;
		return EACCES;
	}
	if (nfc_info.owner == ANNIBALE_NFC_OWNER_SECURE ||
	    nfc_info.egpio_blocked_mask != 0 || nfc_info.se0_clk_seen_on != 0) {
		nfc_info.last_errno = EBUSY;
		return EBUSY;
	}
	return 0;
}

/* N0 strictly read-only ownership & cold hardware check: clears stale ownership, writes zero registers. */
static int
nfc_check_owner_locked(void)
{
	enum annibale_nfc_state prev_state = (enum annibale_nfc_state)nfc_info.state;

	/* Clear stale ownership first so failed probes can never reuse historical permission. */
	nfc_info.owner = ANNIBALE_NFC_OWNER_UNKNOWN;
	nfc_info.qtee_transport_err = 0;
	nfc_info.qtee_open_res = -1;
	nfc_info.qtee_invoke_res = -1;
	nfc_info.qtee_raw_len = 0;
	nfc_info.qtee_sec_state = 0xffffffffu;

	int err = nfc_map_mmio_once();
	if (err != 0) {
		nfc_info.state = ANNIBALE_NFC_STATE_OFF;
		nfc_info.last_errno = err;
		return err;
	}

	struct annibale_qtee_nfc_result qres;
	enum annibale_qtee_nfc_owner qowner = annibale_qtee_nfc_secure_check(&qres);
	nfc_info.qtee_transport_err = qres.transport_err;
	nfc_info.qtee_open_res = qres.open_res;
	nfc_info.qtee_invoke_res = qres.invoke_res;
	nfc_info.qtee_raw_len = qres.raw_len;
	nfc_info.qtee_sec_state = qres.sec_state;

	switch (qowner) {
	case ANNIBALE_QTEE_NFC_AP:
		nfc_info.owner = ANNIBALE_NFC_OWNER_AP;
		break;
	case ANNIBALE_QTEE_NFC_SECURE:
		nfc_info.owner = ANNIBALE_NFC_OWNER_SECURE;
		break;
	default:
		nfc_info.owner = ANNIBALE_NFC_OWNER_UNKNOWN;
		break;
	}

	nfc_snapshot_hw_readonly_locked();

	if (nfc_info.owner == ANNIBALE_NFC_OWNER_AP &&
	    nfc_info.egpio_blocked_mask == 0 && nfc_info.se0_clk_seen_on == 0) {
		if (prev_state == ANNIBALE_NFC_STATE_READY || prev_state == ANNIBALE_NFC_STATE_CE_ACTIVE) {
			nfc_info.state = (uint32_t)prev_state;
		} else {
			nfc_info.state = ANNIBALE_NFC_STATE_OWNED;
		}
		nfc_info.last_errno = 0;
	} else {
		nfc_info.state = ANNIBALE_NFC_STATE_OFF;
		nfc_info.last_errno = (nfc_info.owner == ANNIBALE_NFC_OWNER_SECURE ||
		    nfc_info.egpio_blocked_mask != 0 || nfc_info.se0_clk_seen_on != 0) ? EBUSY : EACCES;
	}

	printf("annibale-nfc: N0 owner=%u state=%u egpio=%#x se0_cbcr=%#x->%#x clk_on=%u "
	    "gpio_io=[%#x,%#x,%#x,%#x,%#x] qtee=(%d,%d,%d,%u,%#x)\n",
	    nfc_info.owner, nfc_info.state, nfc_info.egpio_blocked_mask,
	    nfc_info.se0_cbcr_start, nfc_info.se0_cbcr_end, nfc_info.se0_clk_seen_on,
	    nfc_info.gpio_io[0], nfc_info.gpio_io[1], nfc_info.gpio_io[2],
	    nfc_info.gpio_io[3], nfc_info.gpio_io[4],
	    nfc_info.qtee_transport_err, nfc_info.qtee_open_res,
	    nfc_info.qtee_invoke_res, nfc_info.qtee_raw_len, nfc_info.qtee_sec_state);
	return 0;
}

static int
nfc_open(__unused dev_t dev, __unused int flags, __unused int devtype, __unused struct proc *p)
{
	int err = 0;

	lck_mtx_lock(&nfc_lock);
	if (nfc_stopping) {
		err = ENXIO;
	} else if (nfc_user_open) {
		err = EBUSY;
	} else {
		/* Setting nfc_user_open under nfc_lock cleanly pauses the CE worker thread. */
		nfc_user_open = true;
		while (nfc_worker_busy) {
			int merr = msleep(&nfc_worker_busy, &nfc_lock, PZERO | PCATCH, "annibale-nfc-open", NULL);
			if (merr == EINTR || merr == ERESTART) {
				nfc_user_open = false;
				thread_wakeup((event_t)&nfc_worker_event);
				err = EINTR;
				break;
			}
		}
	}
	lck_mtx_unlock(&nfc_lock);
	return err;
}

static int
nfc_close(__unused dev_t dev, __unused int flags, __unused int devtype, __unused struct proc *p)
{
	lck_mtx_lock(&nfc_lock);
	nfc_user_open = false;
	if (nfc_info.state != ANNIBALE_NFC_STATE_CE_ACTIVE) {
		nfc_info.generation++;
		wakeup(&nfc_rx_wait_chan);
	} else {
		/* Keep CE_ACTIVE alive after close() and let the worker flush pending panel updates. */
		thread_wakeup((event_t)&nfc_worker_event);
	}
	lck_mtx_unlock(&nfc_lock);
	return 0;
}

static int
nfc_read(__unused dev_t dev, struct uio *uio, int ioflag)
{
	if (uio_resid(uio) < (user_ssize_t)ANNIBALE_NFC_NCI_MAX_PACKET) {
		return EMSGSIZE;
	}

	uint8_t pkt[ANNIBALE_NFC_NCI_MAX_PACKET];
	size_t pkt_len = 0;
	int err = 0;

	lck_mtx_lock(&nfc_lock);
	err = nfc_gate_check_locked();
	if (err == 0 && nfc_info.state != ANNIBALE_NFC_STATE_READY &&
	    nfc_info.state != ANNIBALE_NFC_STATE_CE_ACTIVE) {
		err = EIO;
	}
	if (err == 0) {
		bool nonblock = (ioflag & IO_NDELAY) != 0;
		err = nfc_i2c_read_packet_locked(pkt, sizeof(pkt), &pkt_len,
		    nfc_info.timeout_ms, nonblock, true);
	}
	nfc_info.last_errno = err;
	lck_mtx_unlock(&nfc_lock);

	if (err == 0 && pkt_len > 0) {
		err = uiomove((caddr_t)pkt, (int)pkt_len, uio);
	}
	return err;
}

static int
nfc_write(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	user_ssize_t resid = uio_resid(uio);
	if (resid < (user_ssize_t)ANNIBALE_NFC_NCI_HDR_LEN ||
	    resid > (user_ssize_t)ANNIBALE_NFC_NCI_MAX_PACKET) {
		return EINVAL;
	}

	uint8_t pkt[ANNIBALE_NFC_NCI_MAX_PACKET];
	size_t len = (size_t)resid;
	int err = uiomove((caddr_t)pkt, (int)len, uio);
	if (err != 0) {
		return err;
	}
	if (len != ANNIBALE_NFC_NCI_HDR_LEN + (size_t)pkt[2]) {
		return EINVAL;
	}
	/* Protect SN220U NV RF/PLL calibration and flash routing: forbid CORE_RESET_CMD with non-zero reset type. */
	if ((pkt[0] & 0xefu) == 0x20u && (pkt[1] & 0x3fu) == 0x00u && pkt[2] >= 1u && pkt[3] != 0x00u) {
		return EPERM;
	}

	lck_mtx_lock(&nfc_lock);
	err = nfc_gate_check_locked();
	if (err == 0 && nfc_info.state != ANNIBALE_NFC_STATE_READY &&
	    nfc_info.state != ANNIBALE_NFC_STATE_CE_ACTIVE) {
		err = EIO;
	}
	if (err == 0) {
		err = nfc_i2c_write_packet_locked(pkt, len);
	}
	nfc_info.last_errno = err;
	lck_mtx_unlock(&nfc_lock);
	return err;
}

static int
nfc_ioctl(__unused dev_t dev, u_long command, caddr_t data, __unused int flags, __unused struct proc *p)
{
	int err = 0;

	lck_mtx_lock(&nfc_lock);
	switch (command) {
	case ANNIBALE_NFC_IOC_GET_INFO:
		/* Strictly read-only cache: never touches GPIO, clocks, or QTEE. */
		memcpy(data, &nfc_info, sizeof(nfc_info));
		break;

	case ANNIBALE_NFC_IOC_CHECK_OWNER:
		err = nfc_check_owner_locked();
		memcpy(data, &nfc_info, sizeof(nfc_info));
		break;

	case ANNIBALE_NFC_IOC_SET_TIMEOUT: {
		uint32_t ms = 0;
		memcpy(&ms, data, sizeof(ms));
		if (ms < ANNIBALE_NFC_TIMEOUT_MIN_MS || ms > ANNIBALE_NFC_TIMEOUT_MAX_MS) {
			err = EINVAL;
		} else {
			nfc_info.timeout_ms = ms;
		}
		break;
	}

	case ANNIBALE_NFC_IOC_RESET:
		err = nfc_gate_check_locked();
		if (err == 0) {
			err = nfc_hw_reset_locked();
			nfc_info.last_errno = err;
		}
		break;

	case ANNIBALE_NFC_IOC_CE_START: {
		struct annibale_nfc_ce_cfg cfg;
		memcpy(&cfg, data, sizeof(cfg));
		err = nfc_gate_check_locked();
		if (err == 0) {
			err = nfc_ce_start_locked(&cfg);
			nfc_info.last_errno = err;
			if (err == 0) {
				nfc_worker_ensure_started_locked();
				memcpy(data, &cfg, sizeof(cfg));
			}
		}
		break;
	}

	case ANNIBALE_NFC_IOC_CE_STOP:
		err = nfc_ce_stop_locked();
		nfc_info.last_errno = err;
		break;

	default:
		err = ENOTTY;
		break;
	}
	lck_mtx_unlock(&nfc_lock);
	return err;
}

static const struct cdevsw nfc_cdevsw = {
	.d_open = nfc_open,
	.d_close = nfc_close,
	.d_read = nfc_read,
	.d_write = nfc_write,
	.d_ioctl = nfc_ioctl,
	.d_stop = eno_stop,
	.d_reset = eno_reset,
	.d_select = eno_select,
	.d_mmap = eno_mmap,
	.d_strategy = eno_strat,
	.d_type = 0,
};

void
annibale_nfc_init(void)
{
	int wanted = 0;

	(void)PE_parse_boot_argn("nfc", &wanted, sizeof(wanted));
	if (!annibale_platform_is_annibale() || wanted == 0) {
		return;
	}

	bzero(&nfc_info, sizeof(nfc_info));
	nfc_info.version = ANNIBALE_NFC_ABI_VERSION;
	nfc_info.owner = ANNIBALE_NFC_OWNER_UNKNOWN;
	nfc_info.state = ANNIBALE_NFC_STATE_OFF;
	nfc_info.timeout_ms = ANNIBALE_NFC_TIMEOUT_DEFAULT_MS;
	nfc_info.qtee_open_res = -1;
	nfc_info.qtee_invoke_res = -1;
	nfc_info.qtee_sec_state = 0xffffffffu;
	nfc_info.ce_screen_state = ANNIBALE_NFC_SCREEN_UNKNOWN;

	int major = cdevsw_add(-1, &nfc_cdevsw);
	if (major < 0) {
		printf("annibale-nfc: cdevsw_add failed\n");
		return;
	}
	if (devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0600, "annibale-nfc") == NULL) {
		(void)cdevsw_remove(major, &nfc_cdevsw);
		printf("annibale-nfc: devfs_make_node %s failed\n", ANNIBALE_NFC_DEVICE);
		return;
	}
	nfc_initialized = true;
	printf("annibale-nfc: registered %s (mode 0600, passive until N0 check-owner)\n", ANNIBALE_NFC_DEVICE);
}

/* Non-blocking panel screen-state notification from annibale_rest.c (never performs I2C inline). */
void
annibale_nfc_panel(bool on)
{
	os_atomic_store(&nfc_panel_target,
	    on ? ANNIBALE_NFC_SCREEN_ON_UNLOCKED : ANNIBALE_NFC_SCREEN_OFF_LOCKED, release);
	os_atomic_store(&nfc_panel_dirty, 1u, seq_cst);
	thread_wakeup((event_t)&nfc_worker_event);
}

/* Graceful stop called from loader_stop_poll / loader_return_timer while CPUs can still schedule. */
void
annibale_nfc_stop(void)
{
	if (!nfc_initialized) {
		return;
	}

	lck_mtx_lock(&nfc_lock);
	nfc_stopping = true;
	nfc_worker_stop = true;
	/* Bump generation so any in-flight userland nfc_read() aborts even during stop-preserve. */
	nfc_info.generation++;
	wakeup(&nfc_rx_wait_chan);
	thread_wakeup((event_t)&nfc_worker_event);

	if (nfc_worker_running) {
		struct timespec ts = { .tv_sec = 0, .tv_nsec = 500000000L };
		(void)msleep(&nfc_worker_stopped, &nfc_lock, PZERO, "annibale-nfc-stop", &ts);
	}

	nfc_in_stop_preserve = true;
	nfc_preserve_switched_off_ce_locked();
	nfc_in_stop_preserve = false;
	nfc_i2c_restore_pins_raw();
	annibale_busy(ANNIBALE_BUSY_NFC, false);
	lck_mtx_unlock(&nfc_lock);
}

/* Lockless bounded quiesce called from loader_return() after other CPUs have stopped. */
void
annibale_nfc_quiesce(void)
{
	if (os_atomic_load(&nfc_pins_borrowed, acquire) || os_atomic_load(&nfc_cold_pins_saved, acquire)) {
		nfc_i2c_restore_pins_raw();
	}
}
