/*
 * CCSIDR_EL1 decoding for osfmk/arm/cpuid.c (C) and osfmk/arm64/caches_asm.s (set/way maintenance).
 *
 * ID_AA64MMFR2_EL1.CCIDX selects the register's layout (Arm ARM, FEAT_CCIDX):
 *
 *              LineSize   Associativity - 1   NumSets - 1
 *   CCIDX = 0   [2:0]          [12:3]            [27:13]
 *   CCIDX != 0  [2:0]          [23:3]            [55:32]
 *
 * LineSize is log2(bytes) - 4 in both. Plain inline C and macros so that host tests build the same code
 * (tools/tests/test-ccsidr-geometry.py).
 */
#ifndef _ARM64_CCSIDR_GEOMETRY_H_
#define _ARM64_CCSIDR_GEOMETRY_H_

#define MMFR2_CCIDX_SHIFT       20
#define MMFR2_CCIDX_MASK        0xf

#ifndef __ASSEMBLER__

#include <stdbool.h>
#include <stdint.h>

struct ccsidr_geometry {
	uint32_t line_bytes;
	uint32_t ways;
	uint32_t sets;
};

static inline bool
mmfr2_has_ccidx(uint64_t mmfr2)
{
	return ((mmfr2 >> MMFR2_CCIDX_SHIFT) & MMFR2_CCIDX_MASK) != 0;
}

static inline struct ccsidr_geometry
ccsidr_decode(uint64_t ccsidr, bool ccidx)
{
	struct ccsidr_geometry g = {
		.line_bytes = 16u << (ccsidr & 0x7),
		.ways = (uint32_t)((ccsidr >> 3) & (ccidx ? 0x1fffff : 0x3ff)) + 1,
		.sets = (uint32_t)((ccsidr >> (ccidx ? 32 : 13)) & (ccidx ? 0xffffff : 0x7fff)) + 1,
	};

	return g;
}

static inline uint32_t
ccsidr_cache_bytes(struct ccsidr_geometry g)
{
	return g.line_bytes * g.ways * g.sets;
}

#else /* __ASSEMBLER__ */

/*
 * The fields of a DC CSW/CISW operand for one cache level.
 *	$0: Cache level, starting from 0. Overwritten
 *	$1: Output register for set increment
 *	$2: Output register for last set, in place
 *	$3: Output register for way increment. 1 << 32 for a direct-mapped cache, which has no way field
 *	$4: Output register for last way, in place
 */
.macro GET_CACHE_CONFIG
	lsl		$0, $0, #1
	msr		CSSELR_EL1, $0						// Select appropriate cache
	isb											// Synchronize context

	mrs		$0, CCSIDR_EL1
	mrs		$1, ID_AA64MMFR2_EL1
	tst		$1, #(MMFR2_CCIDX_MASK << MMFR2_CCIDX_SHIFT)
	ubfx	$2, $0, #13, #15					// extract number of sets - 1
	ubfx	$3, $0, #32, #24
	csel	$2, $2, $3, eq
	ubfx	$4, $0, #3, #10						// extract number of ways - 1
	ubfx	$3, $0, #3, #21
	csel	$4, $4, $3, eq

	and		$0, $0, #7							// extract log2(line size) - 4
	add		$0, $0, #4							// calculate log2(line size)
	mov		$1, #1
	lsl		$1, $1, $0							// calculate set increment
	lsl		$2, $2, $0							// calculate last set

	clz		$0, $4								// the way field ends at bit 31:
	sub		$0, $0, #32							// it starts at 32 - ceil(log2(ways))
	mov		$3, #1
	lsl		$3, $3, $0							// calculate way increment
	lsl		$4, $4, $0							// calculate last way
.endmacro

/*
 * One cache level by set and way, exactly the ways and sets it has: an operand beyond them is
 * CONSTRAINED UNPREDICTABLE, and the number of ways need not be a power of two.
 *	$0: 'dc' set/way variant, e.g. csw or cisw
 *	$1: Register with the cache level, starting from 0
 * Clobbers x2, x9-x12.
 */
.macro DCACHE_SET_WAY_LEVEL
	mov		x2, $1
	GET_CACHE_CONFIG x2, x9, x10, x11, x12
	orr		x12, x12, $1, lsl #1				// level field for cisw/csw, bits 1:3
2:
	orr		x2, x12, x10						// last set of this way
3:
	dc		$0, x2								// clean dcache line by way/set
	cmp		x2, x12
	sub		x2, x2, x9							// decrement set index
	b.ne	3b
	subs	x12, x12, x11						// decrement way; borrows after way 0
	b.hs	2b
.endmacro

#endif /* __ASSEMBLER__ */

#endif /* _ARM64_CCSIDR_GEOMETRY_H_ */
