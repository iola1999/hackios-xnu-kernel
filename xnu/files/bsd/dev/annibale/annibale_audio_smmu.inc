/* The apps SMMU's stage-1 bypass for the audio DSP's DMA (included by annibale_audio_reach.c) */

#define APPS_SMMU_PHYS          0x15000000UL
#define APPS_SMMU_SIZE          0x00100000UL
#define SMMU_IDR0               0x020u
#define SMMU_IDR1               0x024u
#define SMMU_SMR(n)             (0x800u + 4u * (n))
#define SMMU_S2CR(n)            (0xc00u + 4u * (n))
#define SMMU_CBAR(n)            (0x1000u + 4u * (n))
#define SMMU_CBA2R(n)           (0x1800u + 4u * (n))
#define SMMU_SMR_VALID          (1u << 31)

static vm_offset_t smmu_vbase;

static inline uint32_t
smmu_rd(vm_offset_t off)
{
	return *(volatile uint32_t *)(smmu_vbase + off);
}

static inline void
smmu_wr(vm_offset_t off, uint32_t val)
{
	*(volatile uint32_t *)(smmu_vbase + off) = val;
	__builtin_arm_dsb(0xf);
}

/* SMMU stage-1 bypass configuration for LPASS audio stream IDs */
static bool
smmu_configure_bypass_route(uint16_t stream)
{
	uint32_t idr0 = smmu_rd(SMMU_IDR0);
	uint32_t idr1 = smmu_rd(SMMU_IDR1);
	uint32_t count = MIN(idr0 & 0xffu, 128u);
	uint32_t banks = idr1 & 0xffu;
	uint32_t pages = 1u << (((idr1 >> 28) & 7u) + 1u);
	uint32_t bank = banks > 0 ? banks - 1u : 0u;
	uint32_t pg_size = (idr1 & (1u << 31)) ? 0x10000u : 0x1000u;
	uint32_t cb = (pages + bank) * pg_size;
	uint32_t slot = ~0u;
	bool already_matched = false;

	for (uint32_t i = 0; i < count; i++) {
		uint32_t smr = smmu_rd(SMMU_SMR(i));
		uint32_t s2cr = smmu_rd(SMMU_S2CR(i));
		uint32_t mask = (smr >> 16) & 0x7fffu;

		if (!(smr & SMMU_SMR_VALID)) {
			if (slot == ~0u) {
				slot = i;
			}
			continue;
		}
		if (((smr ^ stream) & 0xffffu & ~mask) == 0) {
			if (((s2cr >> 16) & 3u) == 0 && (s2cr & 0xffu) == bank) {
				already_matched = true;
				slot = i;
				break;
			}
			say("stream %#x already has a route: slot %u, SMR %#x, S2CR %#x\n", stream, i, smr, s2cr);
			return true;
		}
	}
	if (slot == ~0u) {
		say("no free SMMU stream match slot for stream %#x\n", stream);
		return false;
	}
	smmu_wr(cb, 0);                 /* SCTLR = 0 */
	smmu_wr(SMMU_CBA2R(bank), 1);   /* VA64 = 1 */
	smmu_wr(SMMU_CBAR(bank), 0x10000u);

	if (!already_matched) {
		smmu_wr(SMMU_S2CR(slot), bank);
		smmu_wr(SMMU_SMR(slot), SMMU_SMR_VALID | stream);
	}
	say("stream %#x configured for SMMU bypass: slot %u, context bank %u\n", stream, slot, bank);
	return true;
}

static bool
smmu_configure_bypass(uint16_t stream)
{
	if (smmu_vbase == 0) {
		smmu_vbase = ml_io_map(APPS_SMMU_PHYS, APPS_SMMU_SIZE);
		if (smmu_vbase == 0) {
			say("failed to map apps SMMU\n");
			return false;
		}
	}
	annibale_apps_smmu_lock();
	bool configured = smmu_configure_bypass_route(stream);
	annibale_apps_smmu_unlock();
	return configured;
}

/* For another driver whose device is given physical addresses. */
bool
annibale_apps_smmu_bypass(uint16_t stream)
{
	return smmu_configure_bypass(stream);
}
