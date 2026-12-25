/*
 * annibale_fp.c - Qualcomm QFS4008 ultrasonic fingerprint kernel driver for REDMI K90
 * (annibale, SM8750): /dev/annibale-fp (mode 0600, root:wheel, boot-arg mesa=1).
 *
 * Bridges iOS 26 BiometricKit / biometrickitd (libBKDM1.dylib) and fptool to Qualcomm
 * QTEE fingerpr_ann + fpapp + keymaster64, and gates MiniAppleKeyStore BioUnlocked /
 * MiniAppleCredentialManager biometric satisfaction strictly on an authenticated
 * biometrickitd session receiving an actual fingerpr_ann TA match.
 */

#include <IOKit/IOBSD.h>
#include <kern/clock.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <kern/sched_prim.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <miscfs/devfs/devfs.h>
#include <os/atomic_private.h>
#include <pexpert/pexpert.h>
#include <sys/annibale_fp.h>
#include <sys/annibale_input.h>
#include <sys/annibale_rpmh.h>
#include <sys/conf.h>
#include <sys/errno.h>
#include <sys/fcntl.h>
#include <sys/kauth.h>
#include <sys/mount.h>
#include <sys/proc.h>
#include <sys/proc_internal.h>
#include <sys/systm.h>
#include <sys/uio.h>
#include <sys/vnode.h>
#include <sys/vnode_if.h>

#include "annibale_qtee.h"

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern bool annibale_platform_is_annibale(void);

/* Kernel-internal biometric policy hooks in MiniAppleKeyStore & MiniAppleCredentialManager. */
extern bool MiniAppleKeyStoreArmBioUnlock(uint32_t ttl_sec);
extern void MiniAppleKeyStoreDropBioUnlock(void);
extern bool MiniAppleCredentialManagerGrantBiometry(const uint8_t *ext_buf, size_t ext_len);
extern void MiniAppleCredentialManagerClearAllBiometry(void);

/* fingerpr_ann TA command IDs (verified against tz_app_cmd_handler @ 0x7ec). */
#define QFP_CMD_CLOSE_FRAMEWORK         116u
#define QFP_CMD_IDENTIFY_CAPTURE_VER    300u
#define QFP_CMD_ENROLL_BEGIN_VER        301u
#define QFP_CMD_SET_CONFIG_VALUE_VER    303u
#define QFP_CMD_GET_CONFIG_VALUE_VER    304u
#define QFP_CMD_GENERATE_CHALLENGE      309u
#define QFP_CMD_REVOKE_CHALLENGE        310u
#define QFP_CMD_VERIFY_AUTH_TOKEN       312u
#define QFP_CMD_ENROLL_CAPTURE_VER      322u
#define QFP_CMD_ENROLL_COMMIT_VER       323u
#define QFP_CMD_ENROLL_CANCEL_VER       324u
#define QFP_CMD_RETRIEVE_ENROLLEE_VER   325u
#define QFP_CMD_DELETE_ENROLLEE_VER     326u
#define QFP_CMD_DELETE_FINGER_VER       327u
#define QFP_CMD_CALIB_AND_TEST_VER      335u
#define QFP_CMD_PRE_ENROLL_VER          336u
#define QFP_CMD_VERIFY_ENROLL_VER       338u
#define QFP_CMD_POST_ENROLL_VER         339u
#define QFP_CMD_SET_STORAGE_PATH_VER    340u
#define QFP_CMD_SET_ENC_KEY_VER         342u
#define QFP_CMD_SET_FD_MODE_VER         350u
#define QFP_CMD_SET_TOUCHINFO_EVENT_VER 358u
#define QFP_CMD_IDENTIFY_CANCEL_VER     360u
#define QFP_CMD_GET_ADD_LOGGING_VER     367u
#define QFP_CMD_OPEN_FRAMEWORK_VER      379u
#define QFP_CMD_LOAD_BGE_BINS_VER       384u

#include "annibale_fp_hw.inc"
#include "annibale_fp_km.inc"

#define FP_ENROLLEE_ID_STR              "501"
#define FP_ACTIVE_STORAGE_PATH          "/data/vendor/fingerprint_ios"
#define FP_BIO_UNLOCK_TTL_SEC           30u

static LCK_GRP_DECLARE(fp_lck_grp, "annibale-fp");
static LCK_MTX_DECLARE(fp_lock, &fp_lck_grp);

static bool fp_dev_open;
static bool fp_stopping;
static bool fp_op_busy;
static uint32_t fp_busy_wait_chan;
static uint32_t fp_cancel_gen;

static struct annibale_qtee_compat_app fp_ta;
static bool fp_fw_opened;
static uint64_t fp_chip_id;
static uint64_t fp_authenticator_id;
static int32_t fp_last_ta_status;
static int32_t fp_last_errno;
static uint32_t fp_active_op;
static uint32_t fp_touch_id_seq;

struct fp_enroll_ctx {
	bool     active;
	bool     need_lift;
	uint32_t slot_id;
	uint32_t initial_steps;
	uint64_t challenge;
	struct annibale_fp_identity_rec pending;
};
static struct fp_enroll_ctx fp_enroll;

static int
fp_ta_cmd(uint32_t cmd_id, void *req, size_t req_len, void *rsp, size_t rsp_len, int32_t *ta_st_out)
{
	fp_put_le32((uint8_t *)req, cmd_id);
	int err = annibale_qtee_compat_send(&fp_ta, req, req_len, rsp, rsp_len);
	int32_t st = (err == 0 && rsp_len >= 4u) ? (int32_t)fp_le32((const uint8_t *)rsp) : -err;
	fp_last_ta_status = st;
	if (ta_st_out != NULL) {
		*ta_st_out = st;
	}
	return err;
}

static void
fp_send_touch_up(uint32_t touch_id, uint32_t px, uint32_t py)
{
	uint8_t *treq = kalloc_data(5136u, Z_WAITOK | Z_ZERO);
	if (treq == NULL) {
		return;
	}
	uint8_t trsp[16] = { 0 };
	fp_put_le32(treq + 4u, 1u);
	fp_put_le32(treq + 12u, 1u);
	fp_pack_touch_event(treq + 16u, touch_id, 0u, px, py, fp_now_ms());
	(void)fp_ta_cmd(QFP_CMD_SET_TOUCHINFO_EVENT_VER, treq, 5136u, trsp, sizeof(trsp), NULL);
	kfree_data(treq, 5136u);
}

