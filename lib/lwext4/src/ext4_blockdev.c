/*
 * Copyright (c) 2013 Grzegorz Kostka (kostka.grzegorz@gmail.com)
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 *
 * - Redistributions of source code must retain the above copyright
 *   notice, this list of conditions and the following disclaimer.
 * - Redistributions in binary form must reproduce the above copyright
 *   notice, this list of conditions and the following disclaimer in the
 *   documentation and/or other materials provided with the distribution.
 * - The name of the author may not be used to endorse or promote products
 *   derived from this software without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE AUTHOR ``AS IS'' AND ANY EXPRESS OR
 * IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED WARRANTIES
 * OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE DISCLAIMED.
 * IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR ANY DIRECT, INDIRECT,
 * INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT
 * NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
 * DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
 * THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF
 * THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

/** @addtogroup lwext4
 * @{
 */
/**
 * @file  ext4_blockdev.c
 * @brief Block device module.
 */

#include <ext4_config.h>
#include <ext4_types.h>
#include <ext4_misc.h>
#include <ext4_errno.h>
#include <ext4_debug.h>

#include <ext4_blockdev.h>
#include <ext4_fs.h>
#include <ext4_journal.h>

#include <string.h>
#include <stdlib.h>

static void ext4_bdif_lock(struct ext4_blockdev *bdev)
{
	if (!bdev->bdif->lock)
		return;

	int r = bdev->bdif->lock(bdev);
	ext4_assert(r == EOK);
}

static void ext4_bdif_unlock(struct ext4_blockdev *bdev)
{
	if (!bdev->bdif->unlock)
		return;

	int r = bdev->bdif->unlock(bdev);
	ext4_assert(r == EOK);
}

static int ext4_bdif_bread(struct ext4_blockdev *bdev, void *buf,
			   uint64_t blk_id, uint32_t blk_cnt)
{
	ext4_bdif_lock(bdev);
	int r = bdev->bdif->bread(bdev, buf, blk_id, blk_cnt);
	bdev->bdif->bread_ctr++;
	/* Added by SOS (lib/lwext4/SOS-CHANGES.md): a block read into ph_bbuf
	 * is the one it holds. */
	if (buf == bdev->bdif->ph_bbuf) {
		bdev->bdif->ph_bbuf_blk = blk_id;
		bdev->bdif->ph_bbuf_held = r == EOK && blk_cnt == 1;
	}
	ext4_bdif_unlock(bdev);
	return r;
}

/* Added by SOS (lib/lwext4/SOS-CHANGES.md): does ph_bbuf hold physical block
 * blk_id as the device has it? */
static bool ext4_bdif_held(const struct ext4_blockdev *bdev, uint64_t blk_id)
{
	return bdev->bdif->ph_bbuf_held && bdev->bdif->ph_bbuf_blk == blk_id;
}

static int ext4_bdif_bwrite(struct ext4_blockdev *bdev, const void *buf,
			    uint64_t blk_id, uint32_t blk_cnt)
{
	/* Changed by SOS (lib/lwext4/SOS-CHANGES.md): nothing reaches the card
	 * after an error inside a transaction or in the journal. */
	/* Added by SOS: ph_bbuf holds the block written from it, when the
	 * write succeeded; a write of anything else over the block it holds,
	 * and any write that failed, end that. */
	const bool own = buf == (const void *)bdev->bdif->ph_bbuf;
	if (bdev->write_error) {
		if (own)
			bdev->bdif->ph_bbuf_held = false;
		return EROFS;
	}
	ext4_bdif_lock(bdev);
	int r = bdev->bdif->bwrite(bdev, buf, blk_id, blk_cnt);
	bdev->bdif->bwrite_ctr++;
	if (own) {
		bdev->bdif->ph_bbuf_blk = blk_id;
		bdev->bdif->ph_bbuf_held = r == EOK && blk_cnt == 1;
	} else if (r != EOK ||
		   (bdev->bdif->ph_bbuf_blk >= blk_id &&
		    bdev->bdif->ph_bbuf_blk - blk_id < blk_cnt)) {
		bdev->bdif->ph_bbuf_held = false;
	}
	ext4_bdif_unlock(bdev);
	return r;
}

