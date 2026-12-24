/*
 * apfs_lib.c: where the bytes of a file are.
 */

/*
 * The extents of one stream, in order: the file-system tree's records of it, or on a sealed
 * volume its entries in the extent tree (key: stream id and logical offset; value: length
 * with flags, and the first block).  ext_begin(..., off, ...) starts at the extent that may
 * reach `off`, or earlier.
 */
struct ext_iter {
	struct apfs_cursor cur;
	uint64_t           id;
	bool               fext;
};

static int
fext_seek(struct apfs_btree *tree, uint64_t id, uint64_t off, struct apfs_cursor *cur)
{
	const uint8_t *blk;
	struct node n;
	uint64_t addr = tree->root;
	int error;

	memset(cur, 0, sizeof(*cur));
	cur->tree = tree;
	error = node_at(tree, addr, &blk, &n);
	if (error) {
		return error;
	}
	for (;;) {
		uint32_t lo = 0, hi = n.nkeys, pick;

		if (cur->depth >= APFS_MAX_LEVELS) {
			return EIO;
		}
		cur->node[cur->depth] = addr;
		if (n.nkeys == 0) {
			cur->done = true;
			return 0;
		}
		/* the last entry at or before (id, off), by halving */
		while (lo < hi) {
			uint32_t mid = lo + (hi - lo) / 2;
			const uint8_t *k, *v;
			uint16_t kl, vl;

			error = node_entry(tree, &n, mid, &k, &kl, &v, &vl);
			if (error) {
				return error;
			}
			if (kl < 16) {
				return EIO;
			}
			if (le64(k) < id || (le64(k) == id && le64(k + 8) <= off)) {
				lo = mid + 1;
			} else {
				hi = mid;
			}
		}
		pick = lo > 0 ? lo - 1 : 0;
		cur->index[cur->depth] = pick;
		if (n.leaf) {
			return 0;
		}
		error = node_child_addr(tree, &n, pick, &addr, NULL);
		if (error) {
			return error;
		}
		if (cur->depth + 1 >= APFS_MAX_LEVELS) {
			return EIO;
		}
		cur->depth++;
		error = node_at(tree, addr, &blk, &n);
		if (error) {
			return error;
		}
	}
}

static int
ext_begin(struct apfs_vol *vol, uint64_t id, uint64_t off, struct ext_iter *it)
{
	it->id = id;
	it->fext = vol->has_fext;
	if (it->fext) {
		return fext_seek(&vol->fext, id, off, &it->cur);
	}
	/*
	 * The extent that may cover `off` is the one before the first that starts past it.  It is
	 * in the leaf the seek lands in, because a child's key is the smallest in it.  Reading a
	 * file of n extents from its first extent each time takes n * n steps, with the volume's
	 * lock held.
	 */
	if (off < UINT64_MAX) {
		struct seek_target t = {
			.obj_id = id, .type = APFS_TYPE_FILE_EXTENT, .with_off = true, .off = off + 1
		};
		struct apfs_cursor at;
		struct apfs_rec rec;
		int error = seek_to(&vol->tree, &t, &it->cur);

		if (error) {
			return error;
		}
		if (!it->cur.done && it->cur.index[it->cur.depth] > 0) {
			it->cur.index[it->cur.depth]--;
			at = it->cur;
			error = apfs_cursor_next(&at, &rec);
			if (error) {
				return error;
			}
			if (rec.obj_id == id && rec.type == APFS_TYPE_FILE_EXTENT) {
				return 0;
			}
		}
	}
	/* no extent of this stream starts at or before `off` in that leaf: from its first one */
	return apfs_seek(&vol->tree, id, APFS_TYPE_FILE_EXTENT, &it->cur);
}

/* The next extent; ENOENT after the last. */
static int
ext_next(struct ext_iter *it, uint64_t *logical, uint64_t *length, uint64_t *phys)
{
	struct apfs_rec rec;
	int error;

	for (;;) {
		error = apfs_cursor_next(&it->cur, &rec);
		if (error) {
			return error;
		}
		if (it->fext) {
			uint64_t id;

			if (rec.key_len < 16 || rec.val == NULL || rec.val_len < 16) {
				return EIO;
			}
			id = le64(rec.key);
			if (id < it->id) {
				continue;       /* (the seek may land on the stream before) */
			}
			if (id > it->id) {
				return ENOENT;
			}
		} else {
			if (rec.obj_id != it->id || rec.type != APFS_TYPE_FILE_EXTENT) {
				return ENOENT;
			}
			if (rec.key_len < 16 || rec.val == NULL || rec.val_len < 24) {
				return EIO;
			}
		}
		*logical = le64(rec.key + 8);
		*length = le64(rec.val) & APFS_J_FILE_EXTENT_LEN_MASK;
		*phys = le64(rec.val + 8);
		return 0;
	}
}

int
apfs_extent_at(struct apfs_vol *vol, uint64_t stream_id, uint64_t off,
    struct apfs_extent *ext)
{
	struct ext_iter it;
	uint64_t logical, length, phys;
	int error;

	error = ext_begin(vol, stream_id, off, &it);
	if (error) {
		return error;
	}
	/*
	 * The seek lands at or before the extent wanted (a tree keyed by offset cannot be
	 * asked for "the one containing"), so step forward until one covers `off`.
	 */
	for (;;) {
		error = ext_next(&it, &logical, &length, &phys);
		if (error) {
			return error;
		}
		if (length == 0 || (length % vol->nx->block_size) != 0 ||
		    (logical % vol->nx->block_size) != 0) {
			return EIO;     /* an extent of APFS begins and ends on a block */
		}
		if (off < logical) {
			return ENOENT;          /* a gap in the records: not a hole, damage */
		}
		if (off < logical + length) {
			ext->logical = logical;
			ext->length = length;
			ext->phys = phys;
			return 0;
		}
	}
}
