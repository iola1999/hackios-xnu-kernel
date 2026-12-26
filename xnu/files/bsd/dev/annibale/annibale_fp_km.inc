/*
 * annibale_fp_km.inc - SM8750 KeyMint keymaster64 QCBOR codec, HMAC key sharing,
 * isolated iOS Gatekeeper uid=501 enrollment/verification, and APFS identity store.
 *
 * Firmware-verified against SM8750 keymaster_a.img (sub_E154, 0x67578..0x67b78):
 *   - 0x205   GET_AUTH_TOKEN_KEY            (< 0x2101 legacy framing: req {0x205, 2})
 *   - 0x220e  KM_NEW_GET_HMAC_SHARING_PARAMS (>= 0x2101 CBOR: rsp {41: seed[32], 42: nonce[32]})
 *   - 0x220f  KM_NEW_COMPUTE_SHARING_HMAC   (>= 0x2101 CBOR: req {43: seed||nonce[64]})
 *   - 0x21001 GK_ENROLL                     (>= 0x2101 CBOR: req {3: 501, 8: secret[32]} -> {6: handle[58]})
 *   - 0x21002 GK_VERIFY                     (>= 0x2101 CBOR: req {3: 501, 4: chal, 6: h[58], 9: sec[32]})
 *   - 0x21003 GK_DELETE_USER                (>= 0x2101 CBOR: req {3: 501})
 *   (0x21004 GK_DELETE_ALL_USERS is strictly forbidden to preserve Android uid=0 credentials.)
 */

#ifndef _ANNIBALE_FP_KM_INC_
#define _ANNIBALE_FP_KM_INC_

#define FP_KM_CMD_GET_AUTH_TOKEN_KEY    0x00205u
#define FP_KM_CMD_GET_HMAC_PARAMS       0x0220eu
#define FP_KM_CMD_COMPUTE_HMAC          0x0220fu
#define FP_KM_CMD_GK_ENROLL             0x21001u
#define FP_KM_CMD_GK_VERIFY             0x21002u
#define FP_KM_CMD_GK_DELETE_USER        0x21003u

#define FP_IOS_GK_UID                   501u
#define FP_GK_SECRET_LEN                32u
#define FP_GK_HANDLE_LEN                58u
#define FP_AUTH_TOKEN_LEN               80u

#define FP_GK_RECORD_MAGIC              0x314b4746u /* 'FGK1' */
#define FP_ID_RECORD_MAGIC              0x31444946u /* 'FID1' */

#define FP_GK_FILE_PATH                 "/private/var/annibale/fingerprint/gk_ios_501.bin"
#define FP_IDENTITIES_FILE_PATH         "/private/var/annibale/fingerprint/identities.bin"

struct fp_gk_record {
	uint32_t magic;
	uint32_t uid;
	uint64_t sid;
	uint8_t  secret[FP_GK_SECRET_LEN];
	uint8_t  handle[FP_GK_HANDLE_LEN];
	uint16_t reserved;
	uint32_t crc;
} __attribute__((packed));

struct fp_id_store {
	uint32_t magic;
	uint32_t count;
	struct annibale_fp_identity_rec items[ANNIBALE_FP_MAX_IDENTITIES];
	uint32_t crc;
} __attribute__((packed));

static inline uint32_t
fp_le32(const uint8_t *p)
{
	uint32_t v;
	memcpy(&v, p, sizeof(v));
	return v;
}

static inline uint64_t
fp_le64(const uint8_t *p)
{
	uint64_t v;
	memcpy(&v, p, sizeof(v));
	return v;
}

static inline void
fp_put_le32(uint8_t *p, uint32_t v)
{
	memcpy(p, &v, sizeof(v));
}

static inline void
fp_put_le64(uint8_t *p, uint64_t v)
{
	memcpy(p, &v, sizeof(v));
}

/* ---- Minimal definite & indefinite CBOR encoder / decoder ---- */

static size_t
fp_cbor_put_head(uint8_t *dst, size_t cap, uint8_t major, uint64_t val)
{
	uint8_t mt = (uint8_t)(major << 5);
	if (val < 24ULL) {
		if (cap < 1u) return 0;
		dst[0] = (uint8_t)(mt | (uint8_t)val);
		return 1u;
	}
	if (val <= 0xffULL) {
		if (cap < 2u) return 0;
		dst[0] = (uint8_t)(mt | 24u);
		dst[1] = (uint8_t)val;
		return 2u;
	}
	if (val <= 0xffffULL) {
		if (cap < 3u) return 0;
		dst[0] = (uint8_t)(mt | 25u);
		dst[1] = (uint8_t)(val >> 8);
		dst[2] = (uint8_t)val;
		return 3u;
	}
	if (val <= 0xffffffffULL) {
		if (cap < 5u) return 0;
		dst[0] = (uint8_t)(mt | 26u);
		dst[1] = (uint8_t)(val >> 24);
		dst[2] = (uint8_t)(val >> 16);
		dst[3] = (uint8_t)(val >> 8);
		dst[4] = (uint8_t)val;
		return 5u;
	}
	if (cap < 9u) return 0;
	dst[0] = (uint8_t)(mt | 27u);
	for (int i = 0; i < 8; i++) {
		dst[1 + i] = (uint8_t)(val >> (56 - 8 * i));
	}
	return 9u;
}

static size_t
fp_cbor_put_bstr(uint8_t *dst, size_t cap, const uint8_t *data, size_t len)
{
	size_t h = fp_cbor_put_head(dst, cap, 2u, len);
	if (h == 0 || cap - h < len) {
		return 0;
	}
	if (len > 0) {
		memcpy(dst + h, data, len);
	}
	return h + len;
}