static void
fp_session_power_off(void)
{
	if (fp_fw_opened && fp_ta.obj != 0) {
		uint8_t req[4] = { 0 }, rsp[4] = { 0 };
		if (fp_enroll.active) {
			uint8_t creq[8] = { 0 }, crsp[12] = { 0 };
			fp_put_le32(creq + 4, 1u);
			(void)fp_ta_cmd(QFP_CMD_ENROLL_CANCEL_VER, creq, sizeof(creq), crsp, sizeof(crsp), NULL);
			bzero(&fp_enroll, sizeof(fp_enroll));
		}
		(void)fp_ta_cmd(QFP_CMD_CLOSE_FRAMEWORK, req, sizeof(req), rsp, sizeof(rsp), NULL);
	}
	fp_fw_opened = false;
	(void)annibale_qtee_vfs_flush_apfs();
	fp_hw_power_off();
}

static void
fp_ta_teardown(void)
{
	fp_session_power_off();
	if (fp_ta.obj != 0) {
		annibale_qtee_compat_close(&fp_ta);
	}
}

/* Retrieve enrolled finger_ids[5][16] and authenticator_id from fingerpr_ann (cmd 325) and sync fp_ids. */
static int
fp_sync_ta_enrollee(uint32_t *ta_count_out, int32_t *ta_st_out)
{
	uint8_t req[48] = { 0 };
	uint8_t rsp[144] = { 0 };
	int32_t st = -1;

	fp_ids_load_once();
	fp_put_le32(req + 4, 1u);
	strlcpy((char *)(req + 8), FP_ENROLLEE_ID_STR, 37u);
	int err = fp_ta_cmd(QFP_CMD_RETRIEVE_ENROLLEE_VER, req, sizeof(req), rsp, sizeof(rsp), &st);
	if (ta_st_out != NULL) {
		*ta_st_out = st;
	}
	if (err != 0) {
		return err;
	}
	if (st != 0) {
		/* Enrollee not yet in TA database -> 0 enrolled templates. */
		fp_authenticator_id = 0;
		if (ta_count_out != NULL) *ta_count_out = 0;
		if (fp_ids.count != 0) {
			fp_ids.count = 0;
			bzero(fp_ids.items, sizeof(fp_ids.items));
			(void)fp_ids_save();
		}
		return 0;
	}

	const uint8_t *info = rsp + 8u;
	fp_authenticator_id = fp_le64(info + 40u);
	uint8_t fcnt = info[128];
	uint32_t present_mask = 0;
	uint32_t valid_ta = 0;
	for (uint32_t i = 0; i < 5u && i < fcnt; i++) {
		const char *fid = (const char *)(info + 48u + (size_t)i * 16u);
		if (fid[0] >= '1' && fid[0] <= '5' && fid[1] == '\0') {
			uint32_t slot = (uint32_t)(fid[0] - '0');
			present_mask |= (1u << slot);
			valid_ta++;
		}
	}
	if (ta_count_out != NULL) {
		*ta_count_out = valid_ta;
	}

	/* Prune metadata entries missing in TA and synthesize UUIDs for TA slots missing metadata. */
	bool dirty = false;
	uint32_t out_n = 0;
	uint32_t have_mask = 0;
	for (uint32_t i = 0; i < fp_ids.count; i++) {
		uint32_t sl = fp_ids.items[i].slot_id;
		if (sl >= 1u && sl <= 5u && (present_mask & (1u << sl)) != 0 && (have_mask & (1u << sl)) == 0) {
			have_mask |= (1u << sl);
			if (out_n != i) {
				fp_ids.items[out_n] = fp_ids.items[i];
				dirty = true;
			}
			out_n++;
		} else {
			dirty = true;
		}
	}
	for (uint32_t sl = 1u; sl <= 5u && out_n < ANNIBALE_FP_MAX_IDENTITIES; sl++) {
		if ((present_mask & (1u << sl)) != 0 && (have_mask & (1u << sl)) == 0) {
			struct annibale_fp_identity_rec *rec = &fp_ids.items[out_n++];
			bzero(rec, sizeof(*rec));
			rec->slot_id = sl;
			rec->uid = FP_IOS_GK_UID;
			read_random(rec->uuid, sizeof(rec->uuid));
			rec->uuid[6] = (rec->uuid[6] & 0x0fu) | 0x40u;
			rec->uuid[8] = (rec->uuid[8] & 0x3fu) | 0x80u;
			snprintf(rec->name, sizeof(rec->name), "Finger %u", sl);
			dirty = true;
		}
	}
	if (fp_ids.count != out_n) {
		fp_ids.count = out_n;
		dirty = true;
	}
	if (dirty) {
		(void)fp_ids_save();
	}
	return 0;
}

