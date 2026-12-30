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
 * @file  ext4_dir_idx.c
 * @brief Directory indexing procedures.
 */

#include <ext4_config.h>
#include <ext4_types.h>
#include <ext4_misc.h>
#include <ext4_errno.h>
#include <ext4_debug.h>

#include <ext4_trans.h>
#include <ext4_dir_idx.h>
#include <ext4_dir.h>
#include <ext4_blockdev.h>
#include <ext4_fs.h>
#include <ext4_super.h>
#include <ext4_inode.h>
#include <ext4_crc32.h>
#include <ext4_hash.h>

#include <string.h>
#include <stdlib.h>

/**@brief Get hash version used in directory index.
 * @param ri Pointer to root info structure of index
 * @return Hash algorithm version
 */
static inline uint8_t
ext4_dir_dx_rinfo_get_hash_version(struct ext4_dir_idx_rinfo *ri)
{
	return ri->hash_version;
}

/**@brief Set hash version, that will be used in directory index.
 * @param ri Pointer to root info structure of index
 * @param v Hash algorithm version
 */
static inline void
ext4_dir_dx_rinfo_set_hash_version(struct ext4_dir_idx_rinfo *ri, uint8_t v)
{
	ri->hash_version = v;
}

/**@brief Get length of root_info structure in bytes.
 * @param ri Pointer to root info structure of index
 * @return Length of the structure
 */
static inline uint8_t
ext4_dir_dx_rinfo_get_info_length(struct ext4_dir_idx_rinfo *ri)
{
	return ri->info_length;
}

/**@brief Set length of root_info structure in bytes.
 * @param ri   Pointer to root info structure of index
 * @param len Length of the structure
 */
static inline void
ext4_dir_dx_root_info_set_info_length(struct ext4_dir_idx_rinfo *ri,
				      uint8_t len)
{
	ri->info_length = len;
}

/**@brief Get number of indirect levels of HTree.
 * @param ri Pointer to root info structure of index
 * @return Height of HTree (actually only 0 or 1)
 */
static inline uint8_t
ext4_dir_dx_rinfo_get_indirect_levels(struct ext4_dir_idx_rinfo *ri)
{
	return ri->indirect_levels;
}

/**@brief Set number of indirect levels of HTree.
 * @param ri Pointer to root info structure of index
 * @param l Height of HTree (actually only 0 or 1)
 */
static inline void
ext4_dir_dx_rinfo_set_indirect_levels(struct ext4_dir_idx_rinfo *ri, uint8_t l)
{
	ri->indirect_levels = l;
}

/**@brief Get maximum number of index node entries.
 * @param climit Pointer to counlimit structure
 * @return Maximum of entries in node
 */
static inline uint16_t
ext4_dir_dx_climit_get_limit(struct ext4_dir_idx_climit *climit)
{
	return to_le16(climit->limit);
}

/**@brief Set maximum number of index node entries.
 * @param climit Pointer to counlimit structure
 * @param limit Maximum of entries in node
 */
static inline void
ext4_dir_dx_climit_set_limit(struct ext4_dir_idx_climit *climit, uint16_t limit)
{
	climit->limit = to_le16(limit);
}

/**@brief Get current number of index node entries.
 * @param climit Pointer to counlimit structure
 * @return Number of entries in node
 */
static inline uint16_t
ext4_dir_dx_climit_get_count(struct ext4_dir_idx_climit *climit)
{
	return to_le16(climit->count);
}

/**@brief Set current number of index node entries.
 * @param climit Pointer to counlimit structure
 * @param count Number of entries in node
 */
static inline void
ext4_dir_dx_climit_set_count(struct ext4_dir_idx_climit *climit, uint16_t count)
{
	climit->count = to_le16(count);
}

/**@brief Get hash value of index entry.
 * @param entry Pointer to index entry
 * @return Hash value
 */
static inline uint32_t
ext4_dir_dx_entry_get_hash(struct ext4_dir_idx_entry *entry)
{
	return to_le32(entry->hash);
}

/**@brief Set hash value of index entry.
 * @param entry Pointer to index entry
 * @param hash  Hash value
 */
static inline void
ext4_dir_dx_entry_set_hash(struct ext4_dir_idx_entry *entry, uint32_t hash)
{
	entry->hash = to_le32(hash);
}

/**@brief Get block address where child node is located.
 * @param entry Pointer to index entry
 * @return Block address of child node
 */
static inline uint32_t
ext4_dir_dx_entry_get_block(struct ext4_dir_idx_entry *entry)
{
	return to_le32(entry->block);
}

/**@brief Set block address where child node is located.
 * @param entry Pointer to index entry
 * @param block Block address of child node
 */
static inline void
ext4_dir_dx_entry_set_block(struct ext4_dir_idx_entry *entry, uint32_t block)
{
	entry->block = to_le32(block);
}

/**@brief Sort entry item.*/
struct ext4_dx_sort_entry {
	uint32_t hash;
	uint32_t rec_len;
	uint32_t off;	/* in the copy of the block's entries */
};
_Static_assert(sizeof(struct ext4_dx_sort_entry) <=
	       sizeof(struct ext4_dir_idx_dot_en),
	       "a block of them holds the most entries a block can have");

static int ext4_dir_dx_hash_string(struct ext4_hash_info *hinfo, int len,
				   const char *name)
{
	return ext2_htree_hash(name, len, hinfo->seed, hinfo->hash_version,
			       &hinfo->hash, &hinfo->minor_hash);
}

#if CONFIG_META_CSUM_ENABLE
static uint32_t ext4_dir_dx_checksum(struct ext4_inode_ref *inode_ref, void *de,
				     int count_offset, int count,
				     struct ext4_dir_idx_tail *t)
{
	uint32_t orig_cum, csum = 0;
	struct ext4_sblock *sb = &inode_ref->fs->sb;
	int sz;

	/* Compute the checksum only if the filesystem supports it */
	if (ext4_sb_feature_ro_com(sb, EXT4_FRO_COM_METADATA_CSUM)) {
		uint32_t ino_index = to_le32(inode_ref->index);
		uint32_t ino_gen;
		ino_gen = to_le32(ext4_inode_get_generation(inode_ref->inode));

		sz = count_offset + (count * sizeof(struct ext4_dir_idx_tail));
		orig_cum = t->checksum;
		t->checksum = 0;
		/* First calculate crc32 checksum against fs uuid */
		csum = ext4_crc32c(EXT4_CRC32_INIT, sb->uuid, sizeof(sb->uuid));
		/* Then calculate crc32 checksum against inode number
		 * and inode generation */
		csum = ext4_crc32c(csum, &ino_index, sizeof(ino_index));
		csum = ext4_crc32c(csum, &ino_gen, sizeof(ino_gen));
		/* After that calculate crc32 checksum against all the dx_entry */
		csum = ext4_crc32c(csum, de, sz);
		/* Finally calculate crc32 checksum for dx_tail */
		csum = ext4_crc32c(csum, t, sizeof(struct ext4_dir_idx_tail));
		t->checksum = orig_cum;
	}
	return csum;
}

static struct ext4_dir_idx_climit *
ext4_dir_dx_get_climit(struct ext4_inode_ref *inode_ref,
			   struct ext4_dir_en *dirent, int *offset)
{
	struct ext4_dir_en *dp;
	struct ext4_dir_idx_root *root;
	struct ext4_sblock *sb = &inode_ref->fs->sb;
	uint32_t block_size = ext4_sb_get_block_size(sb);
	uint16_t entry_len = ext4_dir_en_get_entry_len(dirent);
	int count_offset;


	if (entry_len == 12) {
		root = (struct ext4_dir_idx_root *)dirent;
		dp = (struct ext4_dir_en *)&root->dots[1];
		if (ext4_dir_en_get_entry_len(dp) != (block_size - 12))
			return NULL;
		if (root->info.reserved_zero)
			return NULL;
		if (root->info.info_length != sizeof(struct ext4_dir_idx_rinfo))
			return NULL;
		count_offset = 32;
	} else if (entry_len == block_size) {
		count_offset = 8;
	} else {
		return NULL;
	}

	if (offset)
		*offset = count_offset;
	return (struct ext4_dir_idx_climit *)(((char *)dirent) + count_offset);
}

/*
 * BIG FAT NOTES:
 *       Currently we do not verify the checksum of HTree node.
 */
static bool ext4_dir_dx_csum_verify(struct ext4_inode_ref *inode_ref,
				    struct ext4_dir_en *de)
{
	struct ext4_sblock *sb = &inode_ref->fs->sb;
	uint32_t block_size = ext4_sb_get_block_size(sb);
	int coff, limit, cnt;

	if (ext4_sb_feature_ro_com(sb, EXT4_FRO_COM_METADATA_CSUM)) {
		struct ext4_dir_idx_climit *climit;
		climit = ext4_dir_dx_get_climit(inode_ref, de, &coff);
		if (!climit) {
			/* Directory seems corrupted. */
			return true;
		}
		struct ext4_dir_idx_tail *t;
		limit = ext4_dir_dx_climit_get_limit(climit);
		cnt = ext4_dir_dx_climit_get_count(climit);
		if (coff + (limit * sizeof(struct ext4_dir_idx_entry)) >
		    (block_size - sizeof(struct ext4_dir_idx_tail))) {
			/* There is no space to hold the checksum */
			return true;
		}
		t = (void *)(((struct ext4_dir_idx_entry *)climit) + limit);

		uint32_t c;
		c = to_le32(ext4_dir_dx_checksum(inode_ref, de, coff, cnt, t));
		if (t->checksum != c)
			return false;
	}
	return true;
}


static void ext4_dir_set_dx_csum(struct ext4_inode_ref *inode_ref,
				 struct ext4_dir_en *dirent)
{
	int coff, limit, count;
	struct ext4_sblock *sb = &inode_ref->fs->sb;
	uint32_t block_size = ext4_sb_get_block_size(sb);

	if (ext4_sb_feature_ro_com(sb, EXT4_FRO_COM_METADATA_CSUM)) {
		struct ext4_dir_idx_climit *climit;
		climit = ext4_dir_dx_get_climit(inode_ref, dirent, &coff);
		if (!climit) {
			/* Directory seems corrupted. */
			return;
		}
		struct ext4_dir_idx_tail *t;
		limit = ext4_dir_dx_climit_get_limit(climit);
		count = ext4_dir_dx_climit_get_count(climit);
		if (coff + (limit * sizeof(struct ext4_dir_idx_entry)) >
		   (block_size - sizeof(struct ext4_dir_idx_tail))) {
			/* There is no space to hold the checksum */
			return;
		}

		t = (void *)(((struct ext4_dir_idx_entry *)climit) + limit);
		t->checksum = to_le32(ext4_dir_dx_checksum(inode_ref, dirent,
					coff, count, t));
	}
}
#else
#define ext4_dir_dx_csum_verify(...) true
#define ext4_dir_set_dx_csum(...)
#endif

/****************************************************************************/

/**@brief Physical block of directory block iblock, which is added to the
 *        directory if it does not have that many blocks yet.*/