static bool
fp_cbor_get_head(const uint8_t *buf, size_t len, size_t *off,
    uint8_t *major_out, uint64_t *val_out, bool *indef_out)
{
	if (*off >= len) {
		return false;
	}
	uint8_t b = buf[(*off)++];
	uint8_t ai = b & 0x1fu;
	*major_out = b >> 5;
	*indef_out = false;
	if (ai < 24u) {
		*val_out = ai;
		return true;
	}
	if (ai == 24u) {
		if (*off + 1u > len) return false;
		*val_out = buf[(*off)++];
		return true;
	}
	if (ai == 25u) {
		if (*off + 2u > len) return false;
		*val_out = ((uint64_t)buf[*off] << 8) | buf[*off + 1u];
		*off += 2u;
		return true;
	}
	if (ai == 26u) {
		if (*off + 4u > len) return false;
		*val_out = ((uint64_t)buf[*off] << 24) | ((uint64_t)buf[*off + 1u] << 16) |
		    ((uint64_t)buf[*off + 2u] << 8) | buf[*off + 3u];
		*off += 4u;
		return true;
	}
	if (ai == 27u) {
		if (*off + 8u > len) return false;
		uint64_t v = 0;
		for (int i = 0; i < 8; i++) {
			v = (v << 8) | buf[*off + (size_t)i];
		}
		*off += 8u;
		*val_out = v;
		return true;
	}
	if (ai == 31u) {
		*indef_out = true;
		*val_out = 0;
		return true;
	}
	return false;
}

static bool
fp_cbor_skip_item(const uint8_t *buf, size_t len, size_t *off, int depth)
{
	uint8_t major = 0;
	uint64_t val = 0;
	bool indef = false;

	if (depth > 8 || !fp_cbor_get_head(buf, len, off, &major, &val, &indef)) {
		return false;
	}
	if (major == 0u || major == 1u || major == 7u) {
		return !indef;
	}
	if (major == 2u || major == 3u) {
		if (indef || val > len - *off) return false;
		*off += (size_t)val;
		return true;
	}
	if (major == 4u || major == 5u) {
		uint64_t mult = (major == 5u) ? 2ULL : 1ULL;
		if (indef) {
			while (*off < len && buf[*off] != 0xffu) {
				for (uint64_t k = 0; k < mult; k++) {
					if (!fp_cbor_skip_item(buf, len, off, depth + 1)) return false;
				}
			}
			if (*off >= len || buf[*off] != 0xffu) return false;
			(*off)++;
			return true;
		}
		for (uint64_t i = 0; i < val * mult; i++) {
			if (!fp_cbor_skip_item(buf, len, off, depth + 1)) return false;
		}
		return true;
	}
	if (major == 6u) {
		return fp_cbor_skip_item(buf, len, off, depth + 1);
	}
	return false;
}

/* Unwrap >= 0x2101 KeyMint response header: i32 status (+0), u32 cbor_len (+4), cbor[cbor_len] (+8). */
static int32_t
fp_km_unwrap_cbor_rsp(const uint8_t *rsp, size_t rsp_cap, const uint8_t **cbor_out, size_t *cbor_len_out)
{
	if (rsp == NULL || rsp_cap < 8u) {
		return -1;
	}
	int32_t status = (int32_t)fp_le32(rsp);
	uint32_t clen = fp_le32(rsp + 4);
	if (status != 0) {
		return status;
	}
	if (clen > rsp_cap - 8u) {
		return -2;
	}
	*cbor_out = rsp + 8u;
	*cbor_len_out = clen;
	return 0;
}

static size_t
fp_km_encode_get_hmac_params(uint8_t *out, size_t cap)
{
	if (cap < 4u) return 0;
	fp_put_le32(out, FP_KM_CMD_GET_HMAC_PARAMS);
	return 4u;
}

static int32_t
fp_km_decode_hmac_params(const uint8_t *rsp, size_t rsp_cap, uint8_t seed[32], uint8_t nonce[32])
{
	const uint8_t *cbor = NULL;
	size_t clen = 0, off = 0;
	uint8_t major = 0;
	uint64_t pairs = 0;
	bool indef = false, got_seed = false, got_nonce = false;

	int32_t st = fp_km_unwrap_cbor_rsp(rsp, rsp_cap, &cbor, &clen);
	if (st != 0) return st;
	if (!fp_cbor_get_head(cbor, clen, &off, &major, &pairs, &indef) || major != 5u) {
		return -3;
	}
	for (uint64_t i = 0; indef ? (off < clen && cbor[off] != 0xffu) : (i < pairs); i++) {
		uint8_t km = 0, vm = 0;
		uint64_t key = 0, vlen = 0;
		bool ki = false, vi = false;
		if (!fp_cbor_get_head(cbor, clen, &off, &km, &key, &ki) || km != 0u || ki) return -3;
		if (key == 41u || key == 42u) {
			if (!fp_cbor_get_head(cbor, clen, &off, &vm, &vlen, &vi) ||
			    vm != 2u || vi || vlen != 32u || vlen > clen - off) {
				return -3;
			}
			memcpy(key == 41u ? seed : nonce, cbor + off, 32u);
			off += 32u;
			if (key == 41u) got_seed = true;
			else got_nonce = true;
		} else if (!fp_cbor_skip_item(cbor, clen, &off, 0)) {
			return -3;
		}
	}
	return (got_seed && got_nonce) ? 0 : -4;
}

static size_t
fp_km_encode_compute_hmac(const uint8_t seed[32], const uint8_t nonce[32], uint8_t *out, size_t cap)
{
	uint8_t concat[64];
	if (cap < 80u) return 0;
	memcpy(concat, seed, 32u);
	memcpy(concat + 32u, nonce, 32u);
	fp_put_le32(out, FP_KM_CMD_COMPUTE_HMAC);
	size_t p = 4u;
	size_t n = fp_cbor_put_head(out + p, cap - p, 5u, 1u);
	if (n == 0) return 0;
	p += n;
	n = fp_cbor_put_head(out + p, cap - p, 0u, 43u);
	if (n == 0) return 0;
	p += n;
	n = fp_cbor_put_bstr(out + p, cap - p, concat, sizeof(concat));
	if (n == 0) return 0;
	return p + n;
}

