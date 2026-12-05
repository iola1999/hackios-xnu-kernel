#ifndef _ANNIBALE_IPA_SMMU_INC_
#define _ANNIBALE_IPA_SMMU_INC_

/*
 * IPA AP stream ID 0x4a0 apps SMMU stage-1 bypass mapping. The route writes share the apps SMMU
 * with audio/camera/iris/PCIe, so they run under the shared route mutex (annibale_apps_smmu_lock)
 * and skip context banks the camera retains (annibale_camera_smmu_bank_retained). Both come from
 * the apps_smmu routing-serialization candidate, which is not yet committed; the lock and the
 * bank-retained query are injected here so the mapping logic is host-testable now and the device
 * op stays gated until that candidate lands and the P13 §8 recovery conditions are confirmed.
 *
 * Register layout matches the existing apps SMMU bypass writers (annibale_audio_reach.c,
 * mhi_pcie_fw.c): IDR0 0x20, IDR1 0x24, SMR(n) 0x800+4n, S2CR(n) 0xc00+4n, CBAR(n) 0x1000+4n,
 * SMR_VALID bit31, CBAR S1-bypass-S2 0x10000. The context bank register block sits at
 * (pages + bank) * page_size; SCTLR is its first word. CBA2R(n) is 0x1800+4n.
 */

#define IPA_SMMU_PHYS           0x15000000ULL
#define IPA_SMMU_SIZE           0x00100000ULL
#define IPA_SMMU_IDR0           0x020u
#define IPA_SMMU_IDR1           0x024u
#define IPA_SMMU_SMR(n)         (0x800u + 4u * (n))
#define IPA_SMMU_S2CR(n)        (0xc00u + 4u * (n))
#define IPA_SMMU_CBAR(n)        (0x1000u + 4u * (n))
#define IPA_SMMU_CBA2R(n)       (0x1800u + 4u * (n))
#define IPA_SMMU_SMR_VALID      (1u << 31)
#define IPA_SMMU_CBAR_S1_BYPASS 0x10000u
#define IPA_SMMU_AP_SID         0x4a0u

struct ipa_smmu_ops {
	void (*lock)(void);
	void (*unlock)(void);
	bool (*bank_retained)(uint32_t bank);
	uint32_t (*rd)(uint32_t off);
	void (*wr)(uint32_t off, uint32_t val);
};

struct ipa_smmu_map {
	unsigned slot;
	unsigned bank;
	bool already_matched;
};

/*
 * Map one AP stream ID to a stage-1 bypass context bank. Returns 0 on success (out filled),
 * EINVAL on bad ops, EBUSY when no free SMR slot or context bank is available. The route mutex is
 * held only across the register writes; IDR reads and bank selection prepare before taking it.
 */
static int
ipa_smmu_map_sid(const struct ipa_smmu_ops *ops, uint16_t sid, struct ipa_smmu_map *out)
{
	if (ops == NULL || ops->rd == NULL || ops->wr == NULL || ops->lock == NULL ||
	    ops->unlock == NULL || out == NULL) {
		return EINVAL;
	}
	uint32_t idr0 = ops->rd(IPA_SMMU_IDR0);
	uint32_t idr1 = ops->rd(IPA_SMMU_IDR1);
	uint32_t count = idr0 & 0xffu;
	if (count > 128u) {
		count = 128u;
	}
	uint32_t banks = idr1 & 0xffu;
	uint32_t pages = 1u << (((idr1 >> 28) & 7u) + 1u);
	uint32_t pg_size = (idr1 & (1u << 31)) ? 0x10000u : 0x1000u;
	if (count == 0 || banks < 2 || (pages + banks) * pg_size > IPA_SMMU_SIZE) {
		return EBUSY;
	}

	/* Find an existing match for this SID, or the first free SMR slot. Track banks in use. */
	uint64_t used_banks[2] = { 0, 0 };
	unsigned slot = ~0u;
	unsigned matched_bank = ~0u;
	bool already = false;
	for (uint32_t i = 0; i < count; i++) {
		uint32_t smr = ops->rd(IPA_SMMU_SMR(i));
		uint32_t s2cr = ops->rd(IPA_SMMU_S2CR(i));
		uint32_t mask = (smr >> 16) & 0x7fffu;
		if (!(smr & IPA_SMMU_SMR_VALID)) {
			if (slot == ~0u) {
				slot = i;
			}
			continue;
		}
		uint32_t b = s2cr & 0xffu;
		if (b < 128u) {
			used_banks[b >> 6] |= 1ULL << (b & 63u);
		}
		if (((smr ^ sid) & 0xffffu & ~mask) == 0) {
			slot = i;
			matched_bank = b;
			already = true;
		}
	}
	if (slot == ~0u) {
		return EBUSY;
	}

	/* An existing match keeps its bank; otherwise pick the highest free bank the camera does
	 * not retain and no valid SMR already uses. */
	unsigned bank = ~0u;
	if (already) {
		bank = matched_bank;
	} else {
		for (uint32_t b = banks - 1u; b >= 2u; b--) {
			if (ops->bank_retained != NULL && ops->bank_retained(b)) {
				continue;
			}
			if ((used_banks[b >> 6] & (1ULL << (b & 63u))) != 0) {
				continue;
			}
			bank = b;
			break;
		}
	}
	if (bank == ~0u || bank >= banks) {
		return EBUSY;
	}
	uint32_t cb = (pages + bank) * pg_size;

	ops->lock();
	if (!already) {
		ops->wr(cb, 0);                                   /* SCTLR = 0 */
		ops->wr(IPA_SMMU_CBA2R(bank), 1);                 /* CBA2R: VA64 = 1 */
		ops->wr(IPA_SMMU_CBAR(bank), IPA_SMMU_CBAR_S1_BYPASS);
		ops->wr(IPA_SMMU_S2CR(slot), bank);
		ops->wr(IPA_SMMU_SMR(slot), IPA_SMMU_SMR_VALID | sid);
	}
	uint32_t cbar = ops->rd(IPA_SMMU_CBAR(bank));
	ops->unlock();
	if (cbar != IPA_SMMU_CBAR_S1_BYPASS) {
		return EIO;
	}
	*out = (struct ipa_smmu_map){ .slot = slot, .bank = bank, .already_matched = already };
	return 0;
}

#endif /* _ANNIBALE_IPA_SMMU_INC_ */