static int ext4_dir_dx_init_dblk(struct ext4_inode_ref *dir, uint32_t iblock,
				 ext4_fsblk_t *fblock)
{
	uint32_t block_size = ext4_sb_get_block_size(&dir->fs->sb);
	uint64_t size = ext4_inode_get_size(&dir->fs->sb, dir->inode);
	ext4_lblk_t new_iblock;
	int rc;

	if ((uint64_t)iblock * block_size < size)
		return ext4_fs_init_inode_dblk_idx(dir, iblock, fblock);

	rc = ext4_fs_append_inode_dblk(dir, fblock, &new_iblock);
	if (rc != EOK)
		return rc;

	return new_iblock == iblock ? EOK : EIO;
}

/* The root of a new index in `data`, a block of the directory: its two dot
 * entries, and an index with room for one entry, which the caller sets. */
static void dx_root_make(struct ext4_inode_ref *dir,
			 struct ext4_inode_ref *parent, uint8_t *data)
{
	struct ext4_sblock *sb = &dir->fs->sb;
	uint32_t block_size = ext4_sb_get_block_size(sb);

	/* Initialize pointers to data structures */
	struct ext4_dir_idx_root *root = (void *)data;
	struct ext4_dir_idx_rinfo *info = &(root->info);

	/* Changed by SOS (lib/lwext4/SOS-CHANGES.md): the block was not
	 * read; zero all of it, or the index slots past count reach the card
	 * holding stale heap. */
	memset(data, 0, block_size);
	struct ext4_dir_en *de;

	/* Initialize dot entries */
	de = (struct ext4_dir_en *)root->dots;
	ext4_dir_write_entry(sb, de, 12, dir, ".", strlen("."));

	de = (struct ext4_dir_en *)(root->dots + 1);
	uint16_t elen = block_size - 12;
	ext4_dir_write_entry(sb, de, elen, parent, "..", strlen(".."));

	/* Initialize root info structure */
	uint8_t hash_version = ext4_get8(&dir->fs->sb, default_hash_version);

	ext4_dir_dx_rinfo_set_hash_version(info, hash_version);
	ext4_dir_dx_rinfo_set_indirect_levels(info, 0);
	ext4_dir_dx_root_info_set_info_length(info, 8);

	/* Set limit and current number of entries */
	struct ext4_dir_idx_climit *climit;
	climit = (struct ext4_dir_idx_climit *)&root->en;

	ext4_dir_dx_climit_set_count(climit, 1);

	uint32_t entry_space;
	entry_space = block_size - 2 * sizeof(struct ext4_dir_idx_dot_en) -
			sizeof(struct ext4_dir_idx_rinfo);

	if (ext4_sb_feature_ro_com(sb, EXT4_FRO_COM_METADATA_CSUM))
		entry_space -= sizeof(struct ext4_dir_idx_tail);

	uint16_t root_limit = entry_space / sizeof(struct ext4_dir_idx_entry);
	ext4_dir_dx_climit_set_limit(climit, root_limit);
}

int ext4_dir_dx_init(struct ext4_inode_ref *dir, struct ext4_inode_ref *parent)
{
	/* Load block 0, where will be index root located */
	ext4_fsblk_t fblock;
	uint32_t iblock = 0;
	struct ext4_sblock *sb = &dir->fs->sb;
	uint32_t block_size = ext4_sb_get_block_size(&dir->fs->sb);
	struct ext4_block block;

	int rc;

	/* Blocks 0 and 1: the ones the directory has, the others appended.
	 * (Comparing the size in bytes with the number of blocks made every
	 * existing directory look big enough: a block mapped directory then
	 * got physical block 0 for its missing block 1.) */
	rc = ext4_dir_dx_init_dblk(dir, iblock, &fblock);
	if (rc != EOK)
		return rc;

	rc = ext4_trans_block_get_noread(dir->fs->bdev, &block, fblock);
	if (rc != EOK)
		return rc;

	struct ext4_dir_idx_root *root = (void *)block.data;
	dx_root_make(dir, parent, block.data);

	/* Append new block, where will be new entries inserted in the future */
	iblock++;
	rc = ext4_dir_dx_init_dblk(dir, iblock, &fblock);
	if (rc != EOK) {
		ext4_block_set(dir->fs->bdev, &block);
		return rc;
	}

	struct ext4_block new_block;
	rc = ext4_trans_block_get_noread(dir->fs->bdev, &new_block, fblock);
	if (rc != EOK) {
		ext4_block_set(dir->fs->bdev, &block);
		return rc;
	}

	/* Fill the whole block with empty entry */
	struct ext4_dir_en *be = (void *)new_block.data;

	/* Changed by SOS (lib/lwext4/SOS-CHANGES.md): the block was not
	 * read; zero it, then set the entry before its checksum. */
	memset(new_block.data, 0, block_size);
	ext4_dir_en_set_inode(be, 0);
	ext4_dir_en_set_name_len(sb, be, 0);
	ext4_dir_en_set_inode_type(sb, be, EXT4_DE_UNKNOWN);

	if (ext4_sb_feature_ro_com(sb, EXT4_FRO_COM_METADATA_CSUM)) {
		uint16_t len = block_size - sizeof(struct ext4_dir_entry_tail);
		ext4_dir_en_set_entry_len(be, len);
		ext4_dir_init_entry_tail(EXT4_DIRENT_TAIL(be, block_size));
		ext4_dir_set_csum(dir, be);
	} else {
		ext4_dir_en_set_entry_len(be, block_size);
	}

	ext4_trans_set_block_dirty(new_block.buf);
	rc = ext4_block_set(dir->fs->bdev, &new_block);
	if (rc != EOK) {
		ext4_block_set(dir->fs->bdev, &block);
		return rc;
	}

	/* Connect new block to the only entry in index */
	struct ext4_dir_idx_entry *entry = root->en;
	ext4_dir_dx_entry_set_block(entry, iblock);

	ext4_dir_set_dx_csum(dir, (struct ext4_dir_en *)block.data);
	ext4_trans_set_block_dirty(block.buf);

	return ext4_block_set(dir->fs->bdev, &block);
}

/**@brief Initialize hash info structure necessary for index operations.
 * @param hinfo      Pointer to hinfo to be initialized
 * @param root_block Root block (number 0) of index
 * @param sb         Pointer to superblock
 * @param name_len   Length of name to be computed hash value from
 * @param name       Name to be computed hash value from
 * @return Standard error code
 */
static int ext4_dir_hinfo_init(struct ext4_hash_info *hinfo,
			       struct ext4_block *root_block,
			       struct ext4_sblock *sb, size_t name_len,
			       const char *name)
{
	struct ext4_dir_idx_root *root;

	root = (struct ext4_dir_idx_root *)root_block->data;
	if ((root->info.hash_version != EXT2_HTREE_LEGACY) &&
	    (root->info.hash_version != EXT2_HTREE_HALF_MD4) &&
	    (root->info.hash_version != EXT2_HTREE_TEA))
		return EXT4_ERR_BAD_DX_DIR;

	/* Check unused flags */
	if (root->info.unused_flags != 0)
		return EXT4_ERR_BAD_DX_DIR;

	/* Check indirect levels */
	if (root->info.indirect_levels > 1)
		return EXT4_ERR_BAD_DX_DIR;

	/* Check if node limit is correct */
	uint32_t block_size = ext4_sb_get_block_size(sb);
	uint32_t entry_space = block_size;
	entry_space -= 2 * sizeof(struct ext4_dir_idx_dot_en);
	entry_space -= sizeof(struct ext4_dir_idx_rinfo);
	if (ext4_sb_feature_ro_com(sb, EXT4_FRO_COM_METADATA_CSUM))
		entry_space -= sizeof(struct ext4_dir_idx_tail);
	entry_space = entry_space / sizeof(struct ext4_dir_idx_entry);

	struct ext4_dir_idx_climit *climit = (void *)&root->en;
	uint16_t limit = ext4_dir_dx_climit_get_limit(climit);
	if (limit != entry_space)
		return EXT4_ERR_BAD_DX_DIR;

	/* Check hash version and modify if necessary */
	hinfo->hash_version = ext4_dir_dx_rinfo_get_hash_version(&root->info);
	if ((hinfo->hash_version <= EXT2_HTREE_TEA) &&
	    (ext4_sb_check_flag(sb, EXT4_SUPERBLOCK_FLAGS_UNSIGNED_HASH))) {
		/* Use unsigned hash */
		hinfo->hash_version += 3;
	}

	/* Load hash seed from superblock */
	hinfo->seed = ext4_get8(sb, hash_seed);

	/* Compute hash value of name */
	if (name)
		return ext4_dir_dx_hash_string(hinfo, name_len, name);

	return EOK;
}

/* Changed by SOS (lib/lwext4/SOS-CHANGES.md): whether a block is one of the
 * index nodes of a path, from the root to `last`. */
static bool dx_path_has(const struct ext4_dir_idx_block *dx_blks,
			const struct ext4_dir_idx_block *last, ext4_fsblk_t fblk)
{
	for (const struct ext4_dir_idx_block *it = dx_blks; it <= last; it++)
		if (it->b.lb_id == fblk)
			return true;
	return false;
}

/* Added by SOS (lib/lwext4/SOS-CHANGES.md): whether the directory's block
 * `iblock` is a node by the root, which names all of them. `last`: the end of
 * the path, the root itself in an index of one level. */
static bool dx_root_names(const struct ext4_dir_idx_block *dx_blks,
			  const struct ext4_dir_idx_block *last, uint32_t iblock)
{
	if (last == dx_blks)
		return false;
	struct ext4_dir_idx_entry *en = dx_blks->entries;
	uint16_t n = ext4_dir_dx_climit_get_count((void *)en);
	for (uint16_t i = 0; i < n; i++)
		if (ext4_dir_dx_entry_get_block(en + i) == iblock)
			return true;
	return false;
}

/* The most leaves followed for one hash, and at how many of them a directory
 * takes no more names of it (ext4_dir_dx_takes()). Each is full of such names,
 * so it takes thousands made for the purpose to get there. The room between the
 * two is for the splits that names of other hashes make at a chain's end. */
#define DX_CHAIN_MAX 640
#define DX_CHAIN_FULL 512

/* Where a directory's block `iblock` is, as its index names it. One that names
 * a block the directory hasn't got, past its end or in a hole, is damaged: the
 * names are searched without it where they can be, and in a directory too large
 * for that only those below the entry fail. Other errors are passed on. */
static int dx_named_block(struct ext4_inode_ref *ref, uint32_t iblock,
			  ext4_fsblk_t *fblk)
{
	struct ext4_sblock *sb = &ref->fs->sb;
	const uint64_t blocks = ext4_inode_get_size(sb, ref->inode) /
				ext4_sb_get_block_size(sb);
	const int bad = blocks > EXT4_DIR_LINEAR_MAX ? EIO
						     : EXT4_ERR_BAD_DX_DIR;

	if (iblock >= blocks)
		return bad;
	int r = ext4_fs_get_inode_dblk_idx(ref, iblock, fblk, true);
	if (r == EOK && (!*fblk || *fblk >= ext4_sb_get_blocks_cnt(sb)))
		return bad;
	return r;
}

