/*
 * Bounded 4 MiB write-combined sliding-window helpers shared by modem/IPA and
 * ADSP firmware staging. Keeping each ml_io_map_unmappable() window <= 4 MiB
 * prevents VMGO_SMALL_CONFIG from requesting 256 MiB guard-object chunks inside
 * the 1024 MiB kmem_io range.
 */
#ifndef _ANNIBALE_CARVEOUT_H_
#define _ANNIBALE_CARVEOUT_H_

#define ANNIBALE_CARVEOUT_MAP_CHUNK  0x00400000ULL

static inline void
annibale_wcomb_copy(volatile uint8_t *dst, const uint8_t *src, uint32_t len)
{
	uint32_t i = 0;

	while (i < len && (((uintptr_t)(dst + i)) & 7UL) != 0) {
		dst[i] = src[i];
		i++;
	}
	while (i + 8u <= len) {
		uint64_t w;
		memcpy(&w, src + i, sizeof(w));
		*(volatile uint64_t *)(dst + i) = w;
		i += 8u;
	}
	while (i < len) {
		dst[i] = src[i];
		i++;
	}
}

static inline void
annibale_wcomb_zero(volatile uint8_t *dst, uint32_t len)
{
	uint32_t i = 0;

	while (i < len && (((uintptr_t)(dst + i)) & 7UL) != 0) {
		dst[i++] = 0;
	}
	while (i + 8u <= len) {
		*(volatile uint64_t *)(dst + i) = 0ULL;
		i += 8u;
	}
	while (i < len) {
		dst[i++] = 0;
	}
}

static inline vm_offset_t
annibale_carveout_map_range(uint64_t phys, uint64_t len, vm_size_t *map_sz_out, uint64_t *va_off_out)
{
	uint64_t pa_start, pa_end, span_sz;
	vm_size_t map_sz;

	if (len == 0 || len > UINT64_MAX - (uint64_t)PAGE_MASK ||
	    phys > UINT64_MAX - len - (uint64_t)PAGE_MASK) {
		return 0;
	}
	pa_start = phys & ~(uint64_t)PAGE_MASK;
	pa_end = (phys + len + (uint64_t)PAGE_MASK) & ~(uint64_t)PAGE_MASK;
	span_sz = pa_end - pa_start;
	map_sz = (vm_size_t)span_sz;
	if (pa_end <= pa_start || (uint64_t)map_sz != span_sz) {
		return 0;
	}
	*map_sz_out = map_sz;
	*va_off_out = phys - pa_start;
	return ml_io_map_unmappable((vm_offset_t)pa_start, map_sz, VM_WIMG_WCOMB);
}

static inline bool
annibale_carveout_copy(uint64_t phys, const uint8_t *src, uint32_t len)
{
	uint32_t done = 0;

	while (done < len) {
		uint32_t chunk = len - done;
		vm_size_t map_sz = 0;
		uint64_t va_off = 0;
		vm_offset_t va;

		if (chunk > ANNIBALE_CARVEOUT_MAP_CHUNK) {
			chunk = (uint32_t)ANNIBALE_CARVEOUT_MAP_CHUNK;
		}
		va = annibale_carveout_map_range(phys + done, chunk, &map_sz, &va_off);
		if (va == 0) {
			return false;
		}
		annibale_wcomb_copy((volatile uint8_t *)(va + va_off), src + done, chunk);
		__builtin_arm_dsb(0xf);
		ml_io_unmap(va, map_sz);
		done += chunk;
	}
	return true;
}

static inline bool
annibale_carveout_zero(uint64_t phys, uint64_t len)
{
	uint64_t done = 0;

	while (done < len) {
		uint64_t rem = len - done;
		uint32_t chunk = rem > ANNIBALE_CARVEOUT_MAP_CHUNK ?
		    (uint32_t)ANNIBALE_CARVEOUT_MAP_CHUNK : (uint32_t)rem;
		vm_size_t map_sz = 0;
		uint64_t va_off = 0;
		vm_offset_t va;

		va = annibale_carveout_map_range(phys + done, chunk, &map_sz, &va_off);
		if (va == 0) {
			return false;
		}
		annibale_wcomb_zero((volatile uint8_t *)(va + va_off), chunk);
		__builtin_arm_dsb(0xf);
		ml_io_unmap(va, map_sz);
		done += chunk;
	}
	return true;
}

static inline bool
annibale_carveout_read32(uint64_t phys, uint32_t *val_out)
{
	vm_size_t map_sz = 0;
	uint64_t va_off = 0;
	vm_offset_t va = annibale_carveout_map_range(phys, sizeof(uint32_t), &map_sz, &va_off);

	if (va == 0) {
		return false;
	}
	*val_out = *(volatile const uint32_t *)(va + va_off);
	ml_io_unmap(va, map_sz);
	return true;
}

struct annibale_carveout_stream {
	uint64_t    base_phys;
	uint64_t    total_len;
	uint64_t    win_off;
	uint64_t    win_len;
	vm_offset_t win_va;
	vm_size_t   win_map_sz;
	uint64_t    win_va_off;
};

static inline void
annibale_carveout_stream_close(struct annibale_carveout_stream *st)
{
	if (st != NULL && st->win_va != 0) {
		__builtin_arm_dsb(0xf);
		ml_io_unmap(st->win_va, st->win_map_sz);
		st->win_va = 0;
		st->win_map_sz = 0;
		st->win_va_off = 0;
		st->win_off = 0;
		st->win_len = 0;
	}
}

static inline bool
annibale_carveout_stream_write(void *ctx, uint64_t offset, const uint8_t *data, uint32_t len)
{
	struct annibale_carveout_stream *st = (struct annibale_carveout_stream *)ctx;
	uint32_t done = 0;

	if (st == NULL || (len > 0 && data == NULL) ||
	    offset > st->total_len || (uint64_t)len > st->total_len - offset) {
		return false;
	}
	while (done < len) {
		uint64_t pos = offset + done;
		uint64_t win_off = (pos / ANNIBALE_CARVEOUT_MAP_CHUNK) * ANNIBALE_CARVEOUT_MAP_CHUNK;
		uint64_t rem_total = st->total_len - win_off;
		uint64_t win_len = rem_total > ANNIBALE_CARVEOUT_MAP_CHUNK ?
		    ANNIBALE_CARVEOUT_MAP_CHUNK : rem_total;

		if (st->win_va == 0 || st->win_off != win_off) {
			annibale_carveout_stream_close(st);
			st->win_va = annibale_carveout_map_range(st->base_phys + win_off, win_len,
			    &st->win_map_sz, &st->win_va_off);
			if (st->win_va == 0) {
				return false;
			}
			st->win_off = win_off;
			st->win_len = win_len;
		}
		uint64_t in_win = pos - st->win_off;
		uint64_t avail = st->win_len - in_win;
		uint32_t piece = (uint64_t)(len - done) > avail ? (uint32_t)avail : (len - done);
		annibale_wcomb_copy((volatile uint8_t *)(st->win_va + st->win_va_off + in_win),
		    data + done, piece);
		done += piece;
	}
	return true;
}

#endif /* _ANNIBALE_CARVEOUT_H_ */
