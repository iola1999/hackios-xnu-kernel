/*
 * MiniAppleCredentialManagerBio.h: biometric credential grant, revocation,
 * policy evaluation, and ACL verification helpers for MiniAppleCredentialManager.
 *
 * Included by MiniAppleCredentialManagerCore.h and kept free of IOKit headers
 * so host unit tests compile and verify every policy path directly.
 */
#ifndef _IOKIT_MINIAPPLECREDENTIALMANAGERBIO_H
#define _IOKIT_MINIAPPLECREDENTIALMANAGERBIO_H

static inline bool
mini_acm_biometry_allowed(const MiniACMCallbacks * cb, void * cb_ctx, bool has_passcode)
{
	if (!has_passcode) {
		return false;
	}
	if (cb != NULL && cb->can_use_biometry != NULL) {
		return cb->can_use_biometry(cb_ctx);
	}
	return true;
}

/*
 * Grant biometric match satisfaction to the active context matching ext_buf.
 * ACMLib's ACMContextGetExternalForm passes the 16-byte random context handle;
 * if wrapped in a larger externalized buffer (<= 256B), scan for the 128-bit
 * active context handle.
 */
static inline bool
mini_acm_grant_biometry(MiniACMState * st, const MiniACMCallbacks * cb, void * cb_ctx,
    const uint8_t * ext_buf, size_t ext_len)
{
	if (st == NULL || ext_buf == NULL || ext_len < kACMHandleSize || ext_len > 256u) {
		return false;
	}
	bool has_passcode = (cb != NULL && cb->has_passcode != NULL) ? cb->has_passcode(cb_ctx) : false;
	if (!mini_acm_biometry_allowed(cb, cb_ctx, has_passcode)) {
		return false;
	}
	MiniACMContext * ctx = mini_acm_find_ctx(st, ext_buf);
	if (ctx == NULL && ext_len > kACMHandleSize) {
		for (size_t off = 1; off + kACMHandleSize <= ext_len; off++) {
			ctx = mini_acm_find_ctx(st, ext_buf + off);
			if (ctx != NULL) {
				break;
			}
		}
	}
	if (ctx == NULL) {
		return false;
	}
	ctx->biometry_matched = true;
	return true;
}

static inline void
mini_acm_clear_all_biometry(MiniACMState * st)
{
	if (st == NULL) {
		return;
	}
	for (size_t i = 0; i < kACMMaxContexts; i++) {
		st->contexts[i].biometry_matched = false;
	}
}

static inline int32_t
mini_acm_handle_verify_policy(MiniACMState * st, const MiniACMCallbacks * cb, void * cb_ctx,
    const uint8_t * payload, size_t len, uint8_t * out_buf, size_t * io_out_len)
{
	/* SerializeVerifyPolicy: handle[16] + policy\0 (<=129B) + u8 preflight + u32 purpose + params. */
	if (len < kACMHandleSize + 1 + 1 + 4 + 4) {
		return kACMStatusInvalidParam;
	}
	MiniACMContext * ctx = mini_acm_find_ctx(st, payload);
	if (ctx == NULL) {
		return kACMStatusNotFound;
	}

	const char * policy = (const char *)(payload + kACMHandleSize);
	size_t max_pol = len - kACMHandleSize;
	if (max_pol > 129) {
		max_pol = 129;
	}
	size_t pol_len = 0;
	while (pol_len < max_pol && policy[pol_len] != '\0') {
		pol_len++;
	}
	if (pol_len == max_pol) {
		return kACMStatusInvalidParam;
	}
	size_t off = kACMHandleSize + pol_len + 1;
	if (off + 1 + 4 > len) {
		return kACMStatusInvalidParam;
	}
	off += 5;
	if (!mini_acm_skip_params(payload, len, &off)) {
		return kACMStatusInvalidParam;
	}

	bool has_passcode = (cb != NULL && cb->has_passcode != NULL) ? cb->has_passcode(cb_ctx) : false;
	bool bio_allowed = mini_acm_biometry_allowed(cb, cb_ctx, has_passcode);
	bool biometry_only = (strcmp(policy, "DeviceOwnerAuthenticationWithBiometrics") == 0);
	bool is_ratchet_policy = (strcmp(policy, "BiometricRatchetAuthentication") == 0);

	uint32_t satisfied = 0;
	uint32_t req_type = kACMReqPasscodeValidated;
	uint32_t req_payload_len = 4;

	if (biometry_only) {
		req_type = kACMReqBiometryMatched;
		req_payload_len = 221;
		if (bio_allowed && ctx->biometry_matched) {
			satisfied = 1;
		}
	} else {
		bool has_cred = false;
		bool ok = mini_acm_table_verifies_passcode(ctx->creds, kACMMaxCredsPerCtx, cb, cb_ctx, &has_cred);
		if (!ok) {
			ok = mini_acm_table_verifies_passcode(st->global_creds, kACMMaxGlobalCreds, cb, cb_ctx, &has_cred);
		}
		if (ok) {
			satisfied = 1;
		} else if (bio_allowed && ctx->biometry_matched) {
			satisfied = 1;
			req_type = kACMReqBiometryMatched;
			req_payload_len = 221;
		} else if (!has_passcode && (is_ratchet_policy || !has_cred)) {
			satisfied = is_ratchet_policy ? 1u : 0u;
		}
	}

	size_t need = 4u + 16u + (size_t)req_payload_len;
	if (out_buf == NULL || *io_out_len < need) {
		return kACMStatusBufferTooSmall;
	}
	memset(out_buf, 0, need);
	mini_acm_wr32(out_buf + 0, satisfied);
	mini_acm_wr32(out_buf + 4, req_type);
	mini_acm_wr32(out_buf + 8, satisfied ? kACMReqStateSatisfied : kACMReqStateUnsatisfied);
	mini_acm_wr32(out_buf + 12, 1u);
	mini_acm_wr32(out_buf + 16, req_payload_len);
	*io_out_len = need;
	return kACMStatusSuccess;
}

