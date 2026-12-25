#!/usr/bin/env python3
"""CCSIDR_EL1 geometry (osfmk/arm64/ccsidr_geometry.h): the C decoding and the set/way walk, in both formats.

The walk is the production macro with its system registers replaced by arguments and DC by a store, so
this needs an arm64 host; elsewhere only the C decoding is checked."""
import pathlib
import platform
import subprocess
import tempfile

root = pathlib.Path(__file__).resolve().parents[2]
header = root / "xnu/files/osfmk/arm64/ccsidr_geometry.h"

C = r'''
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "geometry.h"

#define MiB (1024u * 1024u)

/* the 32-bit register, whose bits 31:28 hold a write policy, and the FEAT_CCIDX one */
static uint64_t
raw32(uint32_t line_log2, uint32_t ways, uint32_t sets)
{
	return (line_log2 - 4) | (uint64_t)(ways - 1) << 3 | (uint64_t)(sets - 1) << 13 | 7ull << 28;
}

static uint64_t
raw64(uint32_t line_log2, uint32_t ways, uint32_t sets)
{
	return (line_log2 - 4) | (uint64_t)(ways - 1) << 3 | (uint64_t)(sets - 1) << 32;
}

static void
check(uint64_t raw, bool ccidx, uint32_t line, uint32_t ways, uint32_t sets, uint32_t bytes)
{
	struct ccsidr_geometry g = ccsidr_decode(raw, ccidx);

	assert(g.line_bytes == line && g.ways == ways && g.sets == sets);
	assert(ccsidr_cache_bytes(g) == bytes);
}

#if WALK
extern uint32_t *walk(uint64_t level, uint64_t ccsidr, uint64_t mmfr2, uint32_t *out);

/* Every (way, set) the cache has, once each, and nothing else. */
static void
check_walk(uint32_t level, uint32_t line_log2, uint32_t ways, uint32_t sets, bool ccidx)
{
	uint64_t raw = ccidx ? raw64(line_log2, ways, sets) : raw32(line_log2, ways, sets);
	uint32_t total = ways * sets, bits = 0;
	uint32_t *ops = calloc(total + 1024, sizeof(*ops)), *end;
	unsigned char *seen = calloc(total, 1);

	while ((1u << bits) < ways) {
		bits++;
	}
	/* the other fields of the ID register are set, and must not matter */
	end = walk(level, raw, ccidx ? ~0ull & ~(0xeull << 20) : ~(0xfull << 20), ops);
	assert(end == ops + total);
	for (uint32_t i = 0; i < total; i++) {
		uint32_t way = bits == 0 ? 0 : ops[i] >> (32 - bits);
		uint32_t rest = bits == 0 ? ops[i] : ops[i] & (uint32_t)((1ull << (32 - bits)) - 1);
		uint32_t set = rest >> line_log2;

		assert((rest & ((1u << line_log2) - 1)) == level << 1);
		assert(way < ways && set < sets && !seen[way * sets + set]);
		seen[way * sets + set] = 1;
	}
	free(ops);
	free(seen);
}
#endif

int
main(void)
{
	assert(!mmfr2_has_ccidx(0) && !mmfr2_has_ccidx(~(0xfull << 20)));
	assert(mmfr2_has_ccidx(1ull << 20));

	/* 32-bit format, register values from the Cortex-A53, A57 and A72 manuals */
	check(0x700fe01a, false, 64, 4, 128, 32 * 1024);
	check(0x703fe07a, false, 64, 16, 512, 512 * 1024);
	check(0x201fe012, false, 64, 3, 256, 48 * 1024);
	check(0x70ffe07a, false, 64, 16, 2048, 2 * MiB);
	/* its upper half is reserved and must not leak in */
	check(0xffffffff700fe01a, false, 64, 4, 128, 32 * 1024);

	/* SM8750: 12 MiB of L2, 12 ways of 16384 sets. The 32-bit reading of it is one set. */
	check(raw64(6, 12, 16384), true, 64, 12, 16384, 12 * MiB);
	check(raw64(6, 12, 16384), false, 64, 12, 1, 64 * 12);
	check(raw64(6, 4, 256), true, 64, 4, 256, 64 * 1024);
	check(raw64(6, 4, 512), true, 64, 4, 512, 128 * 1024);
	/* both fields past what the 32-bit format can hold */
	check(raw64(4, 2048, 65536), true, 16, 2048, 65536, 2048u * MiB);

#if WALK
	check_walk(0, 6, 4, 128, false);
	check_walk(1, 6, 16, 2048, false);
	check_walk(0, 6, 3, 256, false);
	check_walk(1, 6, 1, 512, false);
	check_walk(0, 6, 4, 256, true);
	check_walk(1, 6, 12, 16384, true);
	check_walk(1, 7, 1, 8192, true);
	check_walk(2, 6, 11, 6144, true);
	check_walk(1, 6, 1025, 16, true);
#endif
	puts(WALK ? "decoding and set/way walk passed" : "decoding passed (no arm64 host: walk skipped)");
	return 0;
}
'''

# uint32_t *walk(x0 level, x1 ccsidr, x2 mmfr2, x3 out): the macro clobbers x2 and x9-x12
ASM = '''#include "walk.h"
	.text
	.align 2
	.globl _walk
_walk:
	mov		x4, x2
	DCACHE_SET_WAY_LEVEL csw, x0
	mov		x0, x3
	ret
'''


def replace_once(text, old, new):
    assert text.count(old) == 1, (old, text.count(old))
    return text.replace(old, new)


walk = platform.machine() == "arm64"
text = header.read_text()
with tempfile.TemporaryDirectory() as tmp:
    tmp = pathlib.Path(tmp)
    (tmp / "geometry.h").write_text(text)
    (tmp / "main.c").write_text(C)
    sources = [tmp / "main.c"]
    if walk:
        for old, new in (("msr\t\tCSSELR_EL1, $0", "nop"),
                         ("mrs\t\t$0, CCSIDR_EL1", "mov\t\t$0, x1"),
                         ("mrs\t\t$1, ID_AA64MMFR2_EL1", "mov\t\t$1, x4"),
                         ("dc\t\t$0, x2", "str\t\tw2, [x3], #4")):
            text = replace_once(text, old, new)
        (tmp / "walk.h").write_text(text)
        (tmp / "walk.S").write_text(ASM)
        sources.append(tmp / "walk.S")
    subprocess.run(["/usr/bin/cc", "-Wall", "-Wextra", "-Werror", "-fsanitize=undefined", f"-DWALK={int(walk)}",
                    *map(str, sources), "-o", str(tmp / "test")], check=True)
    subprocess.run([str(tmp / "test")], check=True, timeout=60)
