#ifndef _ANNIBALE_GSI_RINGS_H_
#define _ANNIBALE_GSI_RINGS_H_

#ifdef KERNEL
#include <sys/errno.h>
#else
#include <errno.h>
#endif
#include <stdbool.h>
#include <stdint.h>

/* Bounds enforced by the SM8750 vendor GSI 5.5 driver. */
enum { GSI_EVENT_RING_MAX = 31, GSI_CHANNEL_MAX = 36 };

enum gsi_ring_state {
	GSI_RING_FREE,
	GSI_RING_ALLOCATING,
	GSI_RING_ALLOCATED,
	GSI_RING_RELEASING,
};

enum gsi_ring_result {
	GSI_RING_CONFIRMED,
	GSI_RING_REJECTED_UNCHANGED,
	GSI_RING_INDETERMINATE,
};

struct gsi_event_ring {
	uint64_t channels;
	enum gsi_ring_state state;
	bool shared;
};

struct gsi_event_rings {
	uint32_t available;
	unsigned capacity;
	struct gsi_event_ring rings[GSI_EVENT_RING_MAX];
};

/*
 * The AP GSI control path serializes changes. Initialize a new pool after
 * establishing EE ownership. The mask contains only available AP rings and
 * excludes reserved or inherited rings.
 */
static inline int
gsi_event_rings_init(struct gsi_event_rings *pool, unsigned capacity, uint32_t available)
{
	if (capacity == 0 || capacity > GSI_EVENT_RING_MAX || (available >> capacity) != 0) {
		return EINVAL;
	}
	*pool = (struct gsi_event_rings){ .available = available, .capacity = capacity };
	return 0;
}

static inline int
gsi_event_reserve(struct gsi_event_rings *pool, bool shared, unsigned *ring_id)
{
	for (unsigned id = 0; id < pool->capacity; id++) {
		struct gsi_event_ring *ring = &pool->rings[id];
		if ((pool->available & (UINT32_C(1) << id)) && ring->state == GSI_RING_FREE) {
			*ring = (struct gsi_event_ring){ .state = GSI_RING_ALLOCATING, .shared = shared };
			*ring_id = id;
			return 0;
		}
	}
	return ENOSPC;
}

/*
 * Match the command and ring against the current hardware state. A timeout
 * retains the reservation until a conclusive result or a verified EE reset.
 */
static inline int
gsi_event_alloc_done(struct gsi_event_rings *pool, unsigned ring_id, enum gsi_ring_result result)
{
	if (ring_id >= pool->capacity || pool->rings[ring_id].state != GSI_RING_ALLOCATING) {
		return EINVAL;
	}
	struct gsi_event_ring *ring = &pool->rings[ring_id];
	switch (result) {
	case GSI_RING_CONFIRMED:
		ring->state = GSI_RING_ALLOCATED;
		return 0;
	case GSI_RING_REJECTED_UNCHANGED:
		*ring = (struct gsi_event_ring){ 0 };
		return 0;
	case GSI_RING_INDETERMINATE:
		return EAGAIN;
	}
	return EINVAL;
}

/* Reserve the reference before the AP channel programs ERINDEX. */
static inline int
gsi_event_claim_channel(struct gsi_event_rings *pool, unsigned ring_id, unsigned channel_id)
{
	if (ring_id >= pool->capacity || channel_id >= GSI_CHANNEL_MAX ||
	    pool->rings[ring_id].state != GSI_RING_ALLOCATED) {
		return EINVAL;
	}
	uint64_t channel_bit = UINT64_C(1) << channel_id;
	for (unsigned id = 0; id < pool->capacity; id++) {
		if ((pool->rings[id].channels & channel_bit) != 0) {
			return EBUSY;
		}
	}
	struct gsi_event_ring *ring = &pool->rings[ring_id];
	uint64_t channels = ring->channels;
	if (channels != 0 && (!ring->shared || (channels & (channels - 1)) != 0)) {
		return EBUSY;
	}
	ring->channels |= channel_bit;
	return 0;
}

/*
 * Drop a reference only after confirming that the channel cannot use this ring.
 * This covers a definitive bind rejection or a completed stop and detach.
 */
static inline int
gsi_event_drop_channel(struct gsi_event_rings *pool, unsigned ring_id, unsigned channel_id, bool detached)
{
	if (ring_id >= pool->capacity || channel_id >= GSI_CHANNEL_MAX ||
	    pool->rings[ring_id].state != GSI_RING_ALLOCATED) {
		return EINVAL;
	}
	struct gsi_event_ring *ring = &pool->rings[ring_id];
	uint64_t channel_bit = UINT64_C(1) << channel_id;
	if ((ring->channels & channel_bit) == 0) {
		return EINVAL;
	}
	if (!detached) {
		return EAGAIN;
	}
	ring->channels &= ~channel_bit;
	return 0;
}

/* Stop the IRQ or polling consumer before issuing the release command. */
static inline int
gsi_event_begin_release(struct gsi_event_rings *pool, unsigned ring_id, bool consumer_idle)
{
	if (ring_id >= pool->capacity || pool->rings[ring_id].state != GSI_RING_ALLOCATED) {
		return EINVAL;
	}
	struct gsi_event_ring *ring = &pool->rings[ring_id];
	if (ring->channels != 0 || !consumer_idle) {
		return EBUSY;
	}
	ring->state = GSI_RING_RELEASING;
	return 0;
}

/* Release DMA storage only after GSI_RING_CONFIRMED for this command. */
static inline int
gsi_event_release_done(struct gsi_event_rings *pool, unsigned ring_id, enum gsi_ring_result result)
{
	if (ring_id >= pool->capacity || pool->rings[ring_id].state != GSI_RING_RELEASING) {
		return EINVAL;
	}
	struct gsi_event_ring *ring = &pool->rings[ring_id];
	switch (result) {
	case GSI_RING_CONFIRMED:
		*ring = (struct gsi_event_ring){ 0 };
		return 0;
	case GSI_RING_REJECTED_UNCHANGED:
		ring->state = GSI_RING_ALLOCATED;
		return 0;
	case GSI_RING_INDETERMINATE:
		return EAGAIN;
	}
	return EINVAL;
}

#endif /* _ANNIBALE_GSI_RINGS_H_ */
