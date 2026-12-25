/*
 * annibale_fp.h - Qualcomm QFS4008 ultrasonic under-display fingerprint driver ABI
 * for REDMI K90 (annibale, SM8750): /dev/annibale-fp (mode 0600, root:wheel, mesa=1).
 */

#ifndef _SYS_ANNIBALE_FP_H_
#define _SYS_ANNIBALE_FP_H_

#include <stdbool.h>
#include <stdint.h>
#include <sys/ioccom.h>

#define ANNIBALE_FP_DEVICE              "/dev/annibale-fp"
#define ANNIBALE_FP_ABI_VERSION         1u
#define ANNIBALE_FP_MAX_IDENTITIES      5u
#define ANNIBALE_FP_MAX_ACM_CTX         64u

/* Calibrated FOD ultrasonic target box on 1156 x 2510 panel (TEAV=0,479,1817,675,1999). */
#define ANNIBALE_FP_PANEL_W             1156u
#define ANNIBALE_FP_PANEL_H             2510u
#define ANNIBALE_FP_FOD_X0              479u
#define ANNIBALE_FP_FOD_Y0              1817u
#define ANNIBALE_FP_FOD_X1              675u
#define ANNIBALE_FP_FOD_Y1              1999u
#define ANNIBALE_FP_FOD_PAD_PX          20u

static inline void
annibale_fp_norm_to_px(uint32_t x_norm, uint32_t y_norm, uint32_t *px_out, uint32_t *py_out)
{
	uint32_t xn = x_norm > 65535u ? 65535u : x_norm;
	uint32_t yn = y_norm > 65535u ? 65535u : y_norm;
	*px_out = (uint32_t)(((uint64_t)xn * ANNIBALE_FP_PANEL_W) / 65535ULL);
	*py_out = (uint32_t)(((uint64_t)yn * ANNIBALE_FP_PANEL_H) / 65535ULL);
}

static inline bool
annibale_fp_px_in_fod_box(uint32_t px, uint32_t py)
{
	return px >= (ANNIBALE_FP_FOD_X0 - ANNIBALE_FP_FOD_PAD_PX) &&
	    px <= (ANNIBALE_FP_FOD_X1 + ANNIBALE_FP_FOD_PAD_PX) &&
	    py >= (ANNIBALE_FP_FOD_Y0 - ANNIBALE_FP_FOD_PAD_PX) &&
	    py <= (ANNIBALE_FP_FOD_Y1 + ANNIBALE_FP_FOD_PAD_PX);
}

enum annibale_fp_op {
	ANNIBALE_FP_OP_IDLE   = 0u,
	ANNIBALE_FP_OP_ENROLL = 1u,
	ANNIBALE_FP_OP_MATCH  = 2u,
	ANNIBALE_FP_OP_DETECT = 3u,
};

struct annibale_fp_identity_rec {
	uint32_t slot_id;       /* 1..5 -> fingerpr_ann finger_id string "1".."5" */
	uint32_t uid;           /* iOS user ID (e.g. 501) */
	uint8_t  uuid[16];      /* BiometricKitIdentity UUID */
	char     name[64];      /* User-visible finger name */
};

struct annibale_fp_status {
	uint32_t version;
	uint32_t powered;
	uint32_t fw_open;
	uint32_t km_ready;
	uint32_t gk_ready;
	uint32_t panel_on;
	uint32_t fod_down;
	uint32_t fod_px;
	uint32_t fod_py;
	uint32_t gpio164_cfg;
	uint32_t gpio164_io;
	uint32_t gpio85_cfg;
	uint32_t gpio85_io;
	uint32_t identity_count;
	uint32_t active_op;
	int32_t  last_ta_status;
	int32_t  last_errno;
	uint32_t reserved;
	uint64_t chip_id;
	uint64_t gk_sid;
	uint64_t authenticator_id;
};

struct annibale_fp_probe_res {
	uint64_t fpapp_chip_id;
	uint64_t authenticator_id;
	uint32_t fpapp_ok;
	int32_t  open_fw_status;
	int32_t  bge_status;
	int32_t  enc_key_status;
	int32_t  storage_status;
	int32_t  retrieve_status;
	uint32_t ta_finger_count;
	uint32_t synced_identities;
};