int ext4_block_init(struct ext4_blockdev *bdev)
{
	int rc;
	ext4_assert(bdev);
	ext4_assert(bdev->bdif);
	ext4_assert(bdev->bdif->open &&
		   bdev->bdif->close &&
		   bdev->bdif->bread &&
		   bdev->bdif->bwrite);

	bdev->write_error = 0;	/* Changed by SOS: a new mount writes */
	bdev->bdif->ph_bbuf_held = false;	/* Added by SOS */
	bdev->dropped_dirty = 0;
	bdev->drained = false;
	if (bdev->bdif->ph_refctr) {
		bdev->bdif->ph_refctr++;
		return EOK;
	}

	/*Low level block init*/
	rc = bdev->bdif->open(bdev);
	if (rc != EOK)
		return rc;

	bdev->bdif->ph_refctr = 1;
	return EOK;
}

int ext4_block_bind_bcache(struct ext4_blockdev *bdev, struct ext4_bcache *bc)
{
	ext4_assert(bdev && bc);
	bdev->bc = bc;
	bc->bdev = bdev;
	return EOK;
}

int ext4_block_set_lb_size(struct ext4_blockdev *bdev, uint32_t lb_bsize)
{
	/*Logical block size has to be multiply of physical */
	if (!lb_bsize || (lb_bsize % bdev->bdif->ph_bsize))
		return EINVAL;

	bdev->lg_bsize = lb_bsize;
	bdev->lg_bcnt = bdev->part_size / lb_bsize;
	return EOK;
}

int ext4_block_fini(struct ext4_blockdev *bdev)
{
	ext4_assert(bdev);

	if (!bdev->bdif->ph_refctr)
		return EOK;

	bdev->bdif->ph_refctr--;
	if (bdev->bdif->ph_refctr)
		return EOK;

	/*Low level block fini*/
	return bdev->bdif->close(bdev);
}

int ext4_block_flush_buf(struct ext4_blockdev *bdev, struct ext4_buf *buf)
{
	int r;
	struct ext4_bcache *bc = bdev->bc;

	if (ext4_bcache_test_flag(buf, BC_DIRTY) &&
	    ext4_bcache_test_flag(buf, BC_UPTODATE)) {
		r = ext4_blocks_set_direct(bdev, buf->data, buf->lba, 1);
		if (r) {
			if (buf->end_write) {
				/* Changed by SOS (lib/lwext4/SOS-CHANGES.md): the
				 * flag is put back as it was, not cleared: a
				 * shake or a trim that called this is going on. */
				bool dont_shake = bc->dont_shake;
				bc->dont_shake = true;
				buf->end_write(bc, buf, r, buf->end_write_arg);
				bc->dont_shake = dont_shake;
			}

			return r;
		}

		ext4_bcache_remove_dirty_node(bc, buf);
		ext4_bcache_clear_flag(buf, BC_DIRTY);
		if (buf->end_write) {
			bool dont_shake = bc->dont_shake;
			bc->dont_shake = true;
			buf->end_write(bc, buf, r, buf->end_write_arg);
			bc->dont_shake = dont_shake;
		}
	}
	return EOK;
}

int ext4_block_flush_lba(struct ext4_blockdev *bdev, uint64_t lba)
{
	int r = EOK;
	struct ext4_buf *buf;
	struct ext4_block b;
	buf = ext4_bcache_find_get(bdev->bc, &b, lba);
	if (buf) {
		r = ext4_block_flush_buf(bdev, buf);
		ext4_bcache_free(bdev->bc, &b);
	}
	return r;
}

/* Changed by SOS (lib/lwext4/SOS-CHANGES.md): see ext4_blockdev.h. */
void ext4_block_drop_unwritten(struct ext4_blockdev *bdev,
			       struct ext4_buf *buf)
{
	struct ext4_bcache *bc = bdev->bc;
	bool dont_shake = bc->dont_shake;
	if (buf->end_write) {
		bc->dont_shake = true;
		buf->end_write(bc, buf, EROFS, buf->end_write_arg);
		bc->dont_shake = dont_shake;
		buf->end_write = NULL;
		buf->end_write_arg = NULL;
	}
	/* A journal block (BC_TMP) isn't the volume's: not counted. */
	if (ext4_bcache_test_flag(buf, BC_DIRTY) &&
	    !ext4_bcache_test_flag(buf, BC_TMP))
		bdev->dropped_dirty++;
	ext4_bcache_drop_buf(bc, buf);
}