static size_t
fp_km_encode_gk_enroll(uint32_t uid, const uint8_t secret[FP_GK_SECRET_LEN], uint8_t *out, size_t cap)
{
	if (cap < 64u) return 0;
	fp_put_le32(out, FP_KM_CMD_GK_ENROLL);
	size_t p = 4u, n;
	if ((n = fp_cbor_put_head(out + p, cap - p, 5u, 2u)) == 0) return 0;
	p += n;
	if ((n = fp_cbor_put_head(out + p, cap - p, 0u, 3u)) == 0) return 0;
	p += n;
	if ((n = fp_cbor_put_head(out + p, cap - p, 0u, uid)) == 0) return 0;
	p += n;
	if ((n = fp_cbor_put_head(out + p, cap - p, 0u, 8u)) == 0) return 0;
	p += n;
	if ((n = fp_cbor_put_bstr(out + p, cap - p, secret, FP_GK_SECRET_LEN)) == 0) return 0;
	return p + n;
}

static int32_t
fp_km_decode_gk_enroll(const uint8_t *rsp, size_t rsp_cap,
    uint8_t handle_out[FP_GK_HANDLE_LEN], uint64_t *sid_out)
{
	const uint8_t *cbor = NULL;
	size_t clen = 0, off = 0;
	uint8_t major = 0;
	uint64_t pairs = 0;
	bool indef = false, got_handle = false;

	int32_t st = fp_km_unwrap_cbor_rsp(rsp, rsp_cap, &cbor, &clen);
	if (st != 0) return st;
	if (!fp_cbor_get_head(cbor, clen, &off, &major, &pairs, &indef) || major != 5u) {
		return -3;
	}
	for (uint64_t i = 0; indef ? (off < clen && cbor[off] != 0xffu) : (i < pairs); i++) {
		uint8_t km = 0, vm = 0;
		uint64_t key = 0, vlen = 0;
		bool ki = false, vi = false;
		if (!fp_cbor_get_head(cbor, clen, &off, &km, &key, &ki) || km != 0u || ki) return -3;
		if (key == 6u) {
			if (!fp_cbor_get_head(cbor, clen, &off, &vm, &vlen, &vi) ||
			    vm != 2u || vi || vlen != FP_GK_HANDLE_LEN || vlen > clen - off) {
				return -3;
			}
			memcpy(handle_out, cbor + off, FP_GK_HANDLE_LEN);
			off += FP_GK_HANDLE_LEN;
			got_handle = true;
		} else if (!fp_cbor_skip_item(cbor, clen, &off, 0)) {
			return -3;
		}
	}
	if (!got_handle) {
		return -4;
	}
	if (sid_out != NULL) {
		*sid_out = fp_le64(handle_out + 1u);
	}
	return 0;
}

static size_t
fp_km_encode_gk_verify(uint32_t uid, uint64_t challenge,
    const uint8_t handle[FP_GK_HANDLE_LEN], const uint8_t secret[FP_GK_SECRET_LEN],
    uint8_t *out, size_t cap)
{
	if (cap < 144u) return 0;
	fp_put_le32(out, FP_KM_CMD_GK_VERIFY);
	size_t p = 4u, n;
	if ((n = fp_cbor_put_head(out + p, cap - p, 5u, 4u)) == 0) return 0;
	p += n;
	/* 3: uid */
	if ((n = fp_cbor_put_head(out + p, cap - p, 0u, 3u)) == 0) return 0;
	p += n;
	if ((n = fp_cbor_put_head(out + p, cap - p, 0u, uid)) == 0) return 0;
	p += n;
	/* 4: challenge */
	if ((n = fp_cbor_put_head(out + p, cap - p, 0u, 4u)) == 0) return 0;
	p += n;
	if ((n = fp_cbor_put_head(out + p, cap - p, 0u, challenge)) == 0) return 0;
	p += n;
	/* 6: enrolled_password_handle */
	if ((n = fp_cbor_put_head(out + p, cap - p, 0u, 6u)) == 0) return 0;
	p += n;
	if ((n = fp_cbor_put_bstr(out + p, cap - p, handle, FP_GK_HANDLE_LEN)) == 0) return 0;
	p += n;
	/* 9: provided_password */
	if ((n = fp_cbor_put_head(out + p, cap - p, 0u, 9u)) == 0) return 0;
	p += n;
	if ((n = fp_cbor_put_bstr(out + p, cap - p, secret, FP_GK_SECRET_LEN)) == 0) return 0;
	return p + n;
}

/*
 * Decode GK_VERIFY (0x21002) CBOR response and assemble fingerpr_ann's 80-byte auth_token
 * matching qfp_verify_hmac (0x186c30):
 *   +0  u8  version (key 11)
 *   +8  u64 challenge (key 4)
 *   +16 u64 user_id / sid (key 12)
 *   +24 u64 authenticator_id (key 13)
 *   +32 u32 authenticator_type (key 14, serialized from LE read of network-order u32)
 *   +40 u64 timestamp (key 15, serialized from LE read of network-order u64)
 *   +48 u8  hmac[32] (key 16)
 */
