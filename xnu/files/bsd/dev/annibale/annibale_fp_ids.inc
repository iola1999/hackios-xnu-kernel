/* Identity metadata is owned by enrollment and explicit removal. A query of
 * the firmware can validate a mapping, but cannot reconstruct a lost UUID. */
static bool fp_ids_loaded;
static struct fp_id_store fp_ids;

static int
fp_ids_mask(const struct fp_id_store *ids, uint32_t *mask)
{
	static const uint8_t empty[16] = { 0 };
	*mask = 0;
	if (ids->count > ANNIBALE_FP_MAX_IDENTITIES) {
		return EINVAL;
	}
	for (uint32_t i = 0; i < ids->count; i++) {
		const struct annibale_fp_identity_rec *item = &ids->items[i];
		uint32_t slot = item->slot_id;
		if (slot == 0 || slot > ANNIBALE_FP_MAX_IDENTITIES || (*mask & (1u << slot)) ||
		    item->uid != FP_IOS_GK_UID || memcmp(item->uuid, empty, sizeof(empty)) == 0) {
			return EINVAL;
		}
		for (uint32_t j = 0; j < i; j++) {
			if (memcmp(item->uuid, ids->items[j].uuid, sizeof(item->uuid)) == 0) {
				return EINVAL;
			}
		}
		*mask |= 1u << slot;
	}
	return 0;
}

static int
fp_ids_load_once(void)
{
	if (fp_ids_loaded) {
		return 0;
	}
	struct fp_id_store disk = { 0 };
	int err = fp_apfs_rw_exact(FP_IDENTITIES_FILE_PATH, false, &disk, sizeof(disk));
	uint32_t mask;
	if (err == ENOENT) {
		disk.magic = FP_ID_RECORD_MAGIC;
	} else if (err != 0) {
		return err;
	} else if (disk.magic != FP_ID_RECORD_MAGIC ||
	    crc32(0u, &disk, offsetof(struct fp_id_store, crc)) != disk.crc || fp_ids_mask(&disk, &mask)) {
		return EIO;
	}
	fp_ids = disk;
	fp_ids_loaded = true;
	return 0;
}

/* Command 325 returns five 16-byte finger IDs followed by their count. A
 * failed or incomplete reply must leave both copies of the index untouched. */
static int
fp_verify_enrollee(const struct fp_id_store *ids, uint32_t *ta_count_out, int32_t *ta_st_out)
{
	uint32_t expected;
	int err = fp_ids_mask(ids, &expected);
	if (err != 0) {
		return err;
	}
	uint8_t req[48] = { 0 }, rsp[144] = { 0 };
	int32_t st = -1;
	fp_put_le32(req + 4, 1u);
	strlcpy((char *)(req + 8), FP_ENROLLEE_ID_STR, 37u);
	err = fp_ta_cmd(QFP_CMD_RETRIEVE_ENROLLEE_VER, req, sizeof(req), rsp, sizeof(rsp), &st);
	if (ta_st_out != NULL) {
		*ta_st_out = st;
	}
	if (err != 0 || st != 0) {
		fp_klog("catalog read err=%d st=%d retained=%u\n", err, st, fp_ids.count);
		return err != 0 ? err : EIO;
	}
	const uint8_t *info = rsp + 8u;
	uint32_t count = info[128];
	if (count > ANNIBALE_FP_MAX_IDENTITIES) {
		return EPROTO;
	}
	uint32_t present = 0;
	for (uint32_t i = 0; i < count; i++) {
		const uint8_t *fid = info + 48u + (size_t)i * 16u;
		if (fid[0] < '1' || fid[0] > '5' || fid[1] != 0) {
			return EPROTO;
		}
		uint32_t bit = 1u << (fid[0] - '0');
		if (present & bit) {
			return EPROTO;
		}
		present |= bit;
	}
	if (ta_count_out != NULL) {
		*ta_count_out = count;
	}
	if (present != expected) {
		fp_klog("catalog mismatch expected=%u received=%u retained=%u\n", ids->count, count, fp_ids.count);
		return ESTALE;
	}
	fp_authenticator_id = fp_le64(info + 40u);
	return 0;
}

/* The firmware mutation has already happened. Invalidate outstanding grants
 * even if the readback or either persistent write subsequently fails. */
static int
fp_commit_ids(struct fp_id_store *next)
{
	MiniAppleKeyStoreDropBioUnlock();
	MiniAppleCredentialManagerClearAllBiometry();
	int err = annibale_qtee_vfs_flush_apfs();
	if (err == 0) {
		err = fp_verify_enrollee(next, NULL, NULL);
	}
	if (err == 0) {
		next->crc = crc32(0u, next, offsetof(struct fp_id_store, crc));
		err = fp_apfs_rw_exact(FP_IDENTITIES_FILE_PATH, true, next, sizeof(*next));
	}
	fp_klog("catalog commit before=%u expected=%u err=%d\n", fp_ids.count, next->count, err);
	if (err == 0) {
		fp_ids = *next;
	}
	return err;
}

static int
fp_delete_ids(struct annibale_fp_delete_req *dr)
{
	if (dr->mode == ANNIBALE_FP_DELETE_ALL) {
		uint8_t req[48] = { 0 }, rsp[12] = { 0 };
		fp_put_le32(req + 4, 1u);
		strlcpy((char *)(req + 8), FP_ENROLLEE_ID_STR, 37u);
		int err = fp_ta_cmd(QFP_CMD_DELETE_ENROLLEE_VER, req, sizeof(req), rsp, sizeof(rsp), &dr->ta_status);
		if (err != 0 || dr->ta_status != 0) {
			return err != 0 ? err : EIO;
		}
		struct fp_id_store empty = { .magic = FP_ID_RECORD_MAGIC };
		return fp_commit_ids(&empty);
	}
	if (dr->mode > ANNIBALE_FP_DELETE_ALL_UID) {
		return EINVAL;
	}
	for (uint32_t i = 0; i < fp_ids.count;) {
		const struct annibale_fp_identity_rec *it = &fp_ids.items[i];
		bool match = (dr->mode == ANNIBALE_FP_DELETE_BY_UUID && it->uid == dr->uid &&
		    memcmp(it->uuid, dr->uuid, sizeof(it->uuid)) == 0) ||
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
		int err = fp_ta_cmd(QFP_CMD_DELETE_FINGER_VER, req, sizeof(req), rsp, sizeof(rsp), &dr->ta_status);
		fp_klog("catalog remove mode=%u before=%u err=%d st=%d\n", dr->mode, fp_ids.count, err, dr->ta_status);
		if (err != 0 || dr->ta_status != 0) {
			return err != 0 ? err : EIO;
		}
		struct fp_id_store next = fp_ids;
		for (uint32_t j = i + 1u; j < next.count; j++) {
			next.items[j - 1u] = next.items[j];
		}
		next.count--;
		bzero(&next.items[next.count], sizeof(next.items[0]));
		err = fp_commit_ids(&next);
		if (err != 0 || dr->mode != ANNIBALE_FP_DELETE_ALL_UID) {
			return err;
		}
	}
	return dr->mode == ANNIBALE_FP_DELETE_ALL_UID ? 0 : ENOENT;
}
