/*
 * CTR_EL0 for osfmk/arm/cpuid.c (C) and osfmk/arm64/caches_asm.s: what the kernel has to do after it
 * writes instructions, from the cache type register of every processor.
 *
 *   L1Ip = PIPT  an address names a line whatever mapping it is fetched through, so IC IVAU by the
 *                kernel's own address is enough. With any other type only IC IALLUIS reaches the
 *                lines of the other mappings.
 *   IDC          DC CVAU is not needed before the instruction side sees the data
 *   DIC          no invalidation of the instruction cache is needed either
 *
 * IC IVAU and DC CVAU are broadcast to the inner shareable domain, so one processor works for all of
 * them, and what it does has to hold for each. Hence the combination of all their registers; IC IVAU
 * steps by the shortest line among them. Plain inline C and macros so that host tests build the same
 * code (tools/tests/test-ctr-el0-policy.py).
 */
#ifndef _ARM64_CTR_EL0_POLICY_H_
#define _ARM64_CTR_EL0_POLICY_H_

#define CTR_IMINLINE_SHIFT      0               /* log2 of the line in 4-byte words */
#define CTR_L1IP_SHIFT          14
#define CTR_L1IP_PIPT           3
#define CTR_DMINLINE_SHIFT      16
#define CTR_IDC_SHIFT           28
#define CTR_DIC_SHIFT           29

#ifndef __ASSEMBLER__

#include <stdint.h>

/* `all` is 0 until the first processor has been counted in; the register itself is never 0 (bit 31 is RES1). */
static inline uint64_t
ctr_el0_combine(uint64_t all, uint64_t one)
{
	const uint64_t line = 0xf;
	const uint64_t flags = 1ull << 31 | 1ull << CTR_DIC_SHIFT | 1ull << CTR_IDC_SHIFT |
	    (uint64_t)CTR_L1IP_PIPT << CTR_L1IP_SHIFT;
	uint64_t iline, dline;

	if (all == 0) {
		all = one;
	}
	iline = (all >> CTR_IMINLINE_SHIFT) & line;
	dline = (all >> CTR_DMINLINE_SHIFT) & line;
	if (((one >> CTR_IMINLINE_SHIFT) & line) < iline) {
		iline = (one >> CTR_IMINLINE_SHIFT) & line;
	}
	if (((one >> CTR_DMINLINE_SHIFT) & line) < dline) {
		dline = (one >> CTR_DMINLINE_SHIFT) & line;
	}
	/* PIPT is all ones in its field: it survives only where every processor has it */
	return (all & one & flags) | iline << CTR_IMINLINE_SHIFT | dline << CTR_DMINLINE_SHIFT;
}

#else /* __ASSEMBLER__ */

/*
 * Instructions written at [x0, x0 + x1) through the data side, made visible to every processor's
 * fetches. The clean has to complete before the invalidation starts, or a fetch in between could
 * bring the old bytes back; the invalidation has to complete, everywhere, before the ISB. Another
 * processor needs a context synchronization event of its own, such as the return to user space.
 *	$0: Register, x10 or above, with the combined CTR_EL0; 0 before the first processor is counted in
 *	    selects the full sequence. Overwritten
 * Clobbers x0-x4, x9 and, as it calls, lr.
 */
.macro ICACHE_SYNC_REGION
	tbnz	$0, #CTR_IDC_SHIFT, 1f
	bl		EXT(CleanPoU_DcacheRegion)			// DC CVAU by line, DSB SY; keeps x0, x1 and x10
	b		2f
1:
	dsb		ish									// the writes themselves
2:
	tbnz	$0, #CTR_DIC_SHIFT, 4f
	ubfx	x9, $0, #CTR_L1IP_SHIFT, #2
	cmp		x9, #CTR_L1IP_PIPT
	b.ne	5f
	add		x1, x0, x1							// end
	and		$0, $0, #0xf
	mov		x9, #4
	lsl		x9, x9, $0							// line
	sub		x2, x9, #1
	bic		x0, x0, x2
3:
	ic		ivau, x0
	add		x0, x0, x9
	cmp		x0, x1
	b.lo	3b
	dsb		ish
4:
	isb
	b		6f
5:
	bl		EXT(InvalidatePoU_Icache)			// IC IALLUIS between barriers of its own
6:
.endmacro

#endif /* __ASSEMBLER__ */

#endif /* _ARM64_CTR_EL0_POLICY_H_ */