static int32_t
fp_km_decode_gk_verify_to_token(const uint8_t *rsp, size_t rsp_cap, uint8_t token_out[FP_AUTH_TOKEN_LEN])
{
	const uint8_t *cbor = NULL;
	size_t clen = 0, off = 0;
	uint8_t major = 0;
	uint64_t pairs = 0;
	bool indef = false;
	uint32_t seen_mask = 0;
	uint64_t ver = 0, chal = 0, uid = 0, aid = 0, atype = 0, ts = 0;
	uint8_t hmac[32] = { 0 };

	int32_t st = fp_km_unwrap_cbor_rsp(rsp, rsp_cap, &cbor, &clen);
	if (st != 0) return st;
	if (!fp_cbor_get_head(cbor, clen, &off, &major, &pairs, &indef) || major != 5u) {
		return -3;
	}
	for (uint64_t i = 0; indef ? (off < clen && cbor[off] != 0xffu) : (i < pairs); i++) {
		uint8_t km = 0, vm = 0;
		uint64_t key = 0, val = 0;
		bool ki = false, vi = false;
		if (!fp_cbor_get_head(cbor, clen, &off, &km, &key, &ki) || km != 0u || ki) return -3;
		switch (key) {
		case 4u:
		case 11u:
		case 12u:
		case 13u:
		case 14u:
		case 15u:
			if (!fp_cbor_get_head(cbor, clen, &off, &vm, &val, &vi) || vm != 0u || vi) return -3;
			if (key == 4u)  { chal = val;  seen_mask |= (1u << 0); }
			if (key == 11u) { ver = val;   seen_mask |= (1u << 1); }
			if (key == 12u) { uid = val;   seen_mask |= (1u << 2); }
			if (key == 13u) { aid = val;   seen_mask |= (1u << 3); }
			if (key == 14u) { atype = val; seen_mask |= (1u << 4); }
			if (key == 15u) { ts = val;    seen_mask |= (1u << 5); }
			break;
		case 16u:
			if (!fp_cbor_get_head(cbor, clen, &off, &vm, &val, &vi) ||
			    vm != 2u || vi || val != 32u || val > clen - off) {
				return -3;
			}
			memcpy(hmac, cbor + off, 32u);
			off += 32u;
			seen_mask |= (1u << 6);
			break;
		default:
			if (!fp_cbor_skip_item(cbor, clen, &off, 0)) return -3;
			break;
		}
	}
	if ((seen_mask & 0x7fu) != 0x7fu || uid == 0) {
		return -4;
	}
	memset(token_out, 0, FP_AUTH_TOKEN_LEN);
	token_out[0] = (uint8_t)ver;
	fp_put_le64(token_out + 8u, chal);
	fp_put_le64(token_out + 16u, uid);
	fp_put_le64(token_out + 24u, aid);
	fp_put_le32(token_out + 32u, (uint32_t)atype);
	fp_put_le64(token_out + 40u, ts);
	memcpy(token_out + 48u, hmac, 32u);
	return 0;
}

static size_t
fp_km_encode_gk_delete_user(uint32_t uid, uint8_t *out, size_t cap)
{
	/* Never permit uid == 0 deletion from iOS. */
	if (uid == 0 || cap < 16u) return 0;
	fp_put_le32(out, FP_KM_CMD_GK_DELETE_USER);
	size_t p = 4u, n;
	if ((n = fp_cbor_put_head(out + p, cap - p, 5u, 1u)) == 0) return 0;
	p += n;
	if ((n = fp_cbor_put_head(out + p, cap - p, 0u, 3u)) == 0) return 0;
	p += n;
	if ((n = fp_cbor_put_head(out + p, cap - p, 0u, uid)) == 0) return 0;
	return p + n;
}

#ifndef ANNIBALE_FP_HOST_TEST

extern void read_random(void *buffer, unsigned int numBytes);
extern uint32_t crc32(uint32_t crc, const void *buf, size_t len);

static bool fp_km_hmac_ready;
static uint8_t fp_km_enc_key[1024];
static uint32_t fp_km_enc_key_len;
static bool fp_gk_loaded;
static struct fp_gk_record fp_gk_rec;

static int
fp_apfs_rw_exact(const char *path, bool write_mode, void *buf, size_t len)
{
	vfs_context_t ctx = vfs_context_kernel();
	vnode_t vp = NULLVP;
	/* IO_UNIT protects the fixed-size index only if opening it has not already truncated it. */
	int flags = write_mode ? (FWRITE | O_NONBLOCK | O_CREAT) : (FREAD | O_NONBLOCK);
	if (write_mode && strcmp(path, FP_IDENTITIES_FILE_PATH) != 0) {
		flags |= O_TRUNC;
	}
	int err = vnode_open(path, flags, 0600, VNODE_LOOKUP_NOFOLLOW_ANY, &vp, ctx);
	if (err != 0) {
		return err;
	}
	int resid = 0;
	err = vn_rdwr(write_mode ? UIO_WRITE : UIO_READ, vp, (caddr_t)buf, (int)len, 0,
	    UIO_SYSSPACE, write_mode ? (IO_SYNC | IO_UNIT) : 0,
	    vfs_context_ucred(ctx), &resid, vfs_context_proc(ctx));
	if (err == 0 && resid != 0) {
		err = EIO;
	}
	if (err == 0 && write_mode) {
		err = VNOP_FSYNC(vp, MNT_WAIT, ctx);
	}
	int cerr = vnode_close(vp, write_mode ? FWRITE : FREAD, ctx);
	return err != 0 ? err : cerr;
}

/*
 * Ensure keymaster64 has derived its 32-byte HMAC sharing key (0x220e + 0x220f, once per boot)
 * and fetch a fresh encapsulated inter-TA key for the currently loaded "fingerprint" TA (0x205).
 * Must be called AFTER fingerpr_ann ("fingerprint") is loaded into QTEE via loadFromRegion.
 */