/* The entries an index node has room for: the root's, or a lower one's. */
static uint32_t dx_node_space(struct ext4_sblock *sb, bool root)
{
	uint32_t space = ext4_sb_get_block_size(sb);

	space -= root ? 2 * sizeof(struct ext4_dir_idx_dot_en) +
			sizeof(struct ext4_dir_idx_rinfo)
		      : sizeof(struct ext4_fake_dir_entry);
	if (ext4_sb_feature_ro_com(sb, EXT4_FRO_COM_METADATA_CSUM))
		space -= sizeof(struct ext4_dir_idx_tail);
	return space / sizeof(struct ext4_dir_idx_entry);
}

/* Whether a node takes one more entry, after its position. */
static bool dx_node_takes(struct ext4_sblock *sb,
			  const struct ext4_dir_idx_block *node, bool root)
{
	const uint32_t count =
		ext4_dir_dx_climit_get_count((void *)node->entries);

	return count != 0 && count < dx_node_space(sb, root) &&
	       node->position >= node->entries &&
	       node->position < node->entries + count;
}

/**@brief Walk through index tree and load leaf with corresponding hash value.
 * @param hinfo      Initialized hash info structure
 * @param inode_ref  Current i-node
 * @param root_block Root block (iblock 0), where is root node located
 * @param dx_block   Pointer to leaf node in dx_blocks array
 * @param dx_blocks  Array with the whole path from root to leaf
 * @return Standard error code
 */
static int ext4_dir_dx_get_leaf(struct ext4_hash_info *hinfo,
				struct ext4_inode_ref *inode_ref,
				struct ext4_block *root_block,
				struct ext4_dir_idx_block **dx_block,
				struct ext4_dir_idx_block *dx_blocks)
{
	struct ext4_dir_idx_root *root;
	struct ext4_dir_idx_entry *entries;
	struct ext4_dir_idx_entry *p;
	struct ext4_dir_idx_entry *q;
	struct ext4_dir_idx_entry *m;
	struct ext4_dir_idx_entry *at;
	ext4_fsblk_t fblk;
	uint32_t block_size;
	uint16_t limit;
	uint16_t entry_space;
	uint8_t ind_level;
	int r;

	struct ext4_dir_idx_block *tmp_dx_blk = dx_blocks;
	/* The root block stays the caller's, index nodes below it are loaded
	 * into child_blk and handed over to dx_blocks[1...]. */
	struct ext4_block child_blk;
	struct ext4_block *tmp_blk = root_block;
	struct ext4_sblock *sb = &inode_ref->fs->sb;

	block_size = ext4_sb_get_block_size(sb);
	root = (struct ext4_dir_idx_root *)root_block->data;
	entries = (struct ext4_dir_idx_entry *)&root->en;
	limit = ext4_dir_dx_climit_get_limit((void *)entries);
	ind_level = ext4_dir_dx_rinfo_get_indirect_levels(&root->info);

	/* dx_blocks has room for the root and one level of index nodes */
	if (ind_level > 1)
		return EXT4_ERR_BAD_DX_DIR;

	/* Walk through the index tree */
	while (true) {
		uint16_t cnt = ext4_dir_dx_climit_get_count((void *)entries);
		if ((cnt == 0) || (cnt > limit)) {
			if (tmp_blk != root_block)
				ext4_block_set(inode_ref->fs->bdev, tmp_blk);
			return EXT4_ERR_BAD_DX_DIR;
		}

		/* Do binary search in every node */
		p = entries + 1;
		q = entries + cnt - 1;

		while (p <= q) {
			m = p + (q - p) / 2;
			if (ext4_dir_dx_entry_get_hash(m) > hinfo->hash)
				q = m - 1;
			else
				p = m + 1;
		}

		at = p - 1;

		/* Write results */
		memcpy(&tmp_dx_blk->b, tmp_blk, sizeof(struct ext4_block));
		tmp_dx_blk->entries = entries;
		tmp_dx_blk->position = at;

		/* Is algorithm in the leaf? */
		if (ind_level == 0) {
			*dx_block = tmp_dx_blk;
			return EOK;
		}

		/* Goto child node */
		uint32_t n_blk = ext4_dir_dx_entry_get_block(at);

		ind_level--;

		r = dx_named_block(inode_ref, n_blk, &fblk);
		if (r != EOK)
			return r;
		/* Changed by SOS: a node is in the path once. */
		if (dx_path_has(dx_blocks, tmp_dx_blk, fblk))
			return EXT4_ERR_BAD_DX_DIR;

		r = ext4_trans_block_get(inode_ref->fs->bdev, &child_blk, fblk);
		if (r != EOK)
			return r;

		tmp_blk = &child_blk;
		entries = ((struct ext4_dir_idx_node *)tmp_blk->data)->entries;
		limit = ext4_dir_dx_climit_get_limit((void *)entries);

		entry_space = block_size - sizeof(struct ext4_fake_dir_entry);
		if (ext4_sb_feature_ro_com(sb, EXT4_FRO_COM_METADATA_CSUM))
			entry_space -= sizeof(struct ext4_dir_idx_tail);

		entry_space = entry_space / sizeof(struct ext4_dir_idx_entry);

		if (limit != entry_space) {
			ext4_block_set(inode_ref->fs->bdev, tmp_blk);
			return EXT4_ERR_BAD_DX_DIR;
		}

		if (!ext4_dir_dx_csum_verify(inode_ref, (void *)tmp_blk->data)) {
			ext4_dbg(DEBUG_DIR_IDX,
					DBG_WARN "HTree checksum failed."
					"Inode: %" PRIu32", "
					"Block: %" PRIu32"\n",
					inode_ref->index,
					n_blk);
		}

		++tmp_dx_blk;
	}

	/* Unreachable */
	return EOK;
}

/**@brief Check if the the next block would be checked during entry search.
 * @param inode_ref Directory i-node
 * @param hash      Hash value to check
 * @param dx_block  Current block
 * @param dx_blocks Array with path from root to leaf node
 * @return Standard Error code
 */
static int ext4_dir_dx_next_block(struct ext4_inode_ref *inode_ref,
				  uint32_t hash,
				  struct ext4_dir_idx_block *dx_block,
				  struct ext4_dir_idx_block *dx_blocks)
{
	int r;
	uint32_t num_handles = 0;
	ext4_fsblk_t blk_adr;
	struct ext4_dir_idx_block *p = dx_block;

	/* Try to find data block with next bunch of entries */
	while (true) {
		uint16_t cnt = ext4_dir_dx_climit_get_count((void *)p->entries);

		p->position++;
		if (p->position < p->entries + cnt)
			break;

		if (p == dx_blocks)
			return EOK;

		num_handles++;
		p--;
	}

	/* Check hash collision (if not occurred - no next block cannot be
	 * used)*/
	uint32_t current_hash = ext4_dir_dx_entry_get_hash(p->position);
	if ((hash & 1) == 0) {
		if ((current_hash & ~1) != hash)
			return 0;
	}

	/* Fill new path */
	while (num_handles--) {
		uint32_t blk = ext4_dir_dx_entry_get_block(p->position);
		r = dx_named_block(inode_ref, blk, &blk_adr);
		if (r != EOK)
			return r;
		/* Changed by SOS: a node is in the path once. */
		if (dx_path_has(dx_blocks, p, blk_adr))
			return EXT4_ERR_BAD_DX_DIR;

		struct ext4_block b;
		r = ext4_trans_block_get(inode_ref->fs->bdev, &b, blk_adr);
		if (r != EOK)
			return r;

		if (!ext4_dir_dx_csum_verify(inode_ref, (void *)b.data)) {
			ext4_dbg(DEBUG_DIR_IDX,
					DBG_WARN "HTree checksum failed."
					"Inode: %" PRIu32", "
					"Block: %" PRIu32"\n",
					inode_ref->index,
					blk);
		}

		/* Changed by SOS (lib/lwext4/SOS-CHANGES.md): an index node
		 * whose limit isn't the block's, or whose count is 0 or past
		 * it, is damage, not read past the block (listings walk this
		 * on every step). */
		struct ext4_sblock *sb = &inode_ref->fs->sb;
		uint32_t space = ext4_sb_get_block_size(sb) -
				 sizeof(struct ext4_fake_dir_entry);
		if (ext4_sb_feature_ro_com(sb, EXT4_FRO_COM_METADATA_CSUM))
			space -= sizeof(struct ext4_dir_idx_tail);
		space /= sizeof(struct ext4_dir_idx_entry);
		struct ext4_dir_idx_climit *cl =
		    (void *)((struct ext4_dir_idx_node *)b.data)->entries;
		uint16_t n_cnt = ext4_dir_dx_climit_get_count(cl);
		if (ext4_dir_dx_climit_get_limit(cl) != space || n_cnt == 0 ||
		    n_cnt > space) {
			ext4_block_set(inode_ref->fs->bdev, &b);
			return EXT4_ERR_BAD_DX_DIR;
		}

		p++;

		/* Don't forget to put old block (prevent memory leak) */
		r = ext4_block_set(inode_ref->fs->bdev, &p->b);
		if (r != EOK)
			return r;

		memcpy(&p->b, &b, sizeof(b));
		p->entries = ((struct ext4_dir_idx_node *)b.data)->entries;
		p->position = p->entries;
	}

	return ENOENT;
}