/* Changed by SOS (lib/lwext4/SOS-CHANGES.md): the cache emptied, without a
 * write, so that what it holds next is read from the card. A failed call
 * can leave a changed block clean as well as dirty (a block that couldn't
 * join its transaction, an error path that lets a block go unmarked), so
 * every block goes: those unreferenced now, the rest when let go
 * (BC_DROP). Unreferenced buffers are taken one at a time from the LRU
 * tree rather than walked, so that a callback can't pull one from under
 * the walk. The caller clears `drained` to have it done again. */
void ext4_block_drain(struct ext4_blockdev *bdev)
{
	struct ext4_buf *buf;
	ext4_bcache_mark_drop(bdev->bc);
	while ((buf = ext4_buf_lowest_lru(bdev->bc)))
		ext4_block_drop_unwritten(bdev, buf);
	bdev->drained = true;
}

int ext4_block_cache_shake(struct ext4_blockdev *bdev)
{
	int r = EOK;
	struct ext4_buf *buf;
	if (bdev->bc->dont_shake)
		return EOK;

	bdev->bc->dont_shake = true;

	while (!RB_EMPTY(&bdev->bc->lru_root) &&
		ext4_bcache_is_full(bdev->bc)) {

		buf = ext4_buf_lowest_lru(bdev->bc);
		ext4_assert(buf);
		/* Changed by SOS (lib/lwext4/SOS-CHANGES.md): while writes are
		 * refused, the first time a read needs room the whole cache
		 * goes, unwritten (ext4_block_drain()): what is cached then
		 * matches the card, not a mix of the card and a transaction
		 * that will never reach it. After that, a dirty block (none
		 * is expected) is dropped rather than written. */
		if (bdev->write_error && !bdev->drained) {
			ext4_block_drain(bdev);
			continue;
		}
		if (bdev->write_error &&
		    ext4_bcache_test_flag(buf, BC_DIRTY)) {
			ext4_block_drop_unwritten(bdev, buf);
			continue;
		}
		if (ext4_bcache_test_flag(buf, BC_DIRTY)) {
			r = ext4_block_flush_buf(bdev, buf);
			if (r != EOK)
				break;

		}

		ext4_bcache_drop_buf(bdev->bc, buf);
	}
	bdev->bc->dont_shake = false;
	return r;
}

int ext4_block_get_noread(struct ext4_blockdev *bdev, struct ext4_block *b,
			  uint64_t lba)
{
	bool is_new;
	int r;

	ext4_assert(bdev && b);

	if (!bdev->bdif->ph_refctr) {
		r = EIO;
		goto Fail;
	}

	if (!(lba < bdev->lg_bcnt)) {
		r = ENXIO;
		goto Fail;
	}

	/* Changed by SOS (lib/lwext4/SOS-CHANGES.md): block 0 is the cache's
	 * "no block" (ext4_bcache_free() asserts on it), and no metadata
	 * lives there: a pointer to it is a damaged volume. */
	if (lba == 0) {
		r = EIO;
		goto Fail;
	}

	b->lb_id = lba;

	/*If cache is full we have to (flush and) drop it anyway :(*/
	r = ext4_block_cache_shake(bdev);
	if (r != EOK)
		goto Fail;

	r = ext4_bcache_alloc(bdev->bc, b, &is_new);
	if (r != EOK)
		goto Fail;

	if (!b->data)
		return ENOMEM;

	return EOK;

Fail:
	/* No buffer is held: callers must not release this block. */
	b->lb_id = 0;
	return r;
}

