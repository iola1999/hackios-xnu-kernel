#!/usr/bin/env python3
"""CTR_EL0 policy (osfmk/arm64/ctr_el0_policy.h): the combined register and the operations a code page gets.

The sequence is the production macro with its cache and barrier instructions replaced by entries in a
log, so this needs an arm64 host; elsewhere only the combination is checked."""
import pathlib
import platform
import subprocess
import tempfile

root = pathlib.Path(__file__).resolve().parents[2]
header = root / "xnu/files/osfmk/arm64/ctr_el0_policy.h"

C = r'''
#include <assert.h>
#include <stdio.h>
#include "policy.h"

#define RES1            (1ull << 31)
#define PIPT            (3ull << 14)
#define VIPT            (2ull << 14)
#define IDC             (1ull << 28)
#define DIC             (1ull << 29)
#define LINES(i, d)     ((uint64_t)(i) | (uint64_t)(d) << 16)

#if SEQUENCE
/* log entries below any address used here */
enum { CLEAN = 1, ALL = 3, DSB_ISH = 4, ISB = 5 };
extern uint64_t *sync_region(uint64_t va, uint64_t length, uint64_t ctr, uint64_t *log);

static void
check(uint64_t ctr, uint64_t va, uint64_t length, bool clean, uint64_t line, bool all)
{
	static uint64_t log[20000];
	uint64_t *at = log, *end = sync_region(va, length, ctr, log);

	if (clean) {
		assert(at[0] == CLEAN && at[1] == va && at[2] == length);
		at += 3;
	} else {
		assert(*at++ == DSB_ISH);
	}
	if (all) {
		assert(*at++ == ALL);
	} else {
		if (line != 0) {
			for (uint64_t a = va & ~(line - 1); a < va + length; a += line) {
				assert(*at++ == a);
			}
			assert(*at++ == DSB_ISH);
		}
		assert(*at++ == ISB);
	}
	assert(at == end);
}
#endif

int
main(void)
{
	const uint64_t pipt = RES1 | PIPT | LINES(4, 4);

	/* the first processor's register as it is, less the fields nothing here uses */
	assert(ctr_el0_combine(0, pipt | 4ull << 24 | 4ull << 20 | 1ull << 32) == pipt);
	assert(ctr_el0_combine(pipt, pipt) == pipt);
	/* one processor that is not PIPT decides for all, in either order and whatever its type */
	for (uint64_t type = 0; type < 3; type++) {
		uint64_t other = RES1 | type << 14 | LINES(4, 4);

		assert((ctr_el0_combine(pipt, other) & PIPT) != PIPT);
		assert((ctr_el0_combine(other, pipt) & PIPT) != PIPT);
		assert((ctr_el0_combine(ctr_el0_combine(other, pipt), pipt) & PIPT) != PIPT);
	}
	/* the shortest lines; DIC and IDC only where every processor has them */
	assert(ctr_el0_combine(RES1 | PIPT | LINES(4, 5), RES1 | PIPT | LINES(5, 4)) == pipt);
	assert(ctr_el0_combine(pipt | IDC | DIC, pipt | IDC) == (pipt | IDC));
	assert(ctr_el0_combine(pipt | IDC | DIC, pipt | IDC | DIC) == (pipt | IDC | DIC));

#if SEQUENCE
	/* nobody counted in yet, and types other than PIPT: all of it */
	check(0, 0x10000, 16384, true, 0, true);
	check(RES1 | VIPT | LINES(4, 4), 0x10000, 16384, true, 0, true);
	check(RES1 | VIPT | IDC | LINES(4, 4), 0x10000, 16384, false, 0, true);
	/* PIPT: a page, 256 lines of 64 bytes, and 512 of 32 */
	check(pipt, 0x10000, 16384, true, 64, false);
	check(RES1 | PIPT | LINES(3, 4), 0x10000, 16384, true, 32, false);
	/* one instruction, in one line and across the end of one; the last byte of a line */
	check(pipt, 0x1003c, 4, true, 64, false);
	check(pipt, 0x1003e, 4, true, 64, false);
	check(pipt, 0x1007f, 1, true, 64, false);
	/* IDC: the stores are waited for all the same; DIC: no invalidation, of any type */
	check(pipt | IDC, 0x10000, 16384, false, 64, false);
	check(pipt | DIC, 0x10000, 16384, true, 0, false);
	check(pipt | IDC | DIC, 0x10000, 16384, false, 0, false);
	check(RES1 | VIPT | DIC | LINES(4, 4), 0x10000, 16384, true, 0, false);
#endif
	puts(SEQUENCE ? "combination and sequence passed" : "combination passed (no arm64 host: sequence skipped)");
	return 0;
}
'''

# uint64_t *sync_region(x0 va, x1 length, x2 ctr, x3 log); x5 is the end of the log
ASM = '''#define EXT(name) _##name
#include "sequence.h"
.macro LOG
	mov		x6, #$0
	str		x6, [x5], #8
.endmacro
	.text
	.align 2
	.globl _sync_region
_sync_region:
	stp		x29, x30, [sp, #-16]!
	mov		x29, sp
	mov		x5, x3
	mov		x10, x2
	ICACHE_SYNC_REGION x10
	mov		x0, x5
	ldp		x29, x30, [sp], #16
	ret
_CleanPoU_DcacheRegion:
	LOG		1
	stp		x0, x1, [x5], #16
	mov		x2, #-1
	mov		x3, #-1
	mov		x4, #-1
	mov		x9, #-1
	ret
_InvalidatePoU_Icache:
	LOG		3
	ret
'''


def replace(text, old, new, count):
    assert text.count(old) == count, (old, text.count(old))
    return text.replace(old, new)


sequence = platform.machine() == "arm64"
text = header.read_text()
with tempfile.TemporaryDirectory() as tmp:
    tmp = pathlib.Path(tmp)
    (tmp / "policy.h").write_text(text)
    (tmp / "main.c").write_text("#include <stdbool.h>\n" + C)
    sources = [tmp / "main.c"]
    if sequence:
        text = replace(text, "ic\t\tivau, x0", "str\t\tx0, [x5], #8", 1)
        text = replace(text, "dsb\t\tish", "LOG\t\t4", 2)
        text = replace(text, "\tisb\n", "\tLOG\t\t5\n", 1)
        (tmp / "sequence.h").write_text(text)
        (tmp / "sequence.S").write_text(ASM)
        sources.append(tmp / "sequence.S")
    subprocess.run(["/usr/bin/cc", "-Wall", "-Wextra", "-Werror", "-fsanitize=undefined",
                    f"-DSEQUENCE={int(sequence)}", *map(str, sources), "-o", str(tmp / "test")], check=True)
    subprocess.run([str(tmp / "test")], check=True, timeout=60)