int ext4_dir_dx_find_entry(struct ext4_dir_search_result *result,
			   struct ext4_inode_ref *inode_ref, size_t name_len,
			   const char *name)
{
	/* Load direct block 0 (index root) */
	ext4_fsblk_t root_block_addr;
	int rc2;
	int rc;
	rc = ext4_fs_get_inode_dblk_idx(inode_ref,  0, &root_block_addr, false);
	if (rc != EOK)
		return rc;

	struct ext4_fs *fs = inode_ref->fs;

	struct ext4_block root_block;
	rc = ext4_trans_block_get(fs->bdev, &root_block, root_block_addr);
	if (rc != EOK)
		return rc;

	if (!ext4_dir_dx_csum_verify(inode_ref, (void *)root_block.data)) {
		ext4_dbg(DEBUG_DIR_IDX,
			 DBG_WARN "HTree root checksum failed."
			 "Inode: %" PRIu32", "
			 "Block: %" PRIu32"\n",
			 inode_ref->index,
			 (uint32_t)0);
	}

	/* Initialize hash info (compute hash value) */
	struct ext4_hash_info hinfo;
	rc = ext4_dir_hinfo_init(&hinfo, &root_block, &fs->sb, name_len, name);
	if (rc != EOK) {
		ext4_block_set(fs->bdev, &root_block);
		return EXT4_ERR_BAD_DX_DIR;
	}

	/*
	 * Hardcoded number 2 means maximum height of index tree,
	 * specified in the Linux driver.
	 */
	struct ext4_dir_idx_block dx_blocks[2];
	struct ext4_dir_idx_block *dx_block;
	struct ext4_dir_idx_block *tmp;

	rc = ext4_dir_dx_get_leaf(&hinfo, inode_ref, &root_block, &dx_block,
				  dx_blocks);
	if (rc != EOK) {
		/* Changed by SOS (lib/lwext4/SOS-CHANGES.md): a failed read
		 * or no memory is passed on, not taken for a damaged index. */
		ext4_block_set(fs->bdev, &root_block);
		return rc;
	}

	/* Changed by SOS (lib/lwext4/SOS-CHANGES.md): no more leaves than the
	 * directory has blocks, as for a listing, nor than DX_CHAIN_MAX. */
	uint32_t chained = 0;
	uint64_t leaves = ext4_inode_get_size(&fs->sb, inode_ref->inode) /
			  ext4_sb_get_block_size(&fs->sb);

	do {
		if (!leaves-- || ++chained > DX_CHAIN_MAX) {
			rc = EXT4_ERR_BAD_DX_DIR;
			goto cleanup;
		}

		/* Load leaf block */
		uint32_t leaf_blk_idx;
		ext4_fsblk_t leaf_block_addr;
		struct ext4_block b;

		leaf_blk_idx = ext4_dir_dx_entry_get_block(dx_block->position);
		rc = ext4_fs_get_inode_dblk_idx(inode_ref, leaf_blk_idx,
						&leaf_block_addr, false);
		if (rc != EOK)
			goto cleanup;

		rc = ext4_trans_block_get(fs->bdev, &b, leaf_block_addr);
		if (rc != EOK)
			goto cleanup;

		if (!ext4_dir_csum_verify(inode_ref, (void *)b.data)) {
			ext4_dbg(DEBUG_DIR_IDX,
				 DBG_WARN "HTree leaf block checksum failed."
				 "Inode: %" PRIu32", "
				 "Block: %" PRIu32"\n",
				 inode_ref->index,
				 leaf_blk_idx);
		}

		/* Linear search inside block */
		struct ext4_dir_en *de;
		rc = ext4_dir_find_in_block(&b, &fs->sb, name_len, name, &de);

		/* Found => return it */
		if (rc == EOK) {
			result->block = b;
			result->dentry = de;
			goto cleanup;
		}

		/* Not found, leave untouched */
		rc2 = ext4_block_set(fs->bdev, &b);
		if (rc2 != EOK) {
			rc = rc2;
			goto cleanup;
		}

		if (rc != ENOENT)
			goto cleanup;

		/* check if the next block could be checked */
		rc = ext4_dir_dx_next_block(inode_ref, hinfo.hash, dx_block,
					    &dx_blocks[0]);
		if (rc != EOK && rc != ENOENT)
			goto cleanup;
	} while (rc == ENOENT);

	/* Entry not found */
	rc = ENOENT;

cleanup:
	/* The whole path must be released (preventing memory leak) */
	tmp = dx_blocks;

	while (tmp <= dx_block) {
		rc2 = ext4_block_set(fs->bdev, &tmp->b);
		if (rc == EOK && rc2 != EOK)
			rc = rc2;
		++tmp;
	}

	return rc;
}

/**@brief  Compare function used to pass in quicksort implementation.
 *         It can compare two entries by hash value.
 * @param arg1  First entry
 * @param arg2  Second entry
 *
 * @return Classic compare result
 *         (0: equal, -1: arg1 < arg2, 1: arg1 > arg2)
 */
static int ext4_dir_dx_entry_comparator(const void *arg1, const void *arg2)
{
	struct ext4_dx_sort_entry *entry1 = (void *)arg1;
	struct ext4_dx_sort_entry *entry2 = (void *)arg2;

	if (entry1->hash == entry2->hash)
		return 0;

	if (entry1->hash < entry2->hash)
		return -1;
	else
		return 1;
}

/**@brief  Insert new index entry to block.
 *         Note that space for new entry must be checked by caller
 *         (dx_node_takes()).
 * @param inode_ref   Directory i-node
 * @param index_block Block where to insert new entry
 * @param hash        Hash value covered by child node
 * @param iblock      Logical number of child block
 *
 */
static void
ext4_dir_dx_insert_entry(struct ext4_inode_ref *inode_ref __unused,
			 struct ext4_dir_idx_block *index_block,
			 uint32_t hash, uint32_t iblock)
{
	struct ext4_dir_idx_entry *old_index_entry = index_block->position;
	struct ext4_dir_idx_entry *new_index_entry = old_index_entry + 1;
	struct ext4_dir_idx_climit *climit = (void *)index_block->entries;
	struct ext4_dir_idx_entry *start_index = index_block->entries;
	uint32_t count = ext4_dir_dx_climit_get_count(climit);

	size_t bytes;
	bytes = (uint8_t *)(start_index + count) - (uint8_t *)(new_index_entry);

	memmove(new_index_entry + 1, new_index_entry, bytes);

	ext4_dir_dx_entry_set_block(new_index_entry, iblock);
	ext4_dir_dx_entry_set_hash(new_index_entry, hash);
	ext4_dir_dx_climit_set_count(climit, count + 1);
	ext4_dir_set_dx_csum(inode_ref, (void *)index_block->b.data);
	ext4_trans_set_block_dirty(index_block->b.buf);
}

/**@brief Append a block to the directory for its index tree (the new leaf
 *        of a split, or a new index node) and get it without reading it.
 *        A damaged block bitmap can say that a block of the tree is free,
 *        and the allocator then hands it out. If it is one this addition
 *        holds, an index node of the path or the leaf, filling the new
 *        block overwrites it while it is in use (a split wrote directory
 *        entries over the root, whose count then sized a memmove). Such a
 *        block is refused with EIO, and the directory keeps its size:
 *        readers see it as it was. The block stays allocated (it is in
 *        use), mapped past the end.
 * @param ino_ref Directory i-node
 * @param dx_blks Path from the root (dx_blks[0])
 * @param dx_blk  Last index node of the path
 * @param leaf    The leaf the addition goes to
 * @param b       Output: the new block
 * @param iblk    Output: its logical number
 * @return Error code*/
static int ext4_dir_dx_append_block(struct ext4_inode_ref *ino_ref,
				    struct ext4_dir_idx_block *dx_blks,
				    struct ext4_dir_idx_block *dx_blk,
				    ext4_fsblk_t leaf, struct ext4_block *b,
				    uint32_t *iblk)
{
	struct ext4_sblock *sb = &ino_ref->fs->sb;
	uint64_t size = ext4_inode_get_size(sb, ino_ref->inode);
	ext4_fsblk_t fblk;
	int r;

	r = ext4_fs_append_inode_dblk(ino_ref, &fblk, iblk);
	if (r != EOK)
		return r;

	if (dx_path_has(dx_blks, dx_blk, fblk) || fblk == leaf) {
		ext4_dbg(DEBUG_DIR_IDX, DBG_WARN "New block %" PRIu64
			 " of i-node %" PRIu32 " is in use by its index\n",
			 fblk, ino_ref->index);
		ext4_inode_set_size(ino_ref->inode, size);
		ino_ref->dirty = true;
		return EIO;
	}

	r = ext4_trans_block_get_noread(ino_ref->fs->bdev, b, fblk);
	/* Changed by SOS (lib/lwext4/SOS-CHANGES.md): not read; zero it. */
	if (r == EOK)
		memset(b->data, 0, ext4_sb_get_block_size(&ino_ref->fs->sb));
	return r;
}

/* Changed by SOS (lib/lwext4/SOS-CHANGES.md): a split takes the name that is
 * added as one of the names it divides, so that it has room where it goes.
 * Item i of them in hash order: item `at` is the new name, whose place in the
 * block's copy doesn't exist. */
static const struct ext4_dx_sort_entry *
split_item(const struct ext4_dx_sort_entry *sort,
	   const struct ext4_dx_sort_entry *added, uint32_t at, uint32_t i)
{
	return i == at ? added : &sort[i < at ? i : i - 1];
}

/* Writes items from..to-1, less the new name, over the first `room` bytes of
 * a leaf. The last one's entry takes the rest of them, or an empty one does. */
static void split_fill(uint8_t *data, uint32_t room, const uint8_t *entries,
		       const struct ext4_dx_sort_entry *sort,
		       const struct ext4_dx_sort_entry *added, uint32_t at,
		       uint32_t from, uint32_t to)
{
	struct ext4_dir_en *last = NULL;
	uint32_t off = 0, last_off = 0;

	for (uint32_t i = from; i < to; i++) {
		const struct ext4_dx_sort_entry *e =
			split_item(sort, added, at, i);
		if (e == added)
			continue;
		last = (void *)(data + off);
		last_off = off;
		memcpy(last, entries + e->off, e->rec_len);
		ext4_dir_en_set_entry_len(last, e->rec_len);
		off += e->rec_len;
	}
	if (!last) {
		last = (void *)data;
		memset(last, 0, sizeof(struct ext4_fake_dir_entry));
	}
	ext4_dir_en_set_entry_len(last, room - last_off);
}

/**@brief Split directory entries to two parts preventing node overflow.
 * @param inode_ref      Directory i-node
 * @param hinfo          Hash info
 * @param old_data_block Block with data to be split
 * @param dx_blks        Path from the root to index_block
 * @param index_block    Block where index entries are located
 * @param name_len       Length of the name that is added (its hash: hinfo)
 * @param new_data_block Output value for newly allocated data block (its buf
 *                       NULL: none, the old block was emptied for the name)
 * @param to_new         Output: the added name goes to the new block
 */