/* Bring up QFS4008 rails, fingerpr_ann framework, BGE bins, keymaster64 encapsulated key, and iOS SFS path. */
static int
fp_ensure_session_ready(struct annibale_fp_probe_res *probe_out)
{
	(void)annibale_qtee_vfs_load_apfs();
	int err = fp_hw_power_on();
	if (err != 0) {
		return err;
	}

	if (probe_out != NULL) {
		/* Run fpapp cmd=4 (fp_read_chip_id_qcom) first when explicitly probing hardware. */
		if (fp_fw_opened) {
			fp_session_power_off();
			err = fp_hw_power_on();
			if (err != 0) {
				return err;
			}
		}
		struct annibale_qtee_compat_app fpapp = {};
		if (annibale_qtee_compat_open_split_fw("fpapp", "fpapp", &fpapp) == 0) {
			uint8_t freq[64] = { 0 }, frsp[64] = { 0 };
			fp_put_le64(freq + 8u, 4ULL); /* cmd 4 = fp_read_chip_id_qcom */
			fp_put_le32(freq + 16u, sizeof(freq));
			if (annibale_qtee_compat_send(&fpapp, freq, sizeof(freq), frsp, sizeof(frsp)) == 0) {
				probe_out->fpapp_chip_id = fp_le64(frsp + 24u);
				probe_out->fpapp_ok = fp_le32(frsp + 32u);
				if (probe_out->fpapp_ok != 0 && probe_out->fpapp_chip_id != 0) {
					fp_chip_id = probe_out->fpapp_chip_id;
				}
			}
			annibale_qtee_compat_close(&fpapp);
		}
	}

	if (!fp_fw_opened) {
		if (fp_ta.obj == 0) {
			err = annibale_qtee_compat_open_split_fw("fingerpr_ann", "fingerpr_ann", &fp_ta);
			if (err != 0) {
				return err;
			}
		}

		/* 1. Staged open_framework_ver (cmd 379 v2) + PANEL_ID="P11" (cmd 303 v1). */
		uint8_t *oreq = kalloc_data(1036u, Z_WAITOK | Z_ZERO);
		uint8_t *orsp = kalloc_data(160u, Z_WAITOK | Z_ZERO);
		if (oreq == NULL || orsp == NULL) {
			if (oreq != NULL) kfree_data(oreq, 1036u);
			if (orsp != NULL) kfree_data(orsp, 160u);
			return ENOMEM;
		}
		int32_t open_st = -1;
		err = fp_open_framework_p11(&fp_ta, orsp, &open_st);
		fp_last_ta_status = open_st;
		if (probe_out != NULL) {
			probe_out->open_fw_status = open_st;
		}
		if (err != 0) {
			kfree_data(oreq, 1036u);
			kfree_data(orsp, 160u);
			printf("annibale-fp: open_framework failed (err=%d st=%d)\n", err, open_st);
			annibale_qtee_compat_close(&fp_ta);
			return err;
		}
		fp_fw_opened = true;

		/* Query TA's configured TEAV ultrasonic AOI box ("enabled,x0,y0,x1,y1"). */
		uint8_t *tcfg_req = oreq;
		uint8_t *tcfg_rsp = kalloc_data(264u, Z_WAITOK | Z_ZERO);
		if (tcfg_rsp != NULL) {
			bzero(tcfg_req, 264u);
			tcfg_req[4] = 1u;
			memcpy(tcfg_req + 5u, "TEAV", 5u);
			int32_t tc_st = -1;
			if (fp_ta_cmd(QFP_CMD_GET_CONFIG_VALUE_VER, tcfg_req, 264u, tcfg_rsp, 264u, &tc_st) == 0 &&
			    tc_st == 0) {
				tcfg_rsp[260] = '\0';
				(void)fp_parse_teav_aoi((const char *)(tcfg_rsp + 5u));
				printf("annibale-fp: TEAV=%s aoi=(%u,%u)-(%u,%u)\n",
				    (const char *)(tcfg_rsp + 5u), fp_aoi_x0, fp_aoi_y0, fp_aoi_x1, fp_aoi_y1);
			}
			kfree_data(tcfg_rsp, 264u);
		}

		/* 2. Load 20-basis-vector BGE matrices (auto-calibrate on bare glass if factory 13-vector bins unlinked). */
		int32_t bge_st = 0;
		fp_ensure_bge_ready(&fp_ta, &fp_fod_down, &bge_st);
		fp_log_ta_diag(&fp_ta, "init");
		if (probe_out != NULL) {
			probe_out->bge_status = bge_st;
		}

		/* 3. Negotiate HMAC + fetch encapsulated inter-TA key now that "fingerprint" is loaded. */
		int32_t hmac_st = 0, km_key_st = 0;
		err = fp_km_ensure_shared_key(&hmac_st, &km_key_st);
		if (err != 0) {
			kfree_data(oreq, 1036u);
			kfree_data(orsp, 160u);
			fp_session_power_off();
			return err;
		}

		/* 4. set_encapsulated_key_ver (cmd 342 v1: req=1036, rsp=12). */
		bzero(oreq, 1036u);
		bzero(orsp, 160u);
		fp_put_le32(oreq + 4, 1u);
		fp_put_le32(oreq + 8, fp_km_enc_key_len);
		memcpy(oreq + 12, fp_km_enc_key, fp_km_enc_key_len);
		int32_t ek_st = -1;
		err = fp_ta_cmd(QFP_CMD_SET_ENC_KEY_VER, oreq, 1036u, orsp, 12u, &ek_st);
		kfree_data(oreq, 1036u);
		kfree_data(orsp, 160u);
		if (probe_out != NULL) {
			probe_out->enc_key_status = ek_st;
		}
		if (err != 0 || ek_st != 0) {
			printf("annibale-fp: set_encapsulated_key_ver failed (err=%d st=%d)\n", err, ek_st);
			fp_session_power_off();
			return err != 0 ? err : EPROTO;
		}

		/* 5. set_active_storage_path_ver (cmd 340 v1: req=304, rsp=12). */
		uint8_t sreq[304] = { 0 }, srsp[12] = { 0 };
		int32_t sp_st = -1;
		fp_put_le32(sreq + 4, 1u);
		strlcpy((char *)(sreq + 8), FP_ENROLLEE_ID_STR, 37u);
		strlcpy((char *)(sreq + 45), FP_ACTIVE_STORAGE_PATH, 259u);
		err = fp_ta_cmd(QFP_CMD_SET_STORAGE_PATH_VER, sreq, sizeof(sreq), srsp, sizeof(srsp), &sp_st);
		if (probe_out != NULL) {
			probe_out->storage_status = sp_st;
		}
		if (err != 0 || !fp_ta_db_status_ok(sp_st)) {
			printf("annibale-fp: set_active_storage_path_ver failed (err=%d st=%d)\n", err, sp_st);
			fp_session_power_off();
			return err != 0 ? err : EPROTO;
		}

		/* 6. set_finger_detect_mode_ver (cmd 350 v1: mode=0 selects active display-on scan mode). */
		uint8_t fdreq[12] = { 0 }, fdrsp[12] = { 0 };
		fp_put_le32(fdreq + 4, 1u);
		(void)fp_ta_cmd(QFP_CMD_SET_FD_MODE_VER, fdreq, sizeof(fdreq), fdrsp, sizeof(fdrsp), NULL);
	} else if (!annibale_qtee_vfs_has_bge_bins() && os_atomic_load(&fp_fod_down, acquire) == 0) {
		fp_ensure_bge_ready(&fp_ta, &fp_fod_down, NULL);
	}

	uint32_t ta_cnt = 0;
	int32_t ret_st = 0;
	err = fp_sync_ta_enrollee(&ta_cnt, &ret_st);
	if (probe_out != NULL) {
		probe_out->retrieve_status = ret_st;
		probe_out->authenticator_id = fp_authenticator_id;
		probe_out->ta_finger_count = ta_cnt;
		probe_out->synced_identities = fp_ids.count;
	}
	return err;
}

static int
fp_acquire_op_locked(uint32_t op_kind, uint32_t *cancel_snap_out)
{
	while (fp_op_busy) {
		if (fp_stopping) {
			return ENXIO;
		}
		int err = msleep(&fp_busy_wait_chan, &fp_lock, PZERO | PCATCH, "annibale-fp-busy", NULL);
		if (err != 0) {
			return EINTR;
		}
	}
	if (fp_stopping) {
		return ENXIO;
	}
	fp_op_busy = true;
	fp_active_op = op_kind;
	if (cancel_snap_out != NULL) {
		*cancel_snap_out = os_atomic_load(&fp_cancel_gen, acquire);
	}
	return 0;
}

static void
fp_release_op_locked(void)
{
	fp_op_busy = false;
	fp_active_op = ANNIBALE_FP_OP_IDLE;
	wakeup(&fp_busy_wait_chan);
}