int ext4_block_get(struct ext4_blockdev *bdev, struct ext4_block *b,
		   uint64_t lba)
{
	int r = ext4_block_get_noread(bdev, b, lba);
	if (r != EOK)
		return r;

	if (ext4_bcache_test_flag(b->buf, BC_UPTODATE)) {
		/* Data in the cache is up-to-date.
		 * Reading from physical device is not required */
		return EOK;
	}

	r = ext4_blocks_get_direct(bdev, b->data, lba, 1);
	if (r != EOK) {
		ext4_bcache_free(bdev->bc, b);
		b->lb_id = 0;
		return r;
	}

	/* Mark buffer up-to-date, since
	 * fresh data is read from physical device just now. */
	ext4_bcache_set_flag(b->buf, BC_UPTODATE);
	return EOK;
}

int ext4_block_set(struct ext4_blockdev *bdev, struct ext4_block *b)
{
	ext4_assert(bdev && b);
	ext4_assert(b->buf);

	if (!bdev->bdif->ph_refctr)
		return EIO;

	return ext4_bcache_free(bdev->bc, b);
}

int ext4_blocks_get_direct(struct ext4_blockdev *bdev, void *buf, uint64_t lba,
			   uint32_t cnt)
{
	uint64_t pba;
	uint32_t pb_cnt;

	ext4_assert(bdev && buf);

	pba = (lba * bdev->lg_bsize + bdev->part_offset) / bdev->bdif->ph_bsize;
	pb_cnt = bdev->lg_bsize / bdev->bdif->ph_bsize;

	return ext4_bdif_bread(bdev, buf, pba, pb_cnt * cnt);
}

int ext4_blocks_set_direct(struct ext4_blockdev *bdev, const void *buf,
			   uint64_t lba, uint32_t cnt)
{
	uint64_t pba;
	uint32_t pb_cnt;

	ext4_assert(bdev && buf);

	pba = (lba * bdev->lg_bsize + bdev->part_offset) / bdev->bdif->ph_bsize;
	pb_cnt = bdev->lg_bsize / bdev->bdif->ph_bsize;

	return ext4_bdif_bwrite(bdev, buf, pba, pb_cnt * cnt);
}

int ext4_block_writebytes(struct ext4_blockdev *bdev, uint64_t off,
			  const void *buf, uint32_t len)
{
	return ext4_block_writebytes_last(bdev, off, buf, len, false);
}

/* Changed by SOS (lib/lwext4/SOS-CHANGES.md): a physical block written in part
 * is read first only if ph_bbuf doesn't hold it (it holds the last one written
 * or read in part: where a file written piece by piece goes on), and not at
 * all for the last bytes of a file, behind which nothing needs keeping. */
int ext4_block_writebytes_last(struct ext4_blockdev *bdev, uint64_t off,
			       const void *buf, uint32_t len, bool last)
{
	uint64_t block_idx;
	uint32_t blen;
	uint32_t unalg;
	int r = EOK;

	const uint8_t *p = (void *)buf;

	ext4_assert(bdev && buf);

	if (!bdev->bdif->ph_refctr)
		return EIO;

	if (off + len > bdev->part_size)
		return EINVAL; /*Ups. Out of range operation*/

	block_idx = ((off + bdev->part_offset) / bdev->bdif->ph_bsize);

	/*OK lets deal with the first possible unaligned block*/
	unalg = (off & (bdev->bdif->ph_bsize - 1));
	if (unalg) {

		uint32_t wlen = (bdev->bdif->ph_bsize - unalg) > len
				    ? len
				    : (bdev->bdif->ph_bsize - unalg);

		if (!ext4_bdif_held(bdev, block_idx)) {
			r = ext4_bdif_bread(bdev, bdev->bdif->ph_bbuf,
					    block_idx, 1);
			if (r != EOK)
				return r;
		}

		/* Until the write returns, ph_bbuf is not what the device has. */
		bdev->bdif->ph_bbuf_held = false;
		memcpy(bdev->bdif->ph_bbuf + unalg, p, wlen);
		r = ext4_bdif_bwrite(bdev, bdev->bdif->ph_bbuf, block_idx, 1);
		if (r != EOK)
			return r;

		p += wlen;
		len -= wlen;
		block_idx++;
	}

	/*Aligned data*/
	blen = len / bdev->bdif->ph_bsize;
	if (blen != 0) {
		r = ext4_bdif_bwrite(bdev, p, block_idx, blen);
		if (r != EOK)
			return r;

		p += bdev->bdif->ph_bsize * blen;
		len -= bdev->bdif->ph_bsize * blen;

		block_idx += blen;
	}

	/*Rest of the data*/
	if (len) {
		if (ext4_bdif_held(bdev, block_idx)) {
			/* as the device has it */
		} else if (last) {
			memset(bdev->bdif->ph_bbuf + len, 0,
			       bdev->bdif->ph_bsize - len);
		} else {
			r = ext4_bdif_bread(bdev, bdev->bdif->ph_bbuf,
					    block_idx, 1);
			if (r != EOK)
				return r;
		}

		bdev->bdif->ph_bbuf_held = false;
		memcpy(bdev->bdif->ph_bbuf, p, len);
		r = ext4_bdif_bwrite(bdev, bdev->bdif->ph_bbuf, block_idx, 1);
		if (r != EOK)
			return r;
	}

	return r;
}