static int ext4_dir_dx_split_data(struct ext4_inode_ref *inode_ref,
				  struct ext4_hash_info *hinfo,
				  struct ext4_block *old_data_block,
				  struct ext4_dir_idx_block *dx_blks,
				  struct ext4_dir_idx_block *index_block,
				  uint32_t name_len,
				  struct ext4_block *new_data_block,
				  bool *to_new)
{
	int rc = EOK;
	struct ext4_sblock *sb = &inode_ref->fs->sb;
	uint32_t block_size = ext4_sb_get_block_size(&inode_ref->fs->sb);

	/* Allocate buffer for directory entries */
	uint8_t *entry_buffer = ext4_malloc(block_size);
	if (entry_buffer == NULL)
		return ENOMEM;

	/* Allocate sort entry: no directory entry is smaller than a dot entry,
	 * nor than a sort entry, so one block has room for all of them */
	struct ext4_dx_sort_entry *sort;

	sort = ext4_malloc(block_size);
	if (sort == NULL) {
		ext4_free(entry_buffer);
		return ENOMEM;
	}

	uint32_t idx = 0;
	uint32_t real_size = 0;

	/* Initialize hinfo */
	struct ext4_hash_info hinfo_tmp;
	memcpy(&hinfo_tmp, hinfo, sizeof(struct ext4_hash_info));

	/* Load all valid entries to the buffer */
	struct ext4_dir_en *de = (void *)old_data_block->data;
	uint8_t *entry_buffer_ptr = entry_buffer;
	while ((void *)de < (void *)(old_data_block->data + block_size)) {
		/* Read only valid entries */
		if (ext4_dir_en_get_inode(de) && de->name_len) {
			uint16_t len = ext4_dir_en_get_name_len(sb, de);
			rc = ext4_dir_dx_hash_string(&hinfo_tmp, len,
						     (char *)de->name);
			if (rc != EOK) {
				ext4_free(sort);
				ext4_free(entry_buffer);
				return rc;
			}

			uint32_t rec_len = 8 + len;
			if ((rec_len % 4) != 0)
				rec_len += 4 - (rec_len % 4);

			memcpy(entry_buffer_ptr, de, rec_len);

			sort[idx].off = (uint32_t)(entry_buffer_ptr - entry_buffer);
			sort[idx].rec_len = rec_len;
			sort[idx].hash = hinfo_tmp.hash;

			entry_buffer_ptr += rec_len;
			real_size += rec_len;
			idx++;
		}

		size_t elen = ext4_dir_en_get_entry_len(de);
		de = (void *)((uint8_t *)de + elen);
	}

	qsort(sort, idx, sizeof(struct ext4_dx_sort_entry),
	      ext4_dir_dx_entry_comparator);

	/* Changed by SOS (lib/lwext4/SOS-CHANGES.md): where to divide them, the
	 * new name included, so that the two blocks get the nearest to the same
	 * number of bytes. Neither then has more than half of a block and of two
	 * of the longest names. The block may hold few names, in entries with
	 * room between them. */
	const struct ext4_dx_sort_entry added = {
		.hash = hinfo->hash,
		.rec_len = (sizeof(struct ext4_fake_dir_entry) + name_len + 3) &
			   ~3u,
	};
	uint32_t room = block_size;
	uint32_t at = 0, mid = 0, i;
	uint32_t left = 0, best = UINT32_MAX;
	const uint32_t total = real_size + added.rec_len;

	if (ext4_sb_feature_ro_com(sb, EXT4_FRO_COM_METADATA_CSUM))
		room -= sizeof(struct ext4_dir_entry_tail);

	/* No name left, only empty entries that are each too short (e2fsck
	 * clears entries so): one empty entry takes the block, and there is
	 * nothing to divide. */
	if (!idx) {
		split_fill(old_data_block->data, room, entry_buffer, sort,
			   &added, 0, 0, 0);
		ext4_dir_set_csum(inode_ref, (void *)old_data_block->data);
		ext4_trans_set_block_dirty(old_data_block->buf);
		ext4_free(sort);
		ext4_free(entry_buffer);
		new_data_block->buf = NULL;
		*to_new = false;
		return EOK;
	}

	while (at < idx && sort[at].hash < added.hash)
		at++;
	for (i = 1; i <= idx; i++) {
		left += split_item(sort, &added, at, i - 1)->rec_len;
		const uint32_t right = total - left;
		const uint32_t larger = left > right ? left : right;
		if (larger < best) {
			best = larger;
			mid = i;
		}
	}
	/* Not with a block whose entries were found valid. */
	if (best > room) {
		ext4_free(sort);
		ext4_free(entry_buffer);
		return EIO;
	}

	/* The second block's first hash; with the same one at the end of the
	 * first block, its lowest bit says so */
	const uint32_t new_hash = split_item(sort, &added, at, mid)->hash;
	const uint32_t continued =
		new_hash == split_item(sort, &added, at, mid - 1)->hash;

	/* Allocate new block for store the second part of entries */
	uint32_t new_iblock;
	struct ext4_block new_data_block_tmp;
	rc = ext4_dir_dx_append_block(inode_ref, dx_blks, index_block,
				      old_data_block->lb_id,
				      &new_data_block_tmp, &new_iblock);
	if (rc != EOK) {
		ext4_free(sort);
		ext4_free(entry_buffer);
		return rc;
	}

	/* Changed by SOS (lib/lwext4/SOS-CHANGES.md): the index entry has its
	 * place, or nothing is moved. */
	if (!dx_node_takes(sb, index_block, index_block == dx_blks)) {
		ext4_block_set(inode_ref->fs->bdev, &new_data_block_tmp);
		ext4_inode_set_size(inode_ref->inode,
				    (uint64_t)new_iblock * block_size);
		inode_ref->dirty = true;
		ext4_free(sort);
		ext4_free(entry_buffer);
		return EIO;
	}

	split_fill(old_data_block->data, room, entry_buffer, sort, &added, at,
		   0, mid);
	split_fill(new_data_block_tmp.data, room, entry_buffer, sort, &added,
		   at, mid, idx + 1);
	*to_new = at >= mid;

	/* Do some steps to finish operation */
	sb = &inode_ref->fs->sb;
	if (ext4_sb_feature_ro_com(sb, EXT4_FRO_COM_METADATA_CSUM)) {
		struct ext4_dir_entry_tail *t;

		t = EXT4_DIRENT_TAIL(old_data_block->data, block_size);
		ext4_dir_init_entry_tail(t);
		t = EXT4_DIRENT_TAIL(new_data_block_tmp.data, block_size);
		ext4_dir_init_entry_tail(t);
	}
	ext4_dir_set_csum(inode_ref, (void *)old_data_block->data);
	ext4_dir_set_csum(inode_ref, (void *)new_data_block_tmp.data);
	ext4_trans_set_block_dirty(old_data_block->buf);
	ext4_trans_set_block_dirty(new_data_block_tmp.buf);

	ext4_free(sort);
	ext4_free(entry_buffer);

	ext4_dir_dx_insert_entry(inode_ref, index_block, new_hash + continued,
				new_iblock);

	*new_data_block = new_data_block_tmp;
	return EOK;
}

/**@brief  Split index node and maybe some parent nodes in the tree hierarchy.
 * @param ino_ref Directory i-node
 * @param dx_blks Array with path from root to leaf node
 * @param dxb  Leaf block to be split if needed
 * @param leaf The leaf the addition goes to
 * @return Error code
 */
static int
ext4_dir_dx_split_index(struct ext4_inode_ref *ino_ref,
			struct ext4_dir_idx_block *dx_blks,
			struct ext4_dir_idx_block *dxb,
			struct ext4_dir_idx_block **new_dx_block,
			ext4_fsblk_t leaf)
{
	struct ext4_sblock *sb = &ino_ref->fs->sb;
	struct ext4_dir_idx_entry *e;
	int r;

	uint32_t block_size = ext4_sb_get_block_size(&ino_ref->fs->sb);
	uint32_t entry_space = block_size - sizeof(struct ext4_fake_dir_entry);
	bool meta_csum = ext4_sb_feature_ro_com(sb, EXT4_FRO_COM_METADATA_CSUM);

	/* With metadata_csum the node ends with a checksum tail */
	if (meta_csum)
		entry_space -= sizeof(struct ext4_dir_idx_tail);

	uint32_t node_limit =  entry_space / sizeof(struct ext4_dir_idx_entry);

	if (dxb == dx_blks)
		e = ((struct ext4_dir_idx_root *)dxb->b.data)->en;
	else
		e = ((struct ext4_dir_idx_node *)dxb->b.data)->entries;

	struct ext4_dir_idx_climit *climit = (struct ext4_dir_idx_climit *)e;

	uint16_t leaf_limit = ext4_dir_dx_climit_get_limit(climit);
	uint16_t leaf_count = ext4_dir_dx_climit_get_count(climit);

	/* Check if is necessary to split index block */
	if (leaf_limit == leaf_count) {
		struct ext4_dir_idx_entry *ren;
		ptrdiff_t levels = dxb - dx_blks;

		ren = ((struct ext4_dir_idx_root *)dx_blks[0].b.data)->en;
		struct ext4_dir_idx_climit *rclimit = (void *)ren;
		uint16_t root_limit = ext4_dir_dx_climit_get_limit(rclimit);
		uint16_t root_count = ext4_dir_dx_climit_get_count(rclimit);


		/* Linux limitation */
		if ((levels > 0) && (root_limit == root_count))
			return ENOSPC;

		/* Add new block to directory */
		uint32_t new_iblk;
		struct ext4_block b;
		r = ext4_dir_dx_append_block(ino_ref, dx_blks, dxb, leaf, &b,
					     &new_iblk);
		if (r != EOK)
			return r;
		/* Changed by SOS (lib/lwext4/SOS-CHANGES.md): the root has a
		 * place for the new node, or nothing is moved. */
		if (levels > 0 && !dx_node_takes(sb, dx_blks, true)) {
			ext4_block_set(ino_ref->fs->bdev, &b);
			ext4_inode_set_size(ino_ref->inode,
					    (uint64_t)new_iblk * block_size);
			ino_ref->dirty = true;
			return EIO;
		}

		struct ext4_dir_idx_node *new_node = (void *)b.data;
		struct ext4_dir_idx_entry *new_en = new_node->entries;

		memset(&new_node->fake, 0, sizeof(struct ext4_fake_dir_entry));
		new_node->fake.entry_length = to_le16(block_size);

		/* Split leaf node */
		if (levels > 0) {
			uint32_t count_left = leaf_count / 2;
			uint32_t count_right = leaf_count - count_left;
			uint32_t hash_right;
			size_t sz;

			struct ext4_dir_idx_climit *left_climit;
			struct ext4_dir_idx_climit *right_climit;

			hash_right = ext4_dir_dx_entry_get_hash(e + count_left);
			/* Copy data to new node */
			sz = count_right * sizeof(struct ext4_dir_idx_entry);
			memcpy(new_en, e + count_left, sz);

			/* Initialize new node */
			left_climit = (struct ext4_dir_idx_climit *)e;
			right_climit = (struct ext4_dir_idx_climit *)new_en;

			ext4_dir_dx_climit_set_count(left_climit, count_left);
			ext4_dir_dx_climit_set_count(right_climit, count_right);

			ext4_dir_dx_climit_set_limit(right_climit, node_limit);

			/* Which index block is target for new entry */
			uint32_t position_index =
			    (dxb->position - dxb->entries);
			if (position_index >= count_left) {
				ext4_dir_set_dx_csum(
						ino_ref,
						(struct ext4_dir_en *)
						dxb->b.data);
				ext4_trans_set_block_dirty(dxb->b.buf);

				struct ext4_block block_tmp = dxb->b;

				dxb->b = b;

				dxb->position =
				    new_en + position_index - count_left;
				dxb->entries = new_en;

				b = block_tmp;
			}

			/* Finally insert new entry */
			ext4_dir_dx_insert_entry(ino_ref, dx_blks, hash_right,
						 new_iblk);
			ext4_dir_set_dx_csum(ino_ref, (void*)dx_blks[0].b.data);
			ext4_dir_set_dx_csum(ino_ref, (void*)dx_blks[1].b.data);
			ext4_trans_set_block_dirty(dx_blks[0].b.buf);
			ext4_trans_set_block_dirty(dx_blks[1].b.buf);

			ext4_dir_set_dx_csum(ino_ref, (void *)b.data);
			ext4_trans_set_block_dirty(b.buf);
			return ext4_block_set(ino_ref->fs->bdev, &b);
		} else {
			size_t sz;
			/* Copy data from root to child block */
			sz = leaf_count * sizeof(struct ext4_dir_idx_entry);
			memcpy(new_en, e, sz);

			struct ext4_dir_idx_climit *new_climit = (void*)new_en;

			ext4_dir_dx_climit_set_limit(new_climit, node_limit);

			/* Set values in root node */
			struct ext4_dir_idx_climit *new_root_climit = (void *)e;

			ext4_dir_dx_climit_set_count(new_root_climit, 1);
			ext4_dir_dx_entry_set_block(e, new_iblk);

			struct ext4_dir_idx_root *r = (void *)dx_blks[0].b.data;
			r->info.indirect_levels = 1;

			/* Add new entry to the path */
			dxb = dx_blks + 1;
			dxb->position = dx_blks->position - e + new_en;
			dxb->entries = new_en;
			dxb->b = b;
			*new_dx_block = dxb;

			ext4_dir_set_dx_csum(ino_ref, (void*)dx_blks[0].b.data);
			ext4_dir_set_dx_csum(ino_ref, (void*)dx_blks[1].b.data);
			ext4_trans_set_block_dirty(dx_blks[0].b.buf);
			ext4_trans_set_block_dirty(dx_blks[1].b.buf);
		}
	}

	return EOK;
}