static int
fp_wait_fod_state(bool want_down, uint32_t timeout_ms, uint32_t cancel_snap)
{
	return fp_wait_fod_impl(want_down, timeout_ms, cancel_snap, &fp_lock, &fp_cancel_gen, &fp_stopping);
}

/* ---- Panel power callback ---- */

void
annibale_fp_panel(bool on)
{
	if (!fp_initialized) {
		return;
	}
	os_atomic_store(&fp_panel_state, on ? 1u : 0u, release);
	if (!on) {
		os_atomic_store(&fp_fod_fingers_mask, 0u, relaxed);
		os_atomic_store(&fp_fod_down, 0u, release);
		os_atomic_add(&fp_cancel_gen, 1u, seq_cst);
		wakeup(&fp_wait_chan);
		MiniAppleKeyStoreDropBioUnlock();
		MiniAppleCredentialManagerClearAllBiometry();
		if (os_atomic_load(&fp_hw_powered, acquire) != 0) {
			lck_mtx_lock(&fp_lock);
			if (!fp_op_busy) {
				fp_op_busy = true;
				lck_mtx_unlock(&fp_lock);
				fp_session_power_off();
				lck_mtx_lock(&fp_lock);
				fp_release_op_locked();
			}
			lck_mtx_unlock(&fp_lock);
		}
	}
}

/* ---- Character device operations ---- */

static int
fp_open(__unused dev_t dev, __unused int flags, __unused int devtype, __unused struct proc *p)
{
	if (suser(kauth_cred_get(), NULL) != 0 &&
	    !IOCurrentTaskHasEntitlement("com.apple.private.applemesa.allow")) {
		return EPERM;
	}
	lck_mtx_lock(&fp_lock);
	if (fp_stopping) {
		lck_mtx_unlock(&fp_lock);
		return ENXIO;
	}
	fp_dev_open = true;
	lck_mtx_unlock(&fp_lock);
	return 0;
}

static int
fp_close(__unused dev_t dev, __unused int flags, __unused int devtype, __unused struct proc *p)
{
	os_atomic_add(&fp_cancel_gen, 1u, seq_cst);
	wakeup(&fp_wait_chan);

	lck_mtx_lock(&fp_lock);
	(void)fp_acquire_op_locked(ANNIBALE_FP_OP_IDLE, NULL);
	lck_mtx_unlock(&fp_lock);

	fp_ta_teardown();

	lck_mtx_lock(&fp_lock);
	fp_dev_open = false;
	fp_release_op_locked();
	lck_mtx_unlock(&fp_lock);
	return 0;
}

static int
fp_ioctl_enroll_begin(struct annibale_fp_enroll_begin *eb)
{
	int err = fp_ensure_session_ready(NULL);
	if (err != 0) {
		return err;
	}
	if (fp_enroll.active) {
		uint8_t creq[8] = { 0 }, crsp[12] = { 0 };
		fp_put_le32(creq + 4, 1u);
		(void)fp_ta_cmd(QFP_CMD_ENROLL_CANCEL_VER, creq, sizeof(creq), crsp, sizeof(crsp), NULL);
		bzero(&fp_enroll, sizeof(fp_enroll));
	}

	uint32_t used_mask = 0;
	for (uint32_t i = 0; i < fp_ids.count; i++) {
		if (fp_ids.items[i].slot_id >= 1u && fp_ids.items[i].slot_id <= 5u) {
			used_mask |= (1u << fp_ids.items[i].slot_id);
		}
	}
	uint32_t free_slot = 0;
	for (uint32_t sl = 1u; sl <= ANNIBALE_FP_MAX_IDENTITIES; sl++) {
		if ((used_mask & (1u << sl)) == 0) {
			free_slot = sl;
			break;
		}
	}
	if (free_slot == 0) {
		return ENOSPC;
	}

	/* 1. pre_enroll_ver (cmd 336 v1: req=8, rsp=20 -> challenge at +8). */
	uint8_t preq[8] = { 0 }, prsp[20] = { 0 };
	int32_t st = -1;
	fp_put_le32(preq + 4, 1u);
	err = fp_ta_cmd(QFP_CMD_PRE_ENROLL_VER, preq, sizeof(preq), prsp, sizeof(prsp), &st);
	eb->ta_status = st;
	if (err != 0 || st != 0) {
		return err != 0 ? err : EPROTO;
	}
	uint64_t challenge = fp_le64(prsp + 8u);

	/* 2. Mint 80-byte Gatekeeper auth_token for uid=501 and verify_enroll_ver (cmd 338 v1). */
	uint8_t token[FP_AUTH_TOKEN_LEN] = { 0 };
	err = fp_gk_mint_auth_token(challenge, fp_ids.count == 0, token, &st);
	eb->ta_status = st;
	if (err != 0) {
		return err;
	}
	uint8_t vreq[88] = { 0 }, vrsp[12] = { 0 };
	fp_put_le32(vreq + 4, 1u);
	memcpy(vreq + 8, token, sizeof(token));
	err = fp_ta_cmd(QFP_CMD_VERIFY_ENROLL_VER, vreq, sizeof(vreq), vrsp, sizeof(vrsp), &st);
	eb->ta_status = st;
	if (err != 0 || st != 0) {
		return err != 0 ? err : EACCES;
	}

	/* 3. enroll_begin_ver (cmd 301 v1: req=136, rsp=96; +12 num_fingers=1, +16 enrollee, +53 fid). */
	uint8_t breq[136] = { 0 }, brsp[96] = { 0 };
	fp_put_le32(breq + 4, 1u);
	fp_put_le32(breq + 8, 0u);
	fp_put_le32(breq + 12, 1u);
	strlcpy((char *)(breq + 16), FP_ENROLLEE_ID_STR, 37u);
	snprintf((char *)(breq + 53), 16u, "%u", free_slot);
	err = fp_ta_cmd(QFP_CMD_ENROLL_BEGIN_VER, breq, sizeof(breq), brsp, sizeof(brsp), &st);
	eb->ta_status = st;
	if (err != 0 || st != 0) {
		return err != 0 ? err : EIO;
	}

	bzero(&fp_enroll, sizeof(fp_enroll));
	fp_enroll.active = true;
	fp_enroll.need_lift = false;
	fp_enroll.slot_id = free_slot;
	fp_enroll.challenge = challenge;
	fp_enroll.pending.slot_id = free_slot;
	fp_enroll.pending.uid = eb->uid != 0 ? eb->uid : FP_IOS_GK_UID;
	memcpy(fp_enroll.pending.uuid, eb->uuid, sizeof(fp_enroll.pending.uuid));
	static const uint8_t zero_uuid[16] = { 0 };
	if (memcmp(fp_enroll.pending.uuid, zero_uuid, 16u) == 0) {
		read_random(fp_enroll.pending.uuid, 16u);
		fp_enroll.pending.uuid[6] = (fp_enroll.pending.uuid[6] & 0x0fu) | 0x40u;
		fp_enroll.pending.uuid[8] = (fp_enroll.pending.uuid[8] & 0x3fu) | 0x80u;
		memcpy(eb->uuid, fp_enroll.pending.uuid, 16u);
	}
	if (eb->name[0] != '\0') {
		strlcpy(fp_enroll.pending.name, eb->name, sizeof(fp_enroll.pending.name));
	} else {
		snprintf(fp_enroll.pending.name, sizeof(fp_enroll.pending.name), "Finger %u", free_slot);
	}
	eb->slot_id_out = free_slot;
	printf("annibale-fp: enroll_begin slot=%u uid=%u\n", free_slot, fp_enroll.pending.uid);
	return 0;
}