struct annibale_fp_token_test {
	uint64_t challenge;
	uint64_t gk_sid;
	int32_t  hmac_share_status;
	int32_t  enc_key_status;
	int32_t  gk_status;
	int32_t  gen_challenge_status;
	int32_t  verify_auth_status;
	int32_t  revoke_status;
};

struct annibale_fp_list {
	uint32_t count;
	uint32_t reserved;
	struct annibale_fp_identity_rec items[ANNIBALE_FP_MAX_IDENTITIES];
};

struct annibale_fp_enroll_begin {
	uint32_t uid;
	uint8_t  uuid[16];
	char     name[64];
	uint32_t slot_id_out;
	int32_t  ta_status;
};

struct annibale_fp_enroll_step {
	uint32_t timeout_ms;
	uint32_t wait_finger;
	int32_t  ta_status;
	int32_t  capture_code;
	uint32_t steps_remaining;
	uint32_t total_steps;
	uint32_t done;
	uint32_t committed;
};

struct annibale_fp_match_req {
	uint32_t uid;                   /* 0xffffffffu = any user */
	uint32_t timeout_ms;
	uint32_t wait_finger;
	uint32_t for_unlock;
	uint32_t for_credential_set;
	uint32_t acm_context_len;
	uint8_t  acm_context[ANNIBALE_FP_MAX_ACM_CTX];
	int32_t  ta_status;
	int32_t  match_status;          /* 1 = match, -1 = no match, 0 = timeout/canceled */
	uint32_t bio_unlock_armed;
	uint32_t acm_granted;
	struct annibale_fp_identity_rec matched;
};

enum annibale_fp_delete_mode {
	ANNIBALE_FP_DELETE_BY_UUID = 0u,
	ANNIBALE_FP_DELETE_BY_SLOT = 1u,
	ANNIBALE_FP_DELETE_ALL_UID = 2u,
	ANNIBALE_FP_DELETE_ALL     = 3u,
};

struct annibale_fp_delete_req {
	uint32_t mode;
	uint32_t slot_id;
	uint32_t uid;
	uint8_t  uuid[16];
	int32_t  ta_status;
};

#define ANNIBALE_FP_IOC_GET_STATUS      _IOR('F', 1, struct annibale_fp_status)
#define ANNIBALE_FP_IOC_PROBE           _IOR('F', 2, struct annibale_fp_probe_res)
#define ANNIBALE_FP_IOC_TOKEN_TEST      _IOR('F', 3, struct annibale_fp_token_test)
#define ANNIBALE_FP_IOC_LIST            _IOR('F', 4, struct annibale_fp_list)
#define ANNIBALE_FP_IOC_ENROLL_BEGIN    _IOWR('F', 5, struct annibale_fp_enroll_begin)
#define ANNIBALE_FP_IOC_ENROLL_STEP     _IOWR('F', 6, struct annibale_fp_enroll_step)
#define ANNIBALE_FP_IOC_MATCH           _IOWR('F', 7, struct annibale_fp_match_req)
#define ANNIBALE_FP_IOC_CANCEL          _IO('F', 8)
#define ANNIBALE_FP_IOC_DELETE          _IOWR('F', 9, struct annibale_fp_delete_req)
#define ANNIBALE_FP_IOC_DISPLAY_STATE   _IOW('F', 10, uint32_t)
#define ANNIBALE_FP_IOC_DROP_UNLOCK     _IO('F', 11)
#define ANNIBALE_FP_IOC_WAIT_FINGER     _IOWR('F', 12, uint32_t)

#ifdef KERNEL
void annibale_fp_init(void);
void annibale_fp_panel(bool on);
void annibale_fp_notify_touch(uint32_t type, uint32_t finger, uint32_t x_norm, uint32_t y_norm);
void annibale_fp_stop(void);
void annibale_fp_quiesce(void);
#endif

#endif /* _SYS_ANNIBALE_FP_H_ */