int ext4_block_readbytes(struct ext4_blockdev *bdev, uint64_t off, void *buf,
			 uint32_t len)
{
	uint64_t block_idx;
	uint32_t blen;
	uint32_t unalg;
	int r = EOK;

	uint8_t *p = (void *)buf;

	ext4_assert(bdev && buf);

	if (!bdev->bdif->ph_refctr)
		return EIO;

	if (off + len > bdev->part_size)
		return EINVAL; /*Ups. Out of range operation*/

	block_idx = ((off + bdev->part_offset) / bdev->bdif->ph_bsize);

	/*OK lets deal with the first possible unaligned block*/
	unalg = (off & (bdev->bdif->ph_bsize - 1));
	if (unalg) {

		uint32_t rlen = (bdev->bdif->ph_bsize - unalg) > len
				    ? len
				    : (bdev->bdif->ph_bsize - unalg);

		/* Changed by SOS (lib/lwext4/SOS-CHANGES.md): not read again
		 * if ph_bbuf holds it, as it does where a file read piece by
		 * piece goes on. */
		if (!ext4_bdif_held(bdev, block_idx)) {
			r = ext4_bdif_bread(bdev, bdev->bdif->ph_bbuf,
					    block_idx, 1);
			if (r != EOK)
				return r;
		}

		memcpy(p, bdev->bdif->ph_bbuf + unalg, rlen);

		p += rlen;
		len -= rlen;
		block_idx++;
	}

	/*Aligned data*/
	blen = len / bdev->bdif->ph_bsize;

	if (blen != 0) {
		r = ext4_bdif_bread(bdev, p, block_idx, blen);
		if (r != EOK)
			return r;

		p += bdev->bdif->ph_bsize * blen;
		len -= bdev->bdif->ph_bsize * blen;

		block_idx += blen;
	}

	/*Rest of the data*/
	if (len) {
		if (!ext4_bdif_held(bdev, block_idx)) {
			r = ext4_bdif_bread(bdev, bdev->bdif->ph_bbuf,
					    block_idx, 1);
			if (r != EOK)
				return r;
		}

		memcpy(p, bdev->bdif->ph_bbuf, len);
	}

	return r;
}

int ext4_block_cache_flush(struct ext4_blockdev *bdev)
{
	while (!SLIST_EMPTY(&bdev->bc->dirty_list)) {
		int r;
		struct ext4_buf *buf = SLIST_FIRST(&bdev->bc->dirty_list);
		ext4_assert(buf);
		r = ext4_block_flush_buf(bdev, buf);
		if (r != EOK)
			return r;

	}
	return EOK;
}

int ext4_block_cache_write_back(struct ext4_blockdev *bdev, uint8_t on_off)
{
	if (on_off)
		bdev->cache_write_back++;

	if (!on_off && bdev->cache_write_back)
		bdev->cache_write_back--;

	if (bdev->cache_write_back)
		return EOK;

	/*Flush data in all delayed cache blocks*/
	return ext4_block_cache_flush(bdev);
}

/**
 * @}
 */