static int
fp_ioctl_enroll_step(struct annibale_fp_enroll_step *es, uint32_t cancel_snap)
{
	if (!fp_enroll.active || !fp_fw_opened) {
		return EINVAL;
	}
	int err = 0;
	if (es->wait_finger != 0) {
		if (fp_enroll.need_lift) {
			err = fp_wait_fod_state(false, es->timeout_ms, cancel_snap);
			if (err != 0) {
				return err;
			}
			fp_enroll.need_lift = false;
		}
		err = fp_wait_fod_state(true, es->timeout_ms, cancel_snap);
		if (err != 0) {
			return err;
		}
	}
	err = fp_settle_fod_impl(35u, cancel_snap, &fp_lock, &fp_cancel_gen, &fp_stopping);
	if (err != 0) {
		return err;
	}

	uint8_t creq[56] = { 0 };
	uint8_t *crsp = kalloc_data(276u, Z_WAITOK | Z_ZERO);
	if (crsp == NULL) {
		return ENOMEM;
	}

	uint32_t touch_id = 0, px = 0, py = 0;
	int32_t st = -1;
	int8_t cap_code = 0, sub_code = 0;
	uint8_t pct = 0, rem = 0;
	unsigned steps_run = 0;
	/* Retry up to 3 scans within one sustained press if finger pad is still held down after cap == -2. */
	for (unsigned hold_try = 0; hold_try < 3u; hold_try++) {
		if (hold_try > 0 &&
		    fp_settle_fod_impl(25u, cancel_snap, &fp_lock, &fp_cancel_gen, &fp_stopping) != 0) {
			break;
		}
		touch_id = ++fp_touch_id_seq;
		px = os_atomic_load(&fp_fod_px, relaxed);
		py = os_atomic_load(&fp_fod_py, relaxed);
		bool tried_inject = false;
		for (unsigned step = 0; step < 64u; step++) {
			if (os_atomic_load(&fp_cancel_gen, acquire) != cancel_snap) {
				fp_send_touch_up(touch_id, px, py);
				kfree_data(crsp, 276u);
				return ECANCELED;
			}
			bool down_now = (os_atomic_load(&fp_fod_down, acquire) != 0);
			if (down_now) {
				px = os_atomic_load(&fp_fod_px, relaxed);
				py = os_atomic_load(&fp_fod_py, relaxed);
			}
			uint32_t tstate = (step == 0) ? 1u : (down_now ? 2u : 0u);
			bzero(creq, sizeof(creq));
			bzero(crsp, 276u);
			fp_put_le32(creq + 4u, 2u);
			fp_put_le32(creq + 8u, 1u);
			fp_pack_touch_event(creq + 16u, touch_id, tstate, px, py, fp_now_ms());
			err = fp_ta_cmd(QFP_CMD_ENROLL_CAPTURE_VER, creq, sizeof(creq), crsp, 276u, &st);
			steps_run = step + 1u;
			if (err != 0 || st != 0) {
				break;
			}
			const uint8_t *er = crsp + 8u;
			cap_code = (int8_t)er[0];
			sub_code = (int8_t)er[1];
			pct = er[2];
			rem = er[4];
			uint32_t cont = fp_le32(er + 8u);
			if (fp_enroll.initial_steps == 0 && rem > 0) {
				fp_enroll.initial_steps = (uint32_t)rem + 1u;
			}
			if (cont == 0) {
				if (cap_code == 0 && sub_code == 0 && !tried_inject) {
					tried_inject = true;
					continue;
				}
				break;
			}
		}
		fp_send_touch_up(touch_id, px, py);
		if (err == 0 && st == 0 && cap_code < 0) {
			const uint8_t *dl = crsp + 20u;
			printf("annibale-fp: enroll_rej try=%u steps=%u px=(%u,%u) cap=%d sub=%d dl=%02x%02x%02x%02x:%02x%02x%02x%02x\n",
			    hold_try, steps_run, px, py, (int)cap_code, (int)sub_code,
			    dl[0], dl[1], dl[2], dl[3], dl[16], dl[17], dl[18], dl[19]);
			if (cap_code == -2 && hold_try < 2u && os_atomic_load(&fp_fod_down, acquire) != 0) {
				continue;
			}
			fp_log_ta_diag(&fp_ta, "enroll_rej");
		}
		break;
	}
	kfree_data(crsp, 276u);

	fp_enroll.need_lift = true;
	es->ta_status = st;
	es->capture_code = (int32_t)cap_code;
	es->steps_remaining = rem;
	es->total_steps = fp_enroll.initial_steps != 0 ? fp_enroll.initial_steps : 16u;
	es->done = 0;
	es->committed = 0;

	if (err != 0) {
		return err;
	}
	if (st != 0) {
		return 0;
	}
	/* fingerpr_ann 0x17fd0c: er[0] == 2 on accepted step (pct < 100), er[0] == 1 when complete (pct >= 100). */
	if (cap_code == 1 || (cap_code == 2 && (rem == 0 || pct >= 100u))) {
		/* Commit enrolled template to SFS database and revoke live biometric tokens. */
		uint8_t mreq[16] = { 0 }, mrsp[12] = { 0 };
		int32_t mst = -1;
		fp_put_le32(mreq + 4, 1u);
		err = fp_ta_cmd(QFP_CMD_ENROLL_COMMIT_VER, mreq, sizeof(mreq), mrsp, sizeof(mrsp), &mst);
		es->ta_status = mst;
		uint8_t ereq[8] = { 0 }, ersp[12] = { 0 };
		fp_put_le32(ereq + 4, 1u);
		(void)fp_ta_cmd(QFP_CMD_POST_ENROLL_VER, ereq, sizeof(ereq), ersp, sizeof(ersp), NULL);
		(void)annibale_qtee_vfs_flush_apfs();

		if (err == 0 && mst == 0) {
			if (fp_ids.count < ANNIBALE_FP_MAX_IDENTITIES) {
				fp_ids.items[fp_ids.count++] = fp_enroll.pending;
				(void)fp_ids_save();
			}
			(void)fp_sync_ta_enrollee(NULL, NULL);
			MiniAppleKeyStoreDropBioUnlock();
			MiniAppleCredentialManagerClearAllBiometry();
			es->done = 1u;
			es->committed = 1u;
		}
		bzero(&fp_enroll, sizeof(fp_enroll));
	}
	printf("annibale-fp: enroll_step st=%d cap=%d sub=%d pct=%u rem=%u/%u done=%u\n",
	    es->ta_status, es->capture_code, (int)sub_code, pct, es->steps_remaining, es->total_steps, es->done);
	return err;
}

