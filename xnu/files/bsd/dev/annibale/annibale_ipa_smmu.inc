#ifndef _ANNIBALE_IPA_SMMU_INC_
#define _ANNIBALE_IPA_SMMU_INC_

/*
 * IPA AP stream ID 0x4a0 apps SMMU stage-1 bypass mapping. The route writes share the apps SMMU
 * with audio/camera/iris/PCIe, so selection and programming use the shared route mutex
 * and skip context banks the camera retains. Device preflight still gates this operation
 * on verified stream and context ownership.
 *
 * GR1 starts one SMMU page from the base, as in the camera and FastRPC drivers.
 * The context bank register block starts at (pages + bank) * page_size.
 */

#define IPA_SMMU_PHYS           0x15000000ULL
#define IPA_SMMU_SIZE           0x00100000ULL
#define IPA_SMMU_IDR0           0x020u
#define IPA_SMMU_IDR1           0x024u
#define IPA_SMMU_SMR(n)         (0x800u + 4u * (n))
#define IPA_SMMU_S2CR(n)        (0xc00u + 4u * (n))
#define IPA_SMMU_CBAR(gr1, n)   ((gr1) + 4u * (n))
#define IPA_SMMU_CBA2R(gr1, n)  ((gr1) + 0x800u + 4u * (n))
#define IPA_SMMU_SMR_VALID      (1u << 31)
#define IPA_SMMU_S2CR_TYPE      (3u << 16)
#define IPA_SMMU_CBAR_VMID      0xffu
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
 * EINVAL on bad ops, EBUSY on conflicts or missing resources, EIO on failed bank readback.
 */
static int
ipa_smmu_map_sid(const struct ipa_smmu_ops *ops, uint16_t sid, struct ipa_smmu_map *out)
{
	if (ops == NULL || ops->rd == NULL || ops->wr == NULL || ops->lock == NULL ||
	    ops->unlock == NULL || out == NULL) {
		return EINVAL;
	}
	ops->lock();
	uint32_t idr0 = ops->rd(IPA_SMMU_IDR0);
	uint32_t idr1 = ops->rd(IPA_SMMU_IDR1);
	uint32_t count = idr0 & 0xffu;
	if (count > 128u) {
		count = 128u;
	}
	uint32_t banks = idr1 & 0xffu;
	uint32_t first_s1 = (idr1 >> 16) & 0xffu;
	uint32_t pages = 1u << (((idr1 >> 28) & 7u) + 1u);
	uint32_t pg_size = (idr1 & (1u << 31)) ? 0x10000u : 0x1000u;
	if (count == 0 || banks < 2 || banks > 128u || first_s1 >= banks ||
	    (pages + banks) * pg_size > IPA_SMMU_SIZE) {
		ops->unlock();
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
			if (already || mask != 0 || (s2cr & IPA_SMMU_S2CR_TYPE) != 0) {
				ops->unlock();
				return EBUSY;
			}
			slot = i;
			matched_bank = b;
			already = true;
		}
	}
	if (slot == ~0u) {
		ops->unlock();
		return EBUSY;
	}

	/* Unreferenced banks can still hold firmware or another driver's configuration. */
	unsigned bank = ~0u;
	if (already) {
		bank = matched_bank;
	} else {
		for (uint32_t b = banks - 1u; b >= 2u && b >= first_s1; b--) {
			if (ops->bank_retained != NULL && ops->bank_retained(b)) {
				continue;
			}
			if ((used_banks[b >> 6] & (1ULL << (b & 63u))) != 0 ||
			    ops->rd(IPA_SMMU_CBAR(pg_size, b)) != 0 ||
			    ops->rd(IPA_SMMU_CBA2R(pg_size, b)) != 0) {
				continue;
			}
			bank = b;
			break;
		}
	}
	if (bank >= banks || bank < first_s1) {
		ops->unlock();
		return EBUSY;
	}

	uint32_t cbar_off = IPA_SMMU_CBAR(pg_size, bank);
	uint32_t cba2r_off = IPA_SMMU_CBA2R(pg_size, bank);
	uint32_t cb = (pages + bank) * pg_size;
	if (!already) {
		ops->wr(cba2r_off, 1);                           /* CBA2R: VA64 = 1 */
		ops->wr(cbar_off, IPA_SMMU_CBAR_S1_BYPASS);
	}
	/* Gunyah assigns the VMID when CBAR is written, before the context page is accessed. */
	if ((ops->rd(cbar_off) & ~IPA_SMMU_CBAR_VMID) != IPA_SMMU_CBAR_S1_BYPASS ||
	    ops->rd(cba2r_off) != 1 || (ops->rd(cb) & 1u) != 0) {
		ops->unlock();
		return EIO;
	}
	if (!already) {
		ops->wr(cb, 0);                                  /* SCTLR = 0 */
		ops->wr(IPA_SMMU_S2CR(slot), bank);
		ops->wr(IPA_SMMU_SMR(slot), IPA_SMMU_SMR_VALID | sid);
	}
	ops->unlock();
	*out = (struct ipa_smmu_map){ .slot = slot, .bank = bank, .already_matched = already };
	return 0;
}

#endif /* _ANNIBALE_IPA_SMMU_INC_ */
