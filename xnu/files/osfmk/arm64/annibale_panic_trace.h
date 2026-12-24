/*
 * Bounded early panic backtrace formatting for osfmk/arm64/loader_return.c.
 * Captures the return addresses above the panic caller (even from interrupt
 * stacks, before SavePanicInfo runs) into the early UFS panic checkpoint.
 * Plain inline C so host tests compile the exact same bytes.
 */
#ifndef _ARM64_ANNIBALE_PANIC_TRACE_H_
#define _ARM64_ANNIBALE_PANIC_TRACE_H_

#include <stddef.h>
#include <stdint.h>

#define ANNIBALE_PANIC_TRACE_MAX_PCS    40u
#define ANNIBALE_PANIC_TRACE_KEEP       8u

/*
 * Format up to ANNIBALE_PANIC_TRACE_KEEP unslid return addresses (low 32 bits
 * in the kernel image, matching 0xfffffff0xxxxxxxx) after CALLER into OUT.
 * Returns the number of bytes written (excluding NUL). If CALLER is not found
 * in PCS[0..N-1], starts from index 0.
 */
static inline size_t
annibale_panic_trace_format(char *out, size_t cap, const uintptr_t *pcs, unsigned n,
    uint64_t caller, uint64_t slide)
{
	if (out == NULL || cap == 0) {
		return 0;
	}
	out[0] = '\0';
	if (pcs == NULL || n == 0) {
		return 0;
	}

	unsigned first = 0;
	while (first < n && (uint64_t)pcs[first] != caller) {
		first++;
	}
	first = first < n ? first + 1u : 0u;

	const unsigned avail = n - first;
	const unsigned count = avail < ANNIBALE_PANIC_TRACE_KEEP ? avail : ANNIBALE_PANIC_TRACE_KEEP;
	if (count == 0) {
		return 0;
	}

	static const char arrow[] = " <-";
	size_t len = 0;
	if (cap <= sizeof(arrow) + 9u) {
		return 0;
	}
	for (size_t i = 0; i < sizeof(arrow) - 1u; i++) {
		out[len++] = arrow[i];
	}
	for (unsigned i = 0; i < count && len + 9u < cap; i++) {
		const uint32_t pc = (uint32_t)((uint64_t)pcs[first + i] - slide);
		out[len++] = ' ';
		for (int shift = 28; shift >= 0; shift -= 4) {
			out[len++] = "0123456789abcdef"[(pc >> shift) & 0xfu];
		}
	}
	out[len] = '\0';
	return len;
}

#endif /* _ARM64_ANNIBALE_PANIC_TRACE_H_ */