static int
fp_ioctl_match(struct annibale_fp_match_req *mr, bool caller_is_bkd, uint32_t cancel_snap)
{
	mr->bio_unlock_armed = 0;
	mr->acm_granted = 0;
	mr->match_status = 0;

	if ((mr->for_unlock != 0 || mr->for_credential_set != 0) && !caller_is_bkd) {
		return EPERM;
	}
	(void)annibale_qtee_vfs_load_apfs();
	fp_ids_load_once();
	if (fp_ids.count == 0 && !fp_fw_opened) {
		return ENOENT;
	}
	int err = fp_ensure_session_ready(NULL);
	if (err != 0) {
		return err;
	}
	if (fp_ids.count == 0) {
		return ENOENT;
	}
	if (mr->wait_finger == 2u) {
		return 0;
	}
	if (mr->wait_finger != 0) {
		int werr = fp_wait_fod_state(true, mr->timeout_ms, cancel_snap);
		if (werr != 0) {
			return werr;
		}
	}
	err = fp_settle_fod_impl(35u, cancel_snap, &fp_lock, &fp_cancel_gen, &fp_stopping);
	if (err != 0) {
		return err;
	}

	uint8_t ireq[224] = { 0 };
	uint8_t *irsp = kalloc_data(1016u, Z_WAITOK | Z_ZERO);
	if (irsp == NULL) {
		return ENOMEM;
	}

	uint32_t touch_id = 0, px = 0, py = 0;
	int32_t st = -1;
	int32_t match_st = 0;
	char matched_fid[16] = { 0 };
	for (unsigned hold_try = 0; hold_try < 3u; hold_try++) {
		if (hold_try > 0 &&
		    fp_settle_fod_impl(25u, cancel_snap, &fp_lock, &fp_cancel_gen, &fp_stopping) != 0) {
			break;
		}
		touch_id = ++fp_touch_id_seq;
		px = os_atomic_load(&fp_fod_px, relaxed);
		py = os_atomic_load(&fp_fod_py, relaxed);
		for (unsigned step = 0; step < 64u; step++) {
			if (os_atomic_load(&fp_cancel_gen, acquire) != cancel_snap) {
				uint8_t xreq[8] = { 0 }, xrsp[12] = { 0 };
				fp_put_le32(xreq + 4, 1u);
				(void)fp_ta_cmd(QFP_CMD_IDENTIFY_CANCEL_VER, xreq, sizeof(xreq), xrsp, sizeof(xrsp), NULL);
				fp_send_touch_up(touch_id, px, py);
				kfree_data(irsp, 1016u);
				return ECANCELED;
			}
			bool down_now = (os_atomic_load(&fp_fod_down, acquire) != 0);
			if (down_now) {
				px = os_atomic_load(&fp_fod_px, relaxed);
				py = os_atomic_load(&fp_fod_py, relaxed);
			}
			uint32_t tstate = (step == 0) ? 1u : (down_now ? 2u : 0u);
			bzero(ireq, sizeof(ireq));
			bzero(irsp, 1016u);
			fp_put_le32(ireq + 4u, 2u);
			strlcpy((char *)(ireq + 80u), FP_ENROLLEE_ID_STR, 37u);
			fp_put_le32(ireq + 132u, 1u);
			fp_pack_touch_event(ireq + 136u, touch_id, tstate, px, py, fp_now_ms());
			err = fp_ta_cmd(QFP_CMD_IDENTIFY_CAPTURE_VER, ireq, sizeof(ireq), irsp, 1016u, &st);
			if (err != 0 || st != 0) {
				break;
			}
			const uint8_t *mres = irsp + 8u;
			match_st = (int32_t)fp_le32(mres + 0);
			uint32_t cont = fp_le32(mres + 388u);
			if (match_st == 1) {
				memcpy(matched_fid, mres + 41u, 15u);
				matched_fid[15] = '\0';
				break;
			}
			if (cont == 0) {
				break;
			}
		}
		fp_send_touch_up(touch_id, px, py);
		if (err == 0 && st == 0 && (match_st == 0 || match_st == -2 || match_st == -100) &&
		    os_atomic_load(&fp_fod_down, acquire) != 0) {
			continue;
		}
		break;
	}
	kfree_data(irsp, 1016u);

	mr->ta_status = st;
	if (err != 0) {
		return err;
	}
	if (st != 0 || match_st != 1) {
		/* fingerpr_ann 0x111608: match_st == -1 is an actual mismatch; 0/-2/-100 are partial/early-lift. */
		mr->match_status = (st == 0 && match_st == -1) ? -1 : 0;
		printf("annibale-fp: match no-hit st=%d mres=%d\n", st, match_st);
		return 0;
	}

	uint32_t slot = (matched_fid[0] >= '1' && matched_fid[0] <= '5' && matched_fid[1] == '\0') ?
	    (uint32_t)(matched_fid[0] - '0') : 0;
	const struct annibale_fp_identity_rec *hit = NULL;
	for (uint32_t i = 0; i < fp_ids.count; i++) {
		if (fp_ids.items[i].slot_id == slot &&
		    (mr->uid == 0 || mr->uid == 0xffffffffu || mr->uid == fp_ids.items[i].uid)) {
			hit = &fp_ids.items[i];
			break;
		}
	}
	if (hit == NULL) {
		mr->match_status = -1;
		return 0;
	}

	mr->match_status = 1;
	mr->matched = *hit;

	/* Kernel-internal biometric policy grant (only reachable on real TA match + biometrickitd). */
	if (caller_is_bkd) {
		if (mr->for_unlock != 0) {
			if (MiniAppleKeyStoreArmBioUnlock(FP_BIO_UNLOCK_TTL_SEC)) {
				mr->bio_unlock_armed = 1u;
			}
		}
		if (mr->for_credential_set != 0 && mr->acm_context_len > 0 &&
		    mr->acm_context_len <= sizeof(mr->acm_context)) {
			if (MiniAppleCredentialManagerGrantBiometry(mr->acm_context, mr->acm_context_len)) {
				mr->acm_granted = 1u;
			}
		}
	}
	printf("annibale-fp: match slot=%u unlock=%u acm=%u\n", slot, mr->bio_unlock_armed, mr->acm_granted);
	return 0;
}