bool ext4_dir_dx_name_fits(struct ext4_inode_ref *parent, const char *name,
			   uint32_t name_len, bool *index_full)
{
	struct ext4_fs *fs = parent->fs;
	struct ext4_block root, leaf;
	struct ext4_hash_info hinfo;
	struct ext4_dir_idx_block dx_blks[2], *dx_blk, *it;
	ext4_fsblk_t addr;
	bool fits = false;

	*index_full = true;
	if (ext4_fs_get_inode_dblk_idx(parent, 0, &addr, false) != EOK ||
	    ext4_trans_block_get(fs->bdev, &root, addr) != EOK)
		return false;
	if (ext4_dir_hinfo_init(&hinfo, &root, &fs->sb, name_len, name) != EOK ||
	    ext4_dir_dx_get_leaf(&hinfo, parent, &root, &dx_blk, dx_blks) != EOK) {
		ext4_block_set(fs->bdev, &root);
		return false;
	}

	/* A full index node is split before the leaf is looked at. */
	struct ext4_dir_idx_climit *climit = (void *)dx_blk->entries;
	uint32_t idx = ext4_dir_dx_entry_get_block(dx_blk->position);
	*index_full = ext4_dir_dx_climit_get_count(climit) >=
		      ext4_dir_dx_climit_get_limit(climit);
	if (!*index_full &&
	    ext4_fs_get_inode_dblk_idx(parent, idx, &addr, false) == EOK &&
	    ext4_trans_block_get(fs->bdev, &leaf, addr) == EOK) {
		fits = ext4_dir_block_has_room(&fs->sb, &leaf, name_len);
		if (ext4_block_set(fs->bdev, &leaf) != EOK)
			fits = false;
	}
	for (it = dx_blks; it <= dx_blk; it++)
		if (ext4_block_set(fs->bdev, &it->b) != EOK)
			fits = false;
	return fits;
}

/* Added by SOS (lib/lwext4/SOS-CHANGES.md): see ext4_dir_idx.h. Only the index
 * is read, no leaf. */
int ext4_dir_dx_takes(struct ext4_inode_ref *dir, const char *name,
		      uint32_t name_len)
{
	struct ext4_fs *fs = dir->fs;
	struct ext4_block root;
	struct ext4_hash_info hinfo;
	struct ext4_dir_idx_block dx_blks[2], *dx_blk;
	ext4_fsblk_t addr;

	if (!ext4_sb_feature_com(&fs->sb, EXT4_FCOM_DIR_INDEX) ||
	    !ext4_inode_has_flag(dir->inode, EXT4_INODE_FLAG_INDEX))
		return EOK;
	int r = ext4_fs_get_inode_dblk_idx(dir, 0, &addr, false);
	if (r == EOK)
		r = ext4_trans_block_get(fs->bdev, &root, addr);
	if (r != EOK)
		return r;
	r = ext4_dir_hinfo_init(&hinfo, &root, &fs->sb, name_len, name);
	if (r == EOK)
		r = ext4_dir_dx_get_leaf(&hinfo, dir, &root, &dx_blk, dx_blks);
	else
		r = EXT4_ERR_BAD_DX_DIR;
	if (r != EOK) {
		ext4_block_set(fs->bdev, &root);
		return r == EXT4_ERR_BAD_DX_DIR ? EOK : r;
	}

	uint32_t chained = 0;
	do {
		r = ++chained >= DX_CHAIN_FULL ? ENOSPC
			: ext4_dir_dx_next_block(dir, hinfo.hash, dx_blk, dx_blks);
	} while (r == ENOENT);
	if (r == EXT4_ERR_BAD_DX_DIR)
		r = EOK;	/* damage: the addition says so */
	for (struct ext4_dir_idx_block *it = dx_blks; it <= dx_blk; it++) {
		int r2 = ext4_block_set(fs->bdev, &it->b);
		if (r == EOK)
			r = r2;
	}
	return r;
}

int ext4_dir_dx_add_entry(struct ext4_inode_ref *parent,
			  struct ext4_inode_ref *child, const char *name, uint32_t name_len)
{
	int rc2 = EOK;
	int r;
	/* Get direct block 0 (index root) */
	ext4_fsblk_t rblock_addr;
	r =  ext4_fs_get_inode_dblk_idx(parent, 0, &rblock_addr, false);
	if (r != EOK)
		return r;

	struct ext4_fs *fs = parent->fs;
	struct ext4_block root_blk;

	r = ext4_trans_block_get(fs->bdev, &root_blk, rblock_addr);
	if (r != EOK)
		return r;

	if (!ext4_dir_dx_csum_verify(parent, (void*)root_blk.data)) {
		ext4_dbg(DEBUG_DIR_IDX,
			 DBG_WARN "HTree root checksum failed."
			 "Inode: %" PRIu32", "
			 "Block: %" PRIu32"\n",
			 parent->index,
			 (uint32_t)0);
	}

	/* Initialize hinfo structure (mainly compute hash) */
	struct ext4_hash_info hinfo;
	r = ext4_dir_hinfo_init(&hinfo, &root_blk, &fs->sb, name_len, name);
	if (r != EOK) {
		ext4_block_set(fs->bdev, &root_blk);
		return EXT4_ERR_BAD_DX_DIR;
	}

	/*
	 * Hardcoded number 2 means maximum height of index
	 * tree defined in Linux.
	 */
	struct ext4_dir_idx_block dx_blks[2];
	struct ext4_dir_idx_block *dx_blk;
	struct ext4_dir_idx_block *dx_it;

	r = ext4_dir_dx_get_leaf(&hinfo, parent, &root_blk, &dx_blk, dx_blks);
	if (r != EOK) {
		/* No path was set up, only the root is held. Changed by SOS:
		 * as in a lookup, the error is passed on. */
		ext4_block_set(fs->bdev, &root_blk);
		return r;
	}

	/* Try to insert to existing data block */
	uint32_t leaf_block_idx = ext4_dir_dx_entry_get_block(dx_blk->position);
	ext4_fsblk_t leaf_block_addr;
	r = ext4_fs_get_inode_dblk_idx(parent, leaf_block_idx,
						&leaf_block_addr, false);
	if (r != EOK)
		goto release_index;

	/* Changed by SOS (lib/lwext4/SOS-CHANGES.md): a leaf is no node of the
	 * index. */
	if (dx_path_has(dx_blks, dx_blk, leaf_block_addr) ||
	    dx_root_names(dx_blks, dx_blk, leaf_block_idx)) {
		r = EIO;
		goto release_index;
	}

	/*
	 * Check if there is needed to split index node
	 * (and recursively also parent nodes)
	 */
	r = ext4_dir_dx_split_index(parent, dx_blks, dx_blk, &dx_blk,
				    leaf_block_addr);
	if (r != EOK)
		goto release_index; /* target_block is not loaded yet */

	struct ext4_block target_block;
	r = ext4_trans_block_get(fs->bdev, &target_block, leaf_block_addr);
	if (r != EOK)
		goto release_index;

	if (!ext4_dir_csum_verify(parent,(void *)target_block.data)) {
		ext4_dbg(DEBUG_DIR_IDX,
				DBG_WARN "HTree leaf block checksum failed."
				"Inode: %" PRIu32", "
				"Block: %" PRIu32"\n",
				parent->index,
				leaf_block_idx);
	}

	/* Check if insert operation passed */
	r = ext4_dir_try_insert_entry(&fs->sb, parent, &target_block, child,
					name, name_len);
	/* Inserted, or the leaf is corrupted: do not try to split it */
	if (r != ENOSPC)
		goto release_target_index;

	/* Split entries to two blocks (includes sorting by hash value) */
	struct ext4_block new_block;
	bool to_new;
	r = ext4_dir_dx_split_data(parent, &hinfo, &target_block, dx_blks,
				   dx_blk, name_len, &new_block, &to_new);
	if (r != EOK)
		goto release_target_index;

	/* Save the new entry: the split left room for it */
	r = ext4_dir_try_insert_entry(&fs->sb, parent,
				      to_new ? &new_block : &target_block,
				      child, name, name_len);

	/* Cleanup. Changed by SOS (lib/lwext4/SOS-CHANGES.md): the first error
	 * is returned, and the other blocks are given back as well. */
	rc2 = new_block.buf ? ext4_block_set(fs->bdev, &new_block) : EOK;
	if (r == EOK)
		r = rc2;

/* Cleanup operations */

release_target_index:
	rc2 = r;

	r = ext4_block_set(fs->bdev, &target_block);
	if (r != EOK)
		return r;

release_index:
	if (r != EOK)
		rc2 = r;

	dx_it = dx_blks;

	while (dx_it <= dx_blk) {
		r = ext4_block_set(fs->bdev, &dx_it->b);
		if (r != EOK)
			return r;

		dx_it++;
	}

	return rc2;
}

/* Added by SOS (lib/lwext4/SOS-CHANGES.md): see ext4_dir_idx.h. */
bool ext4_dir_dx_wanted(struct ext4_sblock *sb)
{
	return ext4_sb_feature_com(sb, EXT4_FCOM_DIR_INDEX) &&
	       !ext4_sb_feature_ro_com(sb, EXT4_FRO_COM_METADATA_CSUM) &&
	       ext4_get8(sb, default_hash_version) <= EXT2_HTREE_TEA;
}

/* The bytes an entry needs without the free ones after its name. */
static uint32_t dx_entry_used(struct ext4_sblock *sb, struct ext4_dir_en *en)
{
	return (sizeof(struct ext4_fake_dir_entry) +
		ext4_dir_en_get_name_len(sb, en) + 3) & ~3u;
}