static inline int32_t
mini_acm_handle_verify_acl(MiniACMState * st, const MiniACMCallbacks * cb, void * cb_ctx,
    bool has_op, const uint8_t * payload, size_t len, uint8_t * out_buf, size_t * io_out_len)
{
	/* SerializeVerifyAclConstraint: handle[16] + u32 clen + constraint[clen]
	 * (+ u32 olen + op[olen] when cmd==32) + u8 preflight + u32 purpose + params. */
	if (len < kACMHandleSize + 4) {
		return kACMStatusInvalidParam;
	}
	MiniACMContext * ctx = NULL;
	if (!mini_acm_is_zero_handle(payload)) {
		ctx = mini_acm_find_ctx(st, payload);
		if (ctx == NULL) {
			return kACMStatusNotFound;
		}
	}

	size_t off = kACMHandleSize;
	uint32_t clen = mini_acm_rd32(payload + off);
	off += 4;
	if (clen > len - off) {
		return kACMStatusInvalidParam;
	}
	const uint8_t * constraint = payload + off;
	bool key_operation = false;
	off += clen;
	if (has_op) {
		if (off + 4 > len) {
			return kACMStatusInvalidParam;
		}
		uint32_t olen = mini_acm_rd32(payload + off);
		off += 4;
		if (olen > len - off) {
			return kACMStatusInvalidParam;
		}
		const uint8_t * operation = payload + off;
		key_operation = (olen == 2 && (!memcmp(operation, "oe", 2) || !memcmp(operation, "od", 2))) ||
		    (olen == 4 && !memcmp(operation, "odel", 4));
		off += olen;
	}
	if (off + 5 > len) {
		return kACMStatusInvalidParam;
	}
	off += 5; /* u8 preflight + u32 purpose */
	if (!mini_acm_skip_params(payload, len, &off) || off != len) {
		return kACMStatusInvalidParam;
	}

	bool unconditional = false;
	if (clen >= 2 && constraint[0] == 1) {
		if (clen != 3 || constraint[1] != 1) {
			return kACMStatusInvalidParam;
		}
		if (!key_operation || (constraint[2] != 1 && constraint[2] != 0xff)) {
			return kACMStatusAccessDenied;
		}
		unconditional = true;
	}
	bool has_passcode = (cb != NULL && cb->has_passcode != NULL) ? cb->has_passcode(cb_ctx) : false;
	bool bio_allowed = mini_acm_biometry_allowed(cb, cb_ctx, has_passcode);
	bool has_cred = false;
	bool ok = unconditional;
	if (!ok && ctx != NULL) {
		ok = mini_acm_table_verifies_passcode(ctx->creds, kACMMaxCredsPerCtx, cb, cb_ctx, &has_cred);
	}
	if (!ok) {
		ok = mini_acm_table_verifies_passcode(st->global_creds, kACMMaxGlobalCreds, cb, cb_ctx, &has_cred);
	}
	if (!ok && ctx != NULL && bio_allowed && ctx->biometry_matched) {
		ok = true;
	}
	uint32_t satisfied = (ok || (!has_passcode && !has_cred)) ? 1u : 0u;
	uint32_t req_payload_len = 4u;
	size_t need = 4u + 16u + (size_t)req_payload_len;
	if (out_buf == NULL || *io_out_len < need) {
		return kACMStatusBufferTooSmall;
	}
	memset(out_buf, 0, need);
	mini_acm_wr32(out_buf + 0, satisfied);
	mini_acm_wr32(out_buf + 4, kACMReqPasscodeValidated);
	mini_acm_wr32(out_buf + 8, satisfied ? kACMReqStateSatisfied : kACMReqStateUnsatisfied);
	mini_acm_wr32(out_buf + 12, 1u);
	mini_acm_wr32(out_buf + 16, req_payload_len);
	*io_out_len = need;
	return kACMStatusSuccess;
}

#endif /* _IOKIT_MINIAPPLECREDENTIALMANAGERBIO_H */