static int
fp_ioctl_delete(struct annibale_fp_delete_req *dr)
{
	int err = fp_ensure_session_ready(NULL);
	if (err != 0) {
		return err;
	}
	int32_t st = 0;

	if (dr->mode == ANNIBALE_FP_DELETE_ALL) {
		uint8_t req[48] = { 0 }, rsp[12] = { 0 };
		fp_put_le32(req + 4, 1u);
		strlcpy((char *)(req + 8), FP_ENROLLEE_ID_STR, 37u);
		err = fp_ta_cmd(QFP_CMD_DELETE_ENROLLEE_VER, req, sizeof(req), rsp, sizeof(rsp), &st);
		fp_ids.count = 0;
		bzero(fp_ids.items, sizeof(fp_ids.items));
	} else {
		for (uint32_t i = 0; i < fp_ids.count;) {
			const struct annibale_fp_identity_rec *it = &fp_ids.items[i];
			bool match = (dr->mode == ANNIBALE_FP_DELETE_BY_UUID && memcmp(it->uuid, dr->uuid, 16u) == 0) ||
			    (dr->mode == ANNIBALE_FP_DELETE_BY_SLOT && it->slot_id == dr->slot_id) ||
			    (dr->mode == ANNIBALE_FP_DELETE_ALL_UID && it->uid == dr->uid);
			if (!match) {
				i++;
				continue;
			}
			uint8_t req[64] = { 0 }, rsp[12] = { 0 };
			fp_put_le32(req + 4, 1u);
			strlcpy((char *)(req + 8), FP_ENROLLEE_ID_STR, 37u);
			snprintf((char *)(req + 45), 16u, "%u", it->slot_id);
			err = fp_ta_cmd(QFP_CMD_DELETE_FINGER_VER, req, sizeof(req), rsp, sizeof(rsp), &st);
			for (uint32_t j = i + 1u; j < fp_ids.count; j++) {
				fp_ids.items[j - 1u] = fp_ids.items[j];
			}
			fp_ids.count--;
		}
	}

	dr->ta_status = st;
	(void)annibale_qtee_vfs_flush_apfs();
	(void)fp_ids_save();
	(void)fp_sync_ta_enrollee(NULL, NULL);
	MiniAppleKeyStoreDropBioUnlock();
	MiniAppleCredentialManagerClearAllBiometry();
	return err;
}

static int
fp_ioctl_token_test(struct annibale_fp_token_test *tt)
{
	bzero(tt, sizeof(*tt));
	int err = fp_ensure_session_ready(NULL);
	if (err != 0) {
		return err;
	}
	err = fp_km_ensure_shared_key(&tt->hmac_share_status, &tt->enc_key_status);
	if (err != 0) {
		return err;
	}

	uint8_t greq[8] = { 0 }, grsp[20] = { 0 };
	fp_put_le32(greq + 4, 1u);
	err = fp_ta_cmd(QFP_CMD_GENERATE_CHALLENGE, greq, sizeof(greq), grsp, sizeof(grsp),
	    &tt->gen_challenge_status);
	if (err != 0 || tt->gen_challenge_status != 0) {
		return err != 0 ? err : EPROTO;
	}
	tt->challenge = fp_le64(grsp + 8u);

	uint8_t token[FP_AUTH_TOKEN_LEN] = { 0 };
	err = fp_gk_mint_auth_token(tt->challenge, fp_ids.count == 0, token, &tt->gk_status);
	tt->gk_sid = fp_gk_rec.sid;
	if (err == 0) {
		uint8_t vreq[88] = { 0 }, vrsp[12] = { 0 };
		fp_put_le32(vreq + 4, 1u);
		memcpy(vreq + 8, token, sizeof(token));
		err = fp_ta_cmd(QFP_CMD_VERIFY_AUTH_TOKEN, vreq, sizeof(vreq), vrsp, sizeof(vrsp),
		    &tt->verify_auth_status);
	}

	uint8_t rreq[16] = { 0 }, rrsp[12] = { 0 };
	fp_put_le32(rreq + 4, 1u);
	fp_put_le64(rreq + 8, tt->challenge);
	(void)fp_ta_cmd(QFP_CMD_REVOKE_CHALLENGE, rreq, sizeof(rreq), rrsp, sizeof(rrsp), &tt->revoke_status);
	return err;
}