int ext4_dir_dx_convert(struct ext4_inode_ref *dir)
{
	struct ext4_fs *fs = dir->fs;
	struct ext4_sblock *sb = &fs->sb;
	const uint32_t bs = ext4_sb_get_block_size(sb);
	struct ext4_block old, leaf;
	ext4_fsblk_t addr;
	uint32_t off, n = 0, parent = 0;

	int r = ext4_fs_get_inode_dblk_idx(dir, 0, &addr, false);
	if (r != EOK)
		return r;
	if (!addr)
		return EIO;
	r = ext4_trans_block_get(fs->bdev, &old, addr);
	if (r != EOK)
		return r;

	/* All of it is checked before anything changes. */
	for (off = 0; off < bs; n++) {
		struct ext4_dir_en *en = (void *)(old.data + off);
		if (!ext4_dir_en_is_valid(sb, bs, off, en)) {
			r = EIO;
			break;
		}
		if (n < 2 && (!ext4_dir_en_get_inode(en) ||
			      ext4_dir_en_get_name_len(sb, en) != n + 1 ||
			      memcmp(en->name, "..", n + 1))) {
			r = ENOTSUP;
			break;
		}
		/* A record in use without a name has no place in a leaf. */
		if (ext4_dir_en_get_inode(en) && !ext4_dir_en_get_name_len(sb, en)) {
			r = ENOTSUP;
			break;
		}
		if (n == 1)
			parent = ext4_dir_en_get_inode(en);
		off += ext4_dir_en_get_entry_len(en);
	}
	if (r == EOK && n < 2)
		r = ENOTSUP;

	ext4_lblk_t at = 0;
	if (r == EOK)
		r = ext4_fs_append_inode_dblk(dir, &addr, &at);
	/* A bitmap that has the directory's own block free is damage. */
	if (r == EOK && (at != 1 || addr == old.lb_id))
		r = EIO;
	if (r == EOK)
		r = ext4_trans_block_get_noread(fs->bdev, &leaf, addr);
	if (r != EOK) {
		ext4_block_set(fs->bdev, &old);
		return r;
	}

	/* The names go to the new block, without the room between them. */
	uint32_t to = 0, last = 0;
	memset(leaf.data, 0, bs);
	for (off = 0, n = 0; off < bs; n++) {
		struct ext4_dir_en *en = (void *)(old.data + off);
		off += ext4_dir_en_get_entry_len(en);
		if (n < 2 || !ext4_dir_en_get_inode(en))
			continue;
		const uint32_t used = dx_entry_used(sb, en);
		memcpy(leaf.data + to, en, sizeof(struct ext4_fake_dir_entry) +
					    ext4_dir_en_get_name_len(sb, en));
		ext4_dir_en_set_entry_len((void *)(leaf.data + to), used);
		last = to;
		to += used;
	}
	ext4_dir_en_set_entry_len((void *)(leaf.data + last), bs - last);
	ext4_trans_set_block_dirty(leaf.buf);
	r = ext4_block_set(fs->bdev, &leaf);

	/* And the old block becomes the index's root. */
	struct ext4_dir_idx_root *root = (void *)old.data;
	dx_root_make(dir, dir, old.data);
	ext4_dx_dot_en_set_inode(&root->dots[1], parent);
	ext4_dir_dx_entry_set_block(root->en, at);
	ext4_trans_set_block_dirty(old.buf);
	int r2 = ext4_block_set(fs->bdev, &old);
	if (r == EOK)
		r = r2;
	if (r == EOK) {
		ext4_inode_set_flag(dir->inode, EXT4_INODE_FLAG_INDEX);
		dir->dirty = true;
	}
	return r;
}

int ext4_dir_dx_reset_parent_inode(struct ext4_inode_ref *dir,
                                   uint32_t parent_inode)
{
	/* Load block 0, where will be index root located */
	ext4_fsblk_t fblock;
	int rc = ext4_fs_get_inode_dblk_idx(dir, 0, &fblock, false);
	if (rc != EOK)
		return rc;

	struct ext4_block block;
	rc = ext4_trans_block_get(dir->fs->bdev, &block, fblock);
	if (rc != EOK)
		return rc;

	if (!ext4_dir_dx_csum_verify(dir, (void *)block.data)) {
		ext4_dbg(DEBUG_DIR_IDX,
			 DBG_WARN "HTree root checksum failed."
			 "Inode: %" PRIu32", "
			 "Block: %" PRIu32"\n",
			 dir->index,
			 (uint32_t)0);
	}

	/* Initialize pointers to data structures */
	struct ext4_dir_idx_root *root = (void *)block.data;

	/* Fill the inode field with a new parent ino. */
	ext4_dx_dot_en_set_inode(&root->dots[1], parent_inode);

	ext4_dir_set_dx_csum(dir, (void *)block.data);
	ext4_trans_set_block_dirty(block.buf);

	return ext4_block_set(dir->fs->bdev, &block);
}

/* Changed by SOS (lib/lwext4/SOS-CHANGES.md): a listing in hash order.
 * The entry after a key (major hash, minor hash, inode), so that a
 * listing's cursor is the last key it gave: entries that move when a
 * leaf splits keep their keys, and are given once. */

struct dir_after {
	bool first;			/* no cursor: the smallest key */
	uint32_t major, minor, ino;	/* the cursor */
	bool found;
	uint32_t b_major, b_minor, b_ino; /* the best so far */
	uint8_t b_type;
	char *name;			/* its name, 256 bytes */
};

/* The next entries of one leaf, sorted by key, so that a listing hashes a
 * leaf's names once for up to DIR_WIN_MAX entries, not once for each. It
 * holds the smallest keys after `base` in block `lba`; `all`: there are no
 * more in it. `sole`: no other block of the directory holds a key between
 * `base` and `end` (the next leaf's first hash, or 2^32), so the index needn't
 * be walked either. One for all listings: two at once take turns filling it.
 *
 * What it says of a block holds until the block changes, and `sole` until the
 * directory grows as well (a directory without an index takes a new block
 * without changing its others): ext4_dir_idx_block_changed() forgets the
 * window at the first, its size tells the second, and a mount forgets it too.
 * Freeing a block doesn't: the directory's generation tells one removed and
 * made again on the same inode. A failed call
 * may change a cached block without a word, so it isn't used once the card
 * takes no more writes. */
#define DIR_WIN_MAX 64

struct dir_win_key {
	uint32_t major, minor, ino;
	uint16_t off;			/* the entry's place in the block */
};

static struct {
	struct ext4_blockdev *bdev;	/* NULL: holds nothing */
	uint64_t lba;
	uint64_t end;
	uint32_t dir, gen;		/* the directory */
	uint64_t size;			/* and its size then */
	uint32_t b_major, b_minor, b_ino; /* base */
	bool b_first;			/* base is before every key */
	bool all, sole, indexed;
	bool used;			/* it holds a name, before the base or not */
	uint16_t n;
	struct dir_win_key key[DIR_WIN_MAX];
} dir_win;

void ext4_dir_idx_block_changed(struct ext4_blockdev *bdev, uint64_t lba)
{
	if (dir_win.bdev == bdev && dir_win.lba == lba)
		dir_win.bdev = NULL;
}

void ext4_dir_idx_forget(void)
{
	dir_win.bdev = NULL;
}

static bool dir_key_less(uint32_t a1, uint32_t a2, uint32_t a3, uint32_t b1,
			 uint32_t b2, uint32_t b3)
{
	if (a1 != b1)
		return a1 < b1;
	if (a2 != b2)
		return a2 < b2;
	return a3 < b3;
}

/* A key put in its place in the window, the largest dropped when it is
 * full. */
static void dir_win_add(uint32_t major, uint32_t minor, uint32_t ino,
			uint32_t off)
{
	uint32_t i = dir_win.n;
	if (i == DIR_WIN_MAX) {
		const struct dir_win_key *last = &dir_win.key[i - 1];
		dir_win.all = false;
		if (!dir_key_less(major, minor, ino, last->major, last->minor,
				  last->ino))
			return;
		i--;
	} else {
		dir_win.n++;
	}
	for (; i; i--) {
		const struct dir_win_key *p = &dir_win.key[i - 1];
		if (!dir_key_less(major, minor, ino, p->major, p->minor, p->ino))
			break;
		dir_win.key[i] = *p;
	}
	dir_win.key[i] = (struct dir_win_key){ major, minor, ino, (uint16_t)off };
}

/* Every used entry of one directory block after the cursor into the window.
 * A record that doesn't fit its block is EIO. */
static int dir_win_fill(struct ext4_sblock *sb,
			const struct ext4_hash_info *hi, uint8_t *data,
			uint32_t bs, const struct dir_after *a)
{
	uint32_t off = 0;

	dir_win.n = 0;
	dir_win.all = true;
	dir_win.used = false;

	while (off + 8 <= bs) {
		struct ext4_dir_en *de = (void *)(data + off);
		uint16_t rl = ext4_dir_en_get_entry_len(de);
		if (rl < 8 || (rl & 3) || rl > bs - off)
			return EIO;
		uint32_t ino = ext4_dir_en_get_inode(de);
		uint16_t nl = ext4_dir_en_get_name_len(sb, de);
		if (ino && nl) {
			if (nl > 255 || 8u + nl > rl)
				return EIO;
			dir_win.used = true;
			uint32_t major, minor;
			int r = ext2_htree_hash((const char *)de->name, nl,
						hi->seed, hi->hash_version,
						&major, &minor);
			if (r != EOK)
				return r;
			if (a->first || dir_key_less(a->major, a->minor, a->ino,
						     major, minor, ino))
				dir_win_add(major, minor, ino, off);
		}
		off += rl;
	}
	return EOK;
}

/* The window's first key after the cursor, or NULL. */
static const struct dir_win_key *dir_win_next(const struct dir_after *a)
{
	uint32_t lo = 0, hi = dir_win.n;
	while (lo < hi && !a->first) {
		uint32_t mid = (lo + hi) / 2;
		const struct dir_win_key *k = &dir_win.key[mid];
		if (dir_key_less(a->major, a->minor, a->ino, k->major, k->minor,
				 k->ino))
			hi = mid;
		else
			lo = mid + 1;
	}
	return lo < dir_win.n ? &dir_win.key[lo] : NULL;
}

/* Whether the window knows what follows the cursor in its block. */
static bool dir_win_covers(const struct ext4_inode_ref *ref,
			   const struct dir_after *a)
{
	if (!dir_win.bdev || dir_win.bdev != ref->fs->bdev ||
	    dir_win.bdev->write_error || dir_win.dir != ref->index ||
	    dir_win.gen != ext4_inode_get_generation(ref->inode) ||
	    dir_win.size != ext4_inode_get_size(&ref->fs->sb, ref->inode))
		return false;
	if (!dir_win.b_first &&
	    (a->first || dir_key_less(a->major, a->minor, a->ino, dir_win.b_major,
				      dir_win.b_minor, dir_win.b_ino)))
		return false;
	return dir_win.all || dir_win_next(a);
}

/* The window's entry k, from its block, as the best so far. */
static int dir_win_take(struct ext4_sblock *sb, const struct dir_win_key *k,
			uint8_t *data, uint32_t bs, struct dir_after *a)
{
	struct ext4_dir_en *de = (void *)(data + k->off);
	uint16_t nl = ext4_dir_en_get_name_len(sb, de);
	if (!nl || nl > 255 || k->off + 8u + nl > bs ||
	    ext4_dir_en_get_inode(de) != k->ino)
		return EIO;
	a->found = true;
	a->b_major = k->major;
	a->b_minor = k->minor;
	a->b_ino = k->ino;
	a->b_type = ext4_dir_en_get_inode_type(sb, de);
	memcpy(a->name, de->name, nl);
	a->name[nl] = 0;
	return EOK;
}

/* No other block holds a key between the cursor and `end`. A window filled
 * for an earlier cursor, with a leaf before it still to give, starts at this
 * one from now on. */
static void dir_win_sole(const struct dir_after *a, bool indexed, uint64_t end)
{
	if (!dir_win.sole) {
		dir_win.b_first = a->first;
		dir_win.b_major = a->major;
		dir_win.b_minor = a->minor;
		dir_win.b_ino = a->ino;
	}
	dir_win.sole = true;
	dir_win.indexed = indexed;
	dir_win.end = end;
}