static int
fp_km_ensure_shared_key(int32_t *hmac_st_out, int32_t *key_st_out)
{
	struct annibale_qtee_compat_app km = {};
	uint8_t req[128] = { 0 };
	uint8_t *rsp = kalloc_data(2048u, Z_WAITOK | Z_ZERO);
	if (rsp == NULL) {
		return ENOMEM;
	}

	int err = annibale_qtee_compat_open_builtin("keymaster64", &km);
	if (err != 0) {
		kfree_data(rsp, 2048u);
		return err;
	}

	int32_t st = 0;
	if (!fp_km_hmac_ready) {
		uint8_t seed[32] = { 0 }, nonce[32] = { 0 };
		size_t rlen = fp_km_encode_get_hmac_params(req, sizeof(req));
		st = -1;
		err = annibale_qtee_compat_send(&km, req, rlen, rsp, 2048u);
		if (err == 0) {
			st = fp_km_decode_hmac_params(rsp, 2048u, seed, nonce);
		}
		if (err != 0 || st != 0) {
			printf("annibale-fp: km 0x220e failed (err=%d st=%d)\n", err, st);
		}
		if (err == 0 && st == 0) {
			bzero(rsp, 2048u);
			rlen = fp_km_encode_compute_hmac(seed, nonce, req, sizeof(req));
			err = annibale_qtee_compat_send(&km, req, rlen, rsp, 2048u);
			if (err == 0) {
				const uint8_t *cbor = NULL;
				size_t clen = 0;
				st = fp_km_unwrap_cbor_rsp(rsp, 2048u, &cbor, &clen);
			}
			if (err != 0 || st != 0) {
				printf("annibale-fp: km 0x220f failed (err=%d st=%d)\n", err, st);
			} else {
				fp_km_hmac_ready = true;
			}
		}
	}
	if (hmac_st_out != NULL) {
		*hmac_st_out = (err == 0) ? st : -err;
	}

	/* 0x205 GET_AUTH_TOKEN_KEY: legacy framing { u32 cmd = 0x205, u32 auth_type = 2 }. */
	int32_t kst = -1;
	if (err == 0 && st == 0) {
		bzero(req, sizeof(req));
		bzero(rsp, 2048u);
		fp_put_le32(req + 0, FP_KM_CMD_GET_AUTH_TOKEN_KEY);
		fp_put_le32(req + 4, 2u);
		err = annibale_qtee_compat_send(&km, req, 8u, rsp, 2048u);
		if (err == 0) {
			kst = (int32_t)fp_le32(rsp + 0);
			uint32_t koff = fp_le32(rsp + 4);
			uint32_t klen = fp_le32(rsp + 8);
			if (kst == 0 && klen > 0 && klen <= sizeof(fp_km_enc_key) &&
			    koff <= 2048u && klen <= 2048u - koff) {
				memcpy(fp_km_enc_key, rsp + koff, klen);
				fp_km_enc_key_len = klen;
			} else if (kst == 0) {
				kst = -2;
			}
		}
		if (err != 0 || kst != 0) {
			printf("annibale-fp: km 0x205 failed (err=%d kst=%d)\n", err, kst);
		}
	}
	if (key_st_out != NULL) {
		*key_st_out = (err == 0) ? kst : -err;
	}

	annibale_qtee_compat_close(&km);
	kfree_data(rsp, 2048u);
	if (err != 0) {
		return err;
	}
	return (st == 0 && kst == 0) ? 0 : EPROTO;
}

static int
fp_gk_load_or_enroll(bool allow_reenroll, int32_t *gk_st_out)
{
	if (!fp_gk_loaded) {
		struct fp_gk_record disk = {};
		if (fp_apfs_rw_exact(FP_GK_FILE_PATH, false, &disk, sizeof(disk)) == 0 &&
		    disk.magic == FP_GK_RECORD_MAGIC && disk.uid == FP_IOS_GK_UID &&
		    disk.sid != 0 &&
		    crc32(0u, &disk, offsetof(struct fp_gk_record, crc)) == disk.crc) {
			fp_gk_rec = disk;
			fp_gk_loaded = true;
			if (gk_st_out != NULL) {
				*gk_st_out = 0;
			}
			return 0;
		}
	} else if (!allow_reenroll) {
		if (gk_st_out != NULL) {
			*gk_st_out = 0;
		}
		return 0;
	}

	struct annibale_qtee_compat_app km = {};
	uint8_t req[128] = { 0 };
	uint8_t *rsp = kalloc_data(1024u, Z_WAITOK | Z_ZERO);
	if (rsp == NULL) {
		return ENOMEM;
	}
	int err = annibale_qtee_compat_open_builtin("keymaster64", &km);
	if (err != 0) {
		kfree_data(rsp, 1024u);
		return err;
	}

	/* Clear stale uid=501 record in RPMB if re-enrolling without prior handle (never touches uid=0). */
	size_t dlen = fp_km_encode_gk_delete_user(FP_IOS_GK_UID, req, sizeof(req));
	(void)annibale_qtee_compat_send(&km, req, dlen, rsp, 1024u);

	struct fp_gk_record rec = {};
	rec.magic = FP_GK_RECORD_MAGIC;
	rec.uid = FP_IOS_GK_UID;
	read_random(rec.secret, sizeof(rec.secret));

	bzero(req, sizeof(req));
	bzero(rsp, 1024u);
	size_t elen = fp_km_encode_gk_enroll(FP_IOS_GK_UID, rec.secret, req, sizeof(req));
	int32_t st = -1;
	uint64_t sid = 0;
	int32_t km_st = 0;
	uint32_t km_clen = 0;
	err = annibale_qtee_compat_send(&km, req, elen, rsp, 1024u);
	if (err == 0) {
		km_st = (int32_t)fp_le32(rsp);
		km_clen = fp_le32(rsp + 4u);
		st = fp_km_decode_gk_enroll(rsp, 1024u, rec.handle, &sid);
		rec.sid = sid;
	}
	annibale_qtee_compat_close(&km);
	kfree_data(rsp, 1024u);

	if (gk_st_out != NULL) {
		*gk_st_out = (err == 0) ? st : -err;
	}
	if (err != 0 || st != 0 || rec.sid == 0) {
		printf("annibale-fp: GK_ENROLL(uid=%u) failed (err=%d st=%d km_st=%d clen=%u)\n",
		    FP_IOS_GK_UID, err, st, km_st, km_clen);
		return err != 0 ? err : EPROTO;
	}

	rec.crc = crc32(0u, &rec, offsetof(struct fp_gk_record, crc));
	err = fp_apfs_rw_exact(FP_GK_FILE_PATH, true, &rec, sizeof(rec));
	if (err != 0) {
		printf("annibale-fp: persisting %s failed (%d)\n", FP_GK_FILE_PATH, err);
		return err;
	}
	fp_gk_rec = rec;
	fp_gk_loaded = true;
	printf("annibale-fp: enrolled isolated Gatekeeper uid=%u (sid=%#llx)\n",
	    FP_IOS_GK_UID, (unsigned long long)rec.sid);
	return 0;
}