static int
fp_ioctl(__unused dev_t dev, u_long command, caddr_t data, __unused int flags, __unused struct proc *p)
{
	void *raw = (void *)data;
	/* Lock-free / non-blocking control commands that may arrive while an enrollment or match waits. */
	if (command == ANNIBALE_FP_IOC_GET_STATUS) {
		struct annibale_fp_status st = {};
		st.version          = ANNIBALE_FP_ABI_VERSION;
		st.powered          = os_atomic_load(&fp_hw_powered, acquire);
		st.fw_open          = fp_fw_opened ? 1u : 0u;
		st.km_ready         = fp_km_hmac_ready ? 1u : 0u;
		st.gk_ready         = fp_gk_loaded ? 1u : 0u;
		st.panel_on         = os_atomic_load(&fp_panel_state, acquire);
		st.fod_down         = os_atomic_load(&fp_fod_down, acquire);
		st.fod_px           = os_atomic_load(&fp_fod_px, relaxed);
		st.fod_py           = os_atomic_load(&fp_fod_py, relaxed);
		st.identity_count   = fp_ids.count;
		st.active_op        = fp_active_op;
		st.last_ta_status   = fp_last_ta_status;
		st.last_errno       = fp_last_errno;
		st.chip_id          = fp_chip_id;
		st.gk_sid           = fp_gk_rec.sid;
		st.authenticator_id = fp_authenticator_id;
		(void)fp_hw_map_once();
		fp_hw_snapshot_gpios(&st);
		memcpy(data, &st, sizeof(st));
		return 0;
	}
	if (command == ANNIBALE_FP_IOC_CANCEL) {
		os_atomic_add(&fp_cancel_gen, 1u, seq_cst);
		wakeup(&fp_wait_chan);
		lck_mtx_lock(&fp_lock);
		if (!fp_op_busy && (fp_enroll.active || os_atomic_load(&fp_hw_powered, acquire) != 0)) {
			fp_op_busy = true;
			lck_mtx_unlock(&fp_lock);
			fp_session_power_off();
			lck_mtx_lock(&fp_lock);
			fp_release_op_locked();
		}
		lck_mtx_unlock(&fp_lock);
		return 0;
	}
	if (command == ANNIBALE_FP_IOC_DROP_UNLOCK) {
		MiniAppleKeyStoreDropBioUnlock();
		MiniAppleCredentialManagerClearAllBiometry();
		return 0;
	}
	if (command == ANNIBALE_FP_IOC_DISPLAY_STATE) {
		uint32_t on = *(uint32_t *)raw;
		annibale_fp_panel(on != 0);
		return 0;
	}

	bool caller_is_bkd = fp_caller_is_biometrickitd();
	uint32_t op_kind = (command == ANNIBALE_FP_IOC_ENROLL_BEGIN || command == ANNIBALE_FP_IOC_ENROLL_STEP) ?
	    ANNIBALE_FP_OP_ENROLL :
	    (command == ANNIBALE_FP_IOC_MATCH) ? ANNIBALE_FP_OP_MATCH :
	    (command == ANNIBALE_FP_IOC_WAIT_FINGER) ? ANNIBALE_FP_OP_DETECT : ANNIBALE_FP_OP_IDLE;

	uint32_t cancel_snap = 0;
	lck_mtx_lock(&fp_lock);
	int err = fp_acquire_op_locked(op_kind, &cancel_snap);
	lck_mtx_unlock(&fp_lock);
	if (err != 0) {
		return err;
	}

	switch (command) {
	case ANNIBALE_FP_IOC_PROBE: {
		struct annibale_fp_probe_res pr = {};
		err = fp_ensure_session_ready(&pr);
		memcpy(data, &pr, sizeof(pr));
		break;
	}
	case ANNIBALE_FP_IOC_TOKEN_TEST:
		err = fp_ioctl_token_test((struct annibale_fp_token_test *)raw);
		break;
	case ANNIBALE_FP_IOC_LIST: {
		struct annibale_fp_list *lst = (struct annibale_fp_list *)raw;
		bzero(lst, sizeof(*lst));
		(void)annibale_qtee_vfs_load_apfs();
		fp_ids_load_once();
		if (fp_fw_opened) {
			(void)fp_sync_ta_enrollee(NULL, NULL);
		}
		lst->count = fp_ids.count;
		memcpy(lst->items, fp_ids.items, sizeof(lst->items));
		break;
	}
	case ANNIBALE_FP_IOC_ENROLL_BEGIN:
		err = fp_ioctl_enroll_begin((struct annibale_fp_enroll_begin *)raw);
		break;
	case ANNIBALE_FP_IOC_ENROLL_STEP:
		err = fp_ioctl_enroll_step((struct annibale_fp_enroll_step *)raw, cancel_snap);
		break;
	case ANNIBALE_FP_IOC_MATCH:
		err = fp_ioctl_match((struct annibale_fp_match_req *)raw, caller_is_bkd, cancel_snap);
		break;
	case ANNIBALE_FP_IOC_DELETE:
		err = fp_ioctl_delete((struct annibale_fp_delete_req *)raw);
		break;
	case ANNIBALE_FP_IOC_WAIT_FINGER: {
		uint32_t timeout_ms = *(uint32_t *)raw;
		err = fp_wait_fod_state(true, timeout_ms, cancel_snap);
		*(uint32_t *)raw = (err == 0) ? 1u : 0u;
		break;
	}
	default:
		err = ENOTTY;
		break;
	}

	fp_last_errno = err;
	const struct annibale_fp_match_req *mreq = (command == ANNIBALE_FP_IOC_MATCH) ?
	    (const struct annibale_fp_match_req *)raw : NULL;
	bool match_done = (mreq != NULL) && mreq->wait_finger != 2u &&
	    (!caller_is_bkd || (mreq->for_unlock != 0 && mreq->match_status == 1));
	bool power_down_now = (os_atomic_load(&fp_panel_state, acquire) == 0) ||
	    (!fp_enroll.active && (command == ANNIBALE_FP_IOC_PROBE ||
	    command == ANNIBALE_FP_IOC_TOKEN_TEST || match_done ||
	    command == ANNIBALE_FP_IOC_DELETE || command == ANNIBALE_FP_IOC_ENROLL_STEP));
	if (power_down_now && os_atomic_load(&fp_hw_powered, acquire) != 0) {
		fp_session_power_off();
	}

	lck_mtx_lock(&fp_lock);
	fp_release_op_locked();
	lck_mtx_unlock(&fp_lock);
	return err;
}

static const struct cdevsw fp_cdevsw = {
	.d_open     = fp_open,
	.d_close    = fp_close,
	.d_read     = eno_rdwrt,
	.d_write    = eno_rdwrt,
	.d_ioctl    = fp_ioctl,
	.d_stop     = eno_stop,
	.d_reset    = eno_reset,
	.d_select   = eno_select,
	.d_mmap     = eno_mmap,
	.d_strategy = eno_strat,
	.d_type     = 0,
};

void
annibale_fp_init(void)
{
	uint32_t mesa = 0;

	(void)PE_parse_boot_argn("mesa", &mesa, sizeof(mesa));
	if (!annibale_platform_is_annibale() || mesa == 0) {
		return;
	}
	int major = cdevsw_add(-1, &fp_cdevsw);
	if (major < 0) {
		printf("annibale-fp: cdevsw_add failed\n");
		return;
	}
	if (devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0600, "annibale-fp") == NULL) {
		(void)cdevsw_remove(major, &fp_cdevsw);
		printf("annibale-fp: devfs_make_node failed\n");
		return;
	}
	fp_initialized = true;
	printf("annibale-fp: registered %s (mode 0600, rails passive until session)\n", ANNIBALE_FP_DEVICE);
}

void
annibale_fp_stop(void)
{
	if (!fp_initialized) {
		return;
	}
	fp_stopping = true;
	os_atomic_add(&fp_cancel_gen, 1u, seq_cst);
	wakeup(&fp_wait_chan);

	lck_mtx_lock(&fp_lock);
	struct timespec ts = { .tv_sec = 0, .tv_nsec = 500000000L };
	while (fp_op_busy) {
		if (msleep(&fp_busy_wait_chan, &fp_lock, PZERO, "annibale-fp-stop", &ts) == EWOULDBLOCK) {
			break;
		}
	}
	fp_op_busy = true;
	lck_mtx_unlock(&fp_lock);

	fp_ta_teardown();
}

void
annibale_fp_quiesce(void)
{
	fp_hw_quiesce_raw();
}