/* The answer from the window alone: true, with *r EOK and `a` filled (or not
 * found: the listing's end), or an error. */
static bool dir_win_answer(struct ext4_inode_ref *ref, bool indexed,
			   struct dir_after *a, int *r)
{
	struct ext4_fs *fs = ref->fs;
	if (!dir_win_covers(ref, a) || !dir_win.sole ||
	    dir_win.indexed != indexed)
		return false;
	const struct dir_win_key *k = dir_win_next(a);
	if (!k) {
		*r = EOK;
		return dir_win.end > UINT32_MAX;
	}
	if (k->major >= dir_win.end)
		return false;
	struct ext4_block b;
	*r = ext4_trans_block_get(fs->bdev, &b, dir_win.lba);
	if (*r != EOK)
		return true;
	*r = dir_win_take(&fs->sb, k, b.data, ext4_sb_get_block_size(&fs->sb), a);
	int r2 = ext4_block_set(fs->bdev, &b);
	if (*r != EOK) {		/* the block isn't what it was */
		dir_win.bdev = NULL;
		a->found = false;
		return false;
	}
	*r = r2;
	return true;
}

/* One block of the directory, by its number in it: its first entry after the
 * cursor, if it is before the best so far. The window holds the block after
 * it; its `sole` is false until the caller says otherwise. */
static int dir_after_block(struct ext4_inode_ref *ref,
			   const struct ext4_hash_info *hi, uint32_t iblock,
			   struct dir_after *a)
{
	struct ext4_fs *fs = ref->fs;
	ext4_fsblk_t fblk;
	struct ext4_block b;
	int r = ext4_fs_get_inode_dblk_idx(ref, iblock, &fblk, false);
	if (r != EOK)
		return r;
	if (!fblk)
		return EIO;		/* a hole: as ext4_dir.c reads one */
	r = ext4_trans_block_get(fs->bdev, &b, fblk);
	if (r != EOK)
		return r;
	uint32_t bs = ext4_sb_get_block_size(&fs->sb);
	if (dir_win.lba != fblk || !dir_win_covers(ref, a)) {
		dir_win.bdev = NULL;		/* nothing while it is filled */
		r = dir_win_fill(&fs->sb, hi, b.data, bs, a);
		if (r == EOK) {
			dir_win.bdev = fs->bdev;
			dir_win.lba = fblk;
			dir_win.dir = ref->index;
			dir_win.gen = ext4_inode_get_generation(ref->inode);
			dir_win.size = ext4_inode_get_size(&fs->sb, ref->inode);
			dir_win.b_first = a->first;
			dir_win.b_major = a->major;
			dir_win.b_minor = a->minor;
			dir_win.b_ino = a->ino;
			dir_win.sole = false;
		}
	}
	if (r == EOK) {
		const struct dir_win_key *k = dir_win_next(a);
		if (k && (!a->found ||
			  dir_key_less(k->major, k->minor, k->ino, a->b_major,
				       a->b_minor, a->b_ino)))
			r = dir_win_take(&fs->sb, k, b.data, bs, a);
	}
	int r2 = ext4_block_set(fs->bdev, &b);
	return r != EOK ? r : r2;
}

/* A directory without an index: every block (it is one, on the volumes
 * SOS mounts), keys by the superblock's hash. */
static int dir_after_linear(struct ext4_inode_ref *ref, struct dir_after *a)
{
	struct ext4_sblock *sb = &ref->fs->sb;
	struct ext4_hash_info hi;
	uint32_t bs = ext4_sb_get_block_size(sb);
	uint64_t blocks = ext4_inode_get_size(sb, ref->inode) / bs;

	if (blocks > EXT4_DIR_LINEAR_MAX)
		return EIO;
	hi.hash_version = ext4_get8(sb, default_hash_version);
	if (hi.hash_version <= EXT2_HTREE_TEA &&
	    ext4_sb_check_flag(sb, EXT4_SUPERBLOCK_FLAGS_UNSIGNED_HASH))
		hi.hash_version += 3;
	hi.seed = ext4_get8(sb, hash_seed);
	for (uint32_t i = 0; i < blocks; i++) {
		int r = dir_after_block(ref, &hi, i, a);
		if (r != EOK)
			return r;
	}
	if (blocks == 1)
		dir_win_sole(a, false, 1ull << 32);
	return EOK;
}

/* What one call passes at most, see below. */
#define DX_STRAY_MAX 8
#define DX_EMPTY_STEP 256

/* An indexed directory: from the leaf the cursor's hash leads to, leaf by
 * leaf in hash order, until the next leaf starts past the best found.
 * EXT4_ERR_BAD_DX_DIR: the index can't be read. EAGAIN: nothing up to the
 * key in b_major, b_minor and b_ino, from where the next call goes on. */
static int dir_after_dx(struct ext4_inode_ref *ref, struct dir_after *a)
{
	struct ext4_fs *fs = ref->fs;
	ext4_fsblk_t root_addr;
	struct ext4_block root;
	struct ext4_hash_info hi;
	struct ext4_dir_idx_block dx_blocks[2];
	struct ext4_dir_idx_block *dx_block;
	int r = ext4_fs_get_inode_dblk_idx(ref, 0, &root_addr, false);
	if (r != EOK)
		return r;
	r = ext4_trans_block_get(fs->bdev, &root, root_addr);
	if (r != EOK)
		return r;
	if (ext4_dir_hinfo_init(&hi, &root, &fs->sb, 0, NULL) != EOK) {
		ext4_block_set(fs->bdev, &root);
		return EXT4_ERR_BAD_DX_DIR;
	}
	hi.hash = a->first ? 0 : a->major;
	hi.minor_hash = 0;
	r = ext4_dir_dx_get_leaf(&hi, ref, &root, &dx_block, dx_blocks);
	if (r != EOK) {
		ext4_block_set(fs->bdev, &root);
		/* No memory is said as such, not as a card error. */
		return r == EXT4_ERR_BAD_DX_DIR || r == ENOMEM ? r : EIO;
	}
	bool later = false;
	/* Changed by SOS (lib/lwext4/SOS-CHANGES.md): what the walk passes:
	 * leaves that go on with a hash, or come after the best one found;
	 * leaves that start past the cursor's hash and hold only names before it
	 * (a sound index has none, one with old damage a few; among the leaves of
	 * the cursor's own hash the names have no order, so those don't count);
	 * and empty ones, as many as names were removed. */
	uint32_t chained = 0, strays = 0, empty = 0;
	uint32_t at = hi.hash;
	/* An index that names more leaves than the directory has blocks names
	 * some twice: damage, and read as a directory without one. */
	uint64_t leaves = ext4_inode_get_size(&fs->sb, ref->inode) /
			  ext4_sb_get_block_size(&fs->sb);
	for (;;) {
		if (!leaves--) {
			r = EXT4_ERR_BAD_DX_DIR;
			break;
		}
		uint32_t leaf = ext4_dir_dx_entry_get_block(dx_block->position);
		/* The leaf the cursor's hash leads to holds every key from the
		 * cursor to where the next leaf starts, and a new one goes
		 * there too. A later leaf says nothing of the ones passed over
		 * to reach it, even empty: a file made there changes only them. */
		bool sole = !later;
		later = true;
		r = dir_after_block(ref, &hi, leaf, a);
		if (r != EOK)
			break;
		if (!a->found && dir_win.used) {
			if ((at & ~1u) > (hi.hash & ~1u))
				strays++;
		} else if (!a->found) {
			empty++;
		}
		if (chained > DX_CHAIN_MAX || strays > DX_STRAY_MAX) {
			r = EXT4_ERR_BAD_DX_DIR;
			break;
		}
		/* An odd hash: the next leaf whatever its start (no collision
		 * test); ENOENT when it moved there, EOK past the last. */
		r = ext4_dir_dx_next_block(ref, 1, dx_block, dx_blocks);
		if (r == EOK) {
			if (sole)
				dir_win_sole(a, true, 1ull << 32);
			break;
		}
		if (r != ENOENT)
			break;
		r = EOK;
		/* The leaf's first hash: in its index entry, or, for the first
		 * entry of an index node (which holds the count), its parent's.
		 * The low bit marks a leaf that goes on with the previous one's
		 * hash. */
		uint32_t start;
		if (dx_block->position == dx_block->entries && dx_block > dx_blocks)
			start = ext4_dir_dx_entry_get_hash((dx_block - 1)->position);
		else
			start = ext4_dir_dx_entry_get_hash(dx_block->position);
		if (sole)
			dir_win_sole(a, true, start & ~1u);
		if (a->found && a->b_major < (start & ~1u))
			break;
		if ((start & ~1u) < (at & ~1u)) {	/* not in order */
			r = EXT4_ERR_BAD_DX_DIR;
			break;
		}
		/* Each hash has its own leaves counted: the last one's are
		 * behind, when nothing is found yet or what is found may go on
		 * in the leaves of this one. */
		bool same = (start & ~1u) == (at & ~1u);
		if (!same && (!a->found || a->b_major == (start & ~1u))) {
			empty += chained;
			chained = 0;
		}
		if (a->found || same) {
			chained++;
		} else if (empty >= DX_EMPTY_STEP) {
			/* Enough for one call: on from this leaf. */
			a->b_major = start & ~1u;
			a->b_minor = 0;
			a->b_ino = 0;
			r = EAGAIN;
			break;
		}
		at = start;
	}
	for (struct ext4_dir_idx_block *t = dx_blocks; t <= dx_block; t++) {
		int r2 = ext4_block_set(fs->bdev, &t->b);
		if (r == EOK && r2 != EOK)
			r = r2;
	}
	return r;
}

int ext4_dir_entry_after_key(struct ext4_inode_ref *dir, bool first,
			     uint32_t *major, uint32_t *minor, uint32_t *ino,
			     uint8_t *type, char name[256])
{
	struct dir_after a = {
		.first = first,
		.major = *major,
		.minor = *minor,
		.ino = *ino,
		.name = name,
	};
	int r = EXT4_ERR_BAD_DX_DIR;
	bool indexed = false;

#if CONFIG_DIR_INDEX_ENABLE
	indexed = ext4_sb_feature_com(&dir->fs->sb, EXT4_FCOM_DIR_INDEX) &&
		  ext4_inode_has_flag(dir->inode, EXT4_INODE_FLAG_INDEX);
#endif
	bool known = dir_win_answer(dir, indexed, &a, &r);
	if (!known && indexed)
		r = dir_after_dx(dir, &a);
	else if (!known)
		r = EXT4_ERR_BAD_DX_DIR;
	if (r == EXT4_ERR_BAD_DX_DIR) {
		a.found = false;
		r = dir_after_linear(dir, &a);
	}
	if (r == EAGAIN) {
		*major = a.b_major;
		*minor = a.b_minor;
		*ino = a.b_ino;
		return r;
	}
	if (r != EOK)
		return r;
	if (!a.found)
		return ENOENT;
	*major = a.b_major;
	*minor = a.b_minor;
	*ino = a.b_ino;
	*type = a.b_type;
	return EOK;
}

/**
 * @}
 */