static int
fp_gk_mint_auth_token(uint64_t challenge, bool allow_reenroll_on_fail,
    uint8_t token_out[FP_AUTH_TOKEN_LEN], int32_t *gk_st_out)
{
	int err = fp_gk_load_or_enroll(false, gk_st_out);
	if (err != 0) {
		return err;
	}

	struct annibale_qtee_compat_app km = {};
	uint8_t req[160] = { 0 };
	uint8_t *rsp = kalloc_data(1024u, Z_WAITOK | Z_ZERO);
	if (rsp == NULL) {
		return ENOMEM;
	}
	err = annibale_qtee_compat_open_builtin("keymaster64", &km);
	if (err != 0) {
		kfree_data(rsp, 1024u);
		return err;
	}

	size_t vlen = fp_km_encode_gk_verify(FP_IOS_GK_UID, challenge,
	    fp_gk_rec.handle, fp_gk_rec.secret, req, sizeof(req));
	int32_t st = -1;
	err = annibale_qtee_compat_send(&km, req, vlen, rsp, 1024u);
	if (err == 0) {
		st = fp_km_decode_gk_verify_to_token(rsp, 1024u, token_out);
	}
	annibale_qtee_compat_close(&km);
	kfree_data(rsp, 1024u);

	if ((err != 0 || st != 0) && allow_reenroll_on_fail) {
		fp_gk_loaded = false;
		err = fp_gk_load_or_enroll(true, gk_st_out);
		if (err == 0) {
			return fp_gk_mint_auth_token(challenge, false, token_out, gk_st_out);
		}
	}
	if (gk_st_out != NULL) {
		*gk_st_out = (err == 0) ? st : -err;
	}
	return (err == 0 && st == 0) ? 0 : (err != 0 ? err : EPROTO);
}

/* Verify caller is Apple's signed /usr/libexec/biometrickitd with applemesa entitlement. */
static bool
fp_caller_is_biometrickitd(void)
{
	if (!IOCurrentTaskHasEntitlement("com.apple.private.applemesa.allow")) {
		return false;
	}
	vnode_t actual = proc_getexecutablevnode(current_proc());
	if (actual == NULLVP) {
		return false;
	}
	vnode_t expected = NULLVP;
	bool ok = false;
	if (vnode_lookup("/usr/libexec/biometrickitd", VNODE_LOOKUP_NOFOLLOW_ANY,
	    &expected, vfs_context_kernel()) == 0) {
		ok = (actual == expected);
		vnode_put(expected);
	}
	vnode_put(actual);
	return ok;
}

/* Match libqc_hal.so QfpTz::qfp_init: 0 and [-307..-300] are non-fatal DB/framework init statuses. */
static inline bool
fp_ta_db_status_ok(int32_t st)
{
	return st == 0 || (uint32_t)(st + 307) < 8u;
}

static void
fp_log_open_fw_banner(const uint8_t *orsp)
{
	char banner[129];
	memcpy(banner, orsp + 9u, 128u);
	banner[128] = '\0';
	printf("annibale-fp: open_fw ver=%#x qbtd_err=%#x info=\"%s\"\n",
	    fp_le32(orsp + 4u), fp_le32(orsp + 140u), banner);
}

/*
 * Open fingerpr_ann via staged QFP_OpenFrameworkStages (cmd 379 v2: req=40, rsp=160) so
 * PANEL_ID="P11" (cmd 303 v1) is injected right after Stage 1 (qfp_cfg_module_pre_init)
 * and before Stage 2 (Ontario_Initialize -> qfp_pvl_set_pv_sub).
 */
