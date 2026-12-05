#!/usr/bin/env python3
"""Exercise GSI event-ring ownership with synthetic AP capabilities."""
from pathlib import Path
import subprocess
import tempfile


SOURCE = Path(__file__).resolve().parents[2] / "xnu/files/bsd/dev/annibale"
HARNESS = r'''
#include <assert.h>
#include "annibale_gsi_rings.h"

static void test_allocation(void)
{
	struct gsi_event_rings pool;
	unsigned first, second, third;

	assert(gsi_event_rings_init(&pool, 0, 0) == EINVAL);
	assert(gsi_event_rings_init(&pool, 32, 0) == EINVAL);
	assert(gsi_event_rings_init(&pool, 8, 0x100) == EINVAL);
	assert(gsi_event_rings_init(&pool, 8, 0) == 0);
	assert(gsi_event_reserve(&pool, false, &first) == ENOSPC);
	assert(gsi_event_rings_init(&pool, 8, 0x8a) == 0);
	assert(gsi_event_reserve(&pool, false, &first) == 0 && first == 1);
	assert(gsi_event_claim_channel(&pool, first, 3) == EINVAL);
	assert(gsi_event_alloc_done(&pool, first, GSI_RING_INDETERMINATE) == EAGAIN);
	assert(gsi_event_reserve(&pool, false, &second) == 0 && second == 3);
	assert(gsi_event_alloc_done(&pool, second, GSI_RING_REJECTED_UNCHANGED) == 0);
	assert(gsi_event_reserve(&pool, false, &second) == 0 && second == 3);
	assert(gsi_event_reserve(&pool, true, &third) == 0 && third == 7);
	assert(gsi_event_reserve(&pool, false, &third) == ENOSPC && third == 7);
	assert(gsi_event_alloc_done(&pool, first, GSI_RING_CONFIRMED) == 0);
	assert(gsi_event_alloc_done(&pool, first, GSI_RING_CONFIRMED) == EINVAL);
	assert(gsi_event_alloc_done(&pool, 2, GSI_RING_CONFIRMED) == EINVAL);
	assert(gsi_event_alloc_done(&pool, second, GSI_RING_CONFIRMED) == 0);
	assert(gsi_event_claim_channel(&pool, first, 3) == 0);
	assert(gsi_event_claim_channel(&pool, first, 4) == EBUSY);
	assert(gsi_event_claim_channel(&pool, second, 3) == EBUSY);
	assert(gsi_event_claim_channel(&pool, second, 36) == EINVAL);
}

static void test_shared_release(void)
{
	struct gsi_event_rings pool;
	unsigned ring, next;

	assert(gsi_event_rings_init(&pool, 31, 1u << 30) == 0);
	assert(gsi_event_reserve(&pool, true, &ring) == 0 && ring == 30);
	assert(gsi_event_alloc_done(&pool, ring, GSI_RING_CONFIRMED) == 0);
	assert(gsi_event_claim_channel(&pool, ring, 11) == 0);
	assert(gsi_event_claim_channel(&pool, ring, 35) == 0);
	assert(gsi_event_claim_channel(&pool, ring, 4) == EBUSY);
	assert(gsi_event_begin_release(&pool, ring, true) == EBUSY);
	assert(gsi_event_drop_channel(&pool, ring, 11, false) == EAGAIN);
	assert(gsi_event_begin_release(&pool, ring, true) == EBUSY);
	assert(gsi_event_drop_channel(&pool, ring, 11, true) == 0);
	assert(gsi_event_begin_release(&pool, ring, true) == EBUSY);
	assert(gsi_event_drop_channel(&pool, ring, 35, true) == 0);
	assert(gsi_event_begin_release(&pool, ring, false) == EBUSY);
	assert(gsi_event_begin_release(&pool, ring, true) == 0);
	assert(gsi_event_claim_channel(&pool, ring, 4) == EINVAL);
	assert(gsi_event_release_done(&pool, ring, GSI_RING_INDETERMINATE) == EAGAIN);
	assert(gsi_event_reserve(&pool, false, &next) == ENOSPC);
	assert(gsi_event_release_done(&pool, ring, GSI_RING_REJECTED_UNCHANGED) == 0);
	assert(gsi_event_reserve(&pool, false, &next) == ENOSPC);
	assert(gsi_event_begin_release(&pool, ring, true) == 0);
	assert(gsi_event_release_done(&pool, ring, GSI_RING_CONFIRMED) == 0);
	assert(gsi_event_release_done(&pool, ring, GSI_RING_CONFIRMED) == EINVAL);
	assert(gsi_event_reserve(&pool, false, &next) == 0 && next == ring);
	assert(gsi_event_alloc_done(&pool, next, GSI_RING_CONFIRMED) == 0);
	assert(gsi_event_claim_channel(&pool, next, 11) == 0);
	assert(gsi_event_claim_channel(&pool, next, 35) == EBUSY);
}

int main(void)
{
	test_allocation();
	test_shared_release();
	return 0;
}
'''

with tempfile.TemporaryDirectory() as temp:
    source = Path(temp) / "rings.c"
    binary = Path(temp) / "rings"
    source.write_text(HARNESS)
    subprocess.run(
        ["clang", "-std=c17", "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined",
         "-fno-sanitize-recover=all", "-I", SOURCE, source, "-o", binary],
        check=True,
    )
    subprocess.run([binary], check=True)
print("PASS: AP GSI ring allocation, rollback, sharing and release")
