/*
 * annibale_qtee.h - SM8750 QTEE ShmBridge, SMCInvoke transport, QSEE listeners
 * (RPMB 0x2000, FS 0x0a, TIME 0x0b), and CPFM (qwes TA, UID 119) client.
 */

#ifndef _ANNIBALE_QTEE_H_
#define _ANNIBALE_QTEE_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Initialize QTEE ShmBridge, listeners, embedded qwes TA, and CPFM handle. */
int annibale_qtee_init(void);

/* Returns true once CPFM handle is open and ready to service requests. */
bool annibale_qtee_ready(void);

/*
 * Invoke CPFM CheckSecured (is_secure=true, op=4) or CheckFeatureIds
 * (is_secure=false, op=7) with QTEE busy retry semantics.
 * Returns 0 on QTEE OBJECT_OK, positive QTEE error code, or negative errno.
 */
int annibale_qtee_pfm_check(bool is_secure, const uint8_t *req, size_t req_len,
    uint8_t *resp_out, size_t resp_cap, size_t *resp_len_out);

enum annibale_qtee_nfc_owner {
	ANNIBALE_QTEE_NFC_UNKNOWN = 0,
	ANNIBALE_QTEE_NFC_AP = 1,
	ANNIBALE_QTEE_NFC_SECURE = 2,
};

struct annibale_qtee_nfc_result {
	enum annibale_qtee_nfc_owner owner;
	int32_t  transport_err;
	int32_t  open_res;
	int32_t  invoke_res;
	uint32_t raw_len;
	uint32_t sec_state;
};

/*
 * Read-only N0 NFC security-zone ownership query (UID 0x108, op 1, dev 0x506).
 * Decoupled from /persist VFS seeding and QSEE listeners. Strictly fail-closed:
 * only (transport_err==0, open_res==0, invoke_res==0, raw_len==1, sec_state==0)
 * returns ANNIBALE_QTEE_NFC_AP.
 */
enum annibale_qtee_nfc_owner annibale_qtee_nfc_secure_check(struct annibale_qtee_nfc_result *res_out);

#endif /* _ANNIBALE_QTEE_H_ */