static int
fp_open_framework_p11(struct annibale_qtee_compat_app *ta, uint8_t *orsp, int32_t *st_out)
{
	uint32_t stage = 1u, err_cnt = 0u;
	int32_t st = -1;
	int err = 0;

	for (uint32_t iter = 0; iter < 32u && stage < 5u; iter++) {
		uint8_t req[40] = { 0 };
		bzero(orsp, 160u);
		fp_put_le32(req + 0u, QFP_CMD_OPEN_FRAMEWORK_VER);
		fp_put_le32(req + 4u, 2u);
		fp_put_le32(req + 8u, stage);
		fp_put_le32(req + 24u, err_cnt);
		err = annibale_qtee_compat_send(ta, req, sizeof(req), orsp, 160u);
		st = (err == 0) ? (int32_t)fp_le32(orsp) : -err;
		if (err != 0 || !fp_ta_db_status_ok(st)) {
			break;
		}
		uint32_t next_stage = fp_le32(orsp + 148u);
		err_cnt = fp_le32(orsp + 152u);
		if (stage == 1u && next_stage == 2u) {
			uint8_t *creq = kalloc_data(300u, Z_WAITOK | Z_ZERO);
			if (creq != NULL) {
				uint8_t crsp[12] = { 0 };
				fp_put_le32(creq + 0u, QFP_CMD_SET_CONFIG_VALUE_VER);
				creq[4] = 1u;
				strlcpy((char *)(creq + 5u), "PANEL_ID", 36u);
				strlcpy((char *)(creq + 41u), "P11", 256u);
				int cerr = annibale_qtee_compat_send(ta, creq, 300u, crsp, sizeof(crsp));
				int32_t cst = (cerr == 0) ? (int32_t)fp_le32(crsp) : -cerr;
				printf("annibale-fp: set PANEL_ID=P11 st=%d\n", cst);
				kfree_data(creq, 300u);
			}
		}
		if (next_stage == 0u) {
			break;
		}
		stage = next_stage;
	}
	if (st_out != NULL) {
		*st_out = st;
	}
	if (err == 0 && fp_ta_db_status_ok(st) && stage == 5u) {
		/* cmd 379 v2 places loc_10E740 output at orsp+8 (4 bytes after legacy cmd 100). */
		fp_log_open_fw_banner(orsp + 4u);
		return 0;
	}
	return err != 0 ? err : EIO;
}

static void
fp_run_load_bge_bins(struct annibale_qtee_compat_app *ta, int32_t *st_out,
    uint32_t *prog_out, uint32_t *iters_out)
{
	int32_t st = 0;
	uint32_t prog = 0, iters = 0;

	while (iters < 128u && prog < 1000u) {
		uint8_t breq[8] = { 0 }, brsp[16] = { 0 };
		fp_put_le32(breq + 0u, QFP_CMD_LOAD_BGE_BINS_VER);
		fp_put_le32(breq + 4u, 1u);
		int err = annibale_qtee_compat_send(ta, breq, sizeof(breq), brsp, sizeof(brsp));
		st = (err == 0) ? (int32_t)fp_le32(brsp) : -err;
		iters++;
		if (err != 0 || st != 0) {
			break;
		}
		prog = fp_le32(brsp + 8u);
	}
	if (st_out != NULL) *st_out = st;
	if (prog_out != NULL) *prog_out = prog;
	if (iters_out != NULL) *iters_out = iters;
}

/*
 * Load 20-basis-vector ultrasonic BGE matrices (cmd 384 v1). When factory 13-vector
 * UFS persist bins were unlinked by fingerpr_ann and no finger is pressing FOD, run
 * bare-glass bge_engine_calibration (cmd 335 v1, test_id=16, buf_ver=11, len=268) to
 * generate and persist 20-vector BGE bins in APFS CoW overlay, then load them into RAM.
 */
static void
fp_ensure_bge_ready(struct annibale_qtee_compat_app *ta, const volatile uint32_t *fod_down_ptr,
    int32_t *st_out)
{
	int32_t bge_st = 0;
	uint32_t bge_prog = 0, bge_iters = 0;

	fp_run_load_bge_bins(ta, &bge_st, &bge_prog, &bge_iters);
	bool has_bins = annibale_qtee_vfs_has_bge_bins();
	fp_klog("load_bge_bins st=%d prog=%u iters=%u has_bins=%d\n",
	    bge_st, bge_prog, bge_iters, has_bins ? 1 : 0);

	if (!has_bins) {
		if (os_atomic_load(fod_down_ptr, acquire) != 0) {
			fp_klog("bge_calib deferred (finger on FOD)\n");
		} else {
			uint8_t *creq = kalloc_data(288u, Z_WAITOK | Z_ZERO);
			uint8_t *crsp = kalloc_data(280u, Z_WAITOK | Z_ZERO);
			if (creq != NULL && crsp != NULL) {
				/* test_id=0: calib_test_init (buf_ver=11, len=268). */
				fp_put_le32(creq + 0u, QFP_CMD_CALIB_AND_TEST_VER);
				fp_put_le32(creq + 4u, 1u);
				fp_put_le32(creq + 12u, 0u);
				fp_put_le32(creq + 16u, 268u);
				creq[20] = 11u;
				(void)annibale_qtee_compat_send(ta, creq, 288u, crsp, 280u);

				/* test_id=16: bge_engine_calibration loop until progress at buf+2 == 1000. */
				bzero(creq, 288u);
				fp_put_le32(creq + 0u, QFP_CMD_CALIB_AND_TEST_VER);
				fp_put_le32(creq + 4u, 1u);
				fp_put_le32(creq + 12u, 16u);
				fp_put_le32(creq + 16u, 268u);
				creq[20] = 11u;
				fp_put_le32(creq + 24u, 1u);

				int32_t cst = -1;
				uint32_t cprog = 0, citers = 0;
				while (citers < 128u && cprog < 1000u) {
					bzero(crsp, 280u);
					int cerr = annibale_qtee_compat_send(ta, creq, 288u, crsp, 280u);
					cst = (cerr == 0) ? (int32_t)fp_le32(crsp) : -cerr;
					citers++;
					if (cerr != 0 || cst != 0) {
						break;
					}
					cprog = (uint32_t)crsp[14] | ((uint32_t)crsp[15] << 8);
					memcpy(creq + 20u, crsp + 12u, 268u);
				}
				has_bins = annibale_qtee_vfs_has_bge_bins();
				fp_klog("bge_calib st=%d prog=%u iters=%u saved=%d\n",
				    cst, cprog, citers, has_bins ? 1 : 0);
				if (has_bins) {
					fp_run_load_bge_bins(ta, &bge_st, &bge_prog, &bge_iters);
					fp_klog("reload_bge_bins st=%d prog=%u iters=%u\n",
					    bge_st, bge_prog, bge_iters);
				}
			}
			if (creq != NULL) kfree_data(creq, 288u);
			if (crsp != NULL) kfree_data(crsp, 280u);
		}
	}
	if (st_out != NULL) {
		*st_out = bge_st;
	}
}

