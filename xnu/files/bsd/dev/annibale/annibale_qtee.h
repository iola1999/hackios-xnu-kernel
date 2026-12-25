/*
 * annibale_qtee.h - SM8750 QTEE ShmBridge, SMCInvoke transport, QSEE listeners
 * (RPMB 0x2000, FS 0x0a, TIME 0x0b), CPFM (qwes TA, UID 119) client, and
 * QSEEComCompat (UID 122) legacy TA loader / session transport.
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

/* Active legacy QSEE TA handle opened through CQSEEComCompatAppLoader (UID 122). */
struct annibale_qtee_compat_app {
	uint32_t obj;
	uint32_t arch_type;     /* 1 = 32-bit, 2 = 64-bit */
	uint16_t rgn_slot;      /* 0 = builtin, >= 1 = cached external ShmBridge slot */
	bool     is_external;
};

/* Open an embedded/already-loaded legacy QSEE TA (e.g. "keymaster64") via UID 122 op=2 (lookup). */
int annibale_qtee_compat_open_builtin(const char *app_name, struct annibale_qtee_compat_app *app_out);

/*
 * Assemble a split MBN TA ("image/<fw_base>.mdt" + ".b00"..".bNN") from the modem FAT16
 * partition into a ShmBridge region and load it via UID 122 op=0 (loadFromRegion).
 */
int annibale_qtee_compat_open_split_fw(const char *fw_base, const char *app_name,
    struct annibale_qtee_compat_app *app_out);

/*
 * Send a synchronous command buffer to an open legacy QSEE TA (ICompatApp op=0, counts=0x0424)
 * and flush any dirty QTEE FS listener overlays to APFS after dropping qtee_lock.
 */
int annibale_qtee_compat_send(const struct annibale_qtee_compat_app *app,
    const void *req, size_t req_len, void *rsp, size_t rsp_len);

/* Disconnect (builtin, op=1) or unload (external, op=2) and release an ICompatApp handle. */
void annibale_qtee_compat_close(struct annibale_qtee_compat_app *app);

/* Load persisted APFS fingerprint SFS and /persist/fingerprint copy-on-write overlays into QTEE VFS. */
int annibale_qtee_vfs_load_apfs(void);

/* Flush any dirty QTEE VFS fingerprint SFS or /persist/fingerprint overlay state to APFS. */
int annibale_qtee_vfs_flush_apfs(void);

/* Returns true when all 4 /persist/fingerprint/meta/bge_00000{0,1,2,3}00.dat matrices exist in QTEE VFS. */
bool annibale_qtee_vfs_has_bge_bins(void);

#endif /* _ANNIBALE_QTEE_H_ */
