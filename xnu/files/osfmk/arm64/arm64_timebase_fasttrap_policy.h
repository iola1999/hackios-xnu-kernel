/*
 * EL0 mach_absolute_time / mach_continuous_time fast-trap contract and
 * timebase scaling helpers for BCM2837 / SM8750 (annibale).
 * Shared between osfmk/arm64/locore.s and host tests.
 */
#ifndef _ARM64_ARM64_TIMEBASE_FASTTRAP_POLICY_H_
#define _ARM64_ARM64_TIMEBASE_FASTTRAP_POLICY_H_

/*
 * AArch64 SVC #0x80 ESR_EL1 encoding:
 *   EC  = 0x15 (ESR_EC_SVC_64) at bits [31:26] -> 0x54000000
 *   IL  = 1    (32-bit insn)   at bit  25      -> 0x02000000
 *   ISS = 0x80 (SWI_SYSCALL)   at bits [15:0]  -> 0x00000080
 */
#define ARM64_FASTTRAP_ESR_SVC64_SWI80_HI   0x5600
#define ARM64_FASTTRAP_ESR_SVC64_SWI80_LO   0x0080
#define ARM64_FASTTRAP_ESR_SVC64_SWI80      0x56000080ULL

/* Negated Mach ARM timebase trap numbers (cmn w16, #imm checks w16 == -imm). */
#define ARM64_FASTTRAP_MACH_ABSTIME_NEG     3
#define ARM64_FASTTRAP_MACH_CONTTIME_NEG    4

/*
 * kdebug filter constants matching sleh_synchronous()'s sole tracepoint on
 * EL0 SVC #0x80 (DBG_MACH=0x01, DBG_MACH_EXCP_SYNC_ARM=0x03 -> CSC 0x0103).
 * Verified at compile time via _Static_assert in bsd/kern/kdebug.c.
 */
#define ARM64_FASTTRAP_KDEBUG_TRACE_BIT     0
#define ARM64_FASTTRAP_KDEMIT_DISABLE       0
#define ARM64_FASTTRAP_KDEMIT_TYPEFILTER    2
#define ARM64_FASTTRAP_KDBG_SYNC_ARM_CSC    0x0103
#define ARM64_FASTTRAP_KDBG_SYNC_ARM_BYTE   (ARM64_FASTTRAP_KDBG_SYNC_ARM_CSC >> 3)
#define ARM64_FASTTRAP_KDBG_SYNC_ARM_BIT    (ARM64_FASTTRAP_KDBG_SYNC_ARM_CSC & 7)

#ifndef __ASSEMBLER__

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef enum {
	ARM64_FASTTRAP_FALLBACK = 0,
	ARM64_FASTTRAP_SCALE_1TO1 = 1,
	ARM64_FASTTRAP_SCALE_5TO4 = 2,
} arm64_fasttrap_mode_t;

static inline bool
arm64_fasttrap_matches_trap_num(int32_t w16, bool allow_conttime)
{
	if (w16 == -ARM64_FASTTRAP_MACH_ABSTIME_NEG) {
		return true;
	}
	if (allow_conttime && w16 == -ARM64_FASTTRAP_MACH_CONTTIME_NEG) {
		return true;
	}
	return false;
}

static inline bool
arm64_fasttrap_kdebug_traced(uint32_t kdebug_en, uint32_t kdc_emit,
    const uint8_t *typefilter)
{
	if ((kdebug_en & (1u << ARM64_FASTTRAP_KDEBUG_TRACE_BIT)) == 0u) {
		return false;
	}
	if (kdc_emit == ARM64_FASTTRAP_KDEMIT_DISABLE) {
		return false;
	}
	if (kdc_emit != ARM64_FASTTRAP_KDEMIT_TYPEFILTER) {
		return true;
	}
	if (typefilter == NULL) {
		return true;
	}
	return (typefilter[ARM64_FASTTRAP_KDBG_SYNC_ARM_BYTE] &
	    (uint8_t)(1u << ARM64_FASTTRAP_KDBG_SYNC_ARM_BIT)) != 0u;
}

static inline arm64_fasttrap_mode_t
arm64_fasttrap_classify(uint64_t esr_el1, int32_t w16, bool allow_conttime,
    uint32_t kdebug_en, uint32_t kdc_emit, const uint8_t *typefilter,
    uint32_t tb_validation, uint32_t pending_ast, uint32_t scale_125)
{
	if (!arm64_fasttrap_matches_trap_num(w16, allow_conttime)) {
		return ARM64_FASTTRAP_FALLBACK;
	}
	if (esr_el1 != ARM64_FASTTRAP_ESR_SVC64_SWI80) {
		return ARM64_FASTTRAP_FALLBACK;
	}
	if (arm64_fasttrap_kdebug_traced(kdebug_en, kdc_emit, typefilter) ||
	    tb_validation != 0u || pending_ast != 0u) {
		return ARM64_FASTTRAP_FALLBACK;
	}
	return scale_125 != 0u ? ARM64_FASTTRAP_SCALE_5TO4 : ARM64_FASTTRAP_SCALE_1TO1;
}

/*
 * Scale hardware counter ticks (19.2 MHz -> 24 MHz when scale_125 != 0) and add
 * per-CPU cpu_base_timebase. counter + (counter >> 2) is bit-for-bit identical
 * to (counter / 4) * 5 + (counter % 4) * 5 / 4 for all uint64_t.
 */
static inline uint64_t
arm64_timebase_from_counter_with_base(uint64_t counter, uint32_t scale_125,
    uint64_t cpu_base_timebase)
{
	uint64_t scaled = scale_125 != 0u ? counter + (counter >> 2) : counter;
	return scaled + cpu_base_timebase;
}

static inline uint64_t
arm64_conttime_from_counter(uint64_t counter, uint32_t scale_125,
    uint64_t cpu_base_timebase, uint64_t asleep)
{
	return arm64_timebase_from_counter_with_base(counter, scale_125, cpu_base_timebase) + asleep;
}

#endif /* !__ASSEMBLER__ */
#endif /* _ARM64_ARM64_TIMEBASE_FASTTRAP_POLICY_H_ */