/*
 * Run per-tap WOF / air-reference lifecycle command (cmds 362..365 v1: req=28, rsp=292,
 * verified at 0x206ec0..0x207730 & qword_5FACD8 / dword_5FACE4 @ 0x5facd8).
 * TapFinal (365) / IdentifyFinal (363) execute QFP_AirImageCapture on bare glass when flags bit 2 == 0.
 */
static void
fp_run_tap_hook(struct annibale_qtee_compat_app *ta, uint32_t cmd_id, uint32_t flags)
{
	if (ta == NULL || ta->obj == 0 || cmd_id == 0) {
		return;
	}
	uint8_t req[28] = { 0 };
	uint8_t *rsp = kalloc_data(296u, Z_WAITOK | Z_ZERO);
	if (rsp == NULL) {
		return;
	}
	fp_put_le32(req + 0u, cmd_id);
	fp_put_le32(req + 4u, 1u);
	fp_put_le32(req + 12u, flags);
	(void)annibale_qtee_compat_send(ta, req, sizeof(req), rsp, 292u);
	kfree_data(rsp, 296u);
}

static void
fp_run_touch_up(struct annibale_qtee_compat_app *ta, uint32_t touch_id, uint32_t px, uint32_t py)
{
	if (ta == NULL || ta->obj == 0) {
		return;
	}
	uint8_t *treq = kalloc_data(5136u, Z_WAITOK | Z_ZERO);
	if (treq == NULL) {
		return;
	}
	uint8_t trsp[16] = { 0 };
	fp_put_le32(treq + 0u, QFP_CMD_SET_TOUCHINFO_EVENT_VER);
	fp_put_le32(treq + 4u, 1u);
	fp_put_le32(treq + 12u, 1u);
	fp_pack_touch_event(treq + 16u, touch_id, 0u, px, py, fp_now_ms());
	(void)annibale_qtee_compat_send(ta, treq, 5136u, trsp, sizeof(trsp));
	kfree_data(treq, 5136u);
}

/* Pull fingerpr_ann debug_lite TLV stream (cmd 367 v3: max_pay=65300 > 65280 ring cap, req+rsp <= 65536). */
static void
fp_log_ta_diag(struct annibale_qtee_compat_app *ta, const char *tag)
{
	const size_t max_pay = 65300u;
	const size_t rsp_sz = 20u + max_pay;
	uint8_t *rsp = kalloc_data(rsp_sz, Z_WAITOK | Z_ZERO);
	if (rsp == NULL) {
		return;
	}
	uint8_t req[32] = { 0 };
	fp_put_le32(req + 0u, QFP_CMD_GET_ADD_LOGGING_VER);
	fp_put_le32(req + 4u, 3u);
	fp_put_le32(req + 24u, (uint32_t)max_pay);
	int err = annibale_qtee_compat_send(ta, req, sizeof(req), rsp, rsp_sz);
	int32_t st = (err == 0) ? (int32_t)fp_le32(rsp) : -err;
	uint32_t out_len = (err == 0 && st == 0) ? fp_le32(rsp + 12u) : 0u;
	if (out_len > max_pay) {
		out_len = (uint32_t)max_pay;
	}
	const uint8_t *pay = rsp + 20u;
	uint32_t off = 0, errs = 0, pkts = 0, csis = 0;
	uint8_t ptype_hist[8] = { 0 };
	while (off + 4u <= out_len && pay[off] == 0x5fu) {
		uint8_t ptype = pay[off + 1u];
		uint16_t plen = (uint16_t)pay[off + 2u] | ((uint16_t)pay[off + 3u] << 8);
		if (plen < 4u || off + plen > out_len) {
			break;
		}
		if (pkts < 8u) {
			ptype_hist[pkts] = ptype;
		}
		pkts++;
		struct fp_dl_csi_metrics csi;
		if (ptype == 0x05u && csis < 4u && fp_parse_dl_csi_pkt(pay + off, plen, &csi)) {
			fp_klog("ta_csi[%s] iq=%u area=%u%% bg=%u temp=%dC dur=%ums pass=%u/%u rej=%u px=%u/%u\n",
			    tag, csi.iq_x1e5, (unsigned)csi.area_pct, csi.bg_x1e5, (int)csi.temp_c,
			    (unsigned)csi.dur_ms, (unsigned)csi.aod_pass, (unsigned)csi.iq_pass,
			    (unsigned)csi.rej_kind, (unsigned)csi.px_mean, (unsigned)csi.px_std);
			csis++;
		} else if (ptype == 0x12u && plen >= 65u && errs < 16u) {
			uint16_t line = (uint16_t)pay[off + 15u] | ((uint16_t)pay[off + 16u] << 8);
			uint64_t code = fp_le64(pay + off + 17u);
			char fn[40];
			memcpy(fn, pay + off + 25u, 39u);
			fn[39] = '\0';
			fp_klog("ta_err[%s] fn=%s line=%u code=%#llx\n",
			    tag, fn, (unsigned)line, (unsigned long long)code);
			errs++;
		}
		off += plen;
	}
	fp_klog("ta_diag[%s] st=%d bytes=%u pkts=%u csis=%u errs=%u p0=%#x/%#x/%#x/%#x\n",
	    tag, st, out_len, pkts, csis, errs,
	    ptype_hist[0], ptype_hist[1], ptype_hist[2], ptype_hist[3]);
	kfree_data(rsp, rsp_sz);
}

#endif /* !ANNIBALE_FP_HOST_TEST */

#endif /* _ANNIBALE_FP_KM_INC_ */
