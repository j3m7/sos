/*
 * Copyright (c) 2013 Grzegorz Kostka (kostka.grzegorz@gmail.com)
 *
 *
 * HelenOS:
 * Copyright (c) 2012 Martin Sucha
 * Copyright (c) 2012 Frantisek Princ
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
 * @file  ext4_dir_idx.h
 * @brief Directory indexing procedures.
 */

#ifndef EXT4_DIR_IDX_H_
#define EXT4_DIR_IDX_H_

#ifdef __cplusplus
extern "C" {
#endif

#include <ext4_config.h>
#include <ext4_types.h>

#include <ext4_fs.h>
#include <ext4_dir.h>

#include <stdint.h>
#include <stdbool.h>

/* Changed by SOS (lib/lwext4/SOS-CHANGES.md): the most blocks a linear
 * search or insertion walks. A directory past one block has an index on the
 * volumes SOS mounts (lwext4 indexes every directory it makes, Linux the
 * moment one grows a second block), so a larger one without it is damage, or
 * an index found damaged; walking it would read every block in one call. */
#define EXT4_DIR_LINEAR_MAX 64

struct ext4_dir_idx_block {
	struct ext4_block b;
	struct ext4_dir_idx_entry *entries;
	struct ext4_dir_idx_entry *position;
};

#define EXT4_DIR_DX_INIT_BCNT 2


/**@brief Initialize index structure of new directory.
 * @param dir Pointer to directory i-node
 * @param parent Pointer to parent directory i-node
 * @return Error code
 */
int ext4_dir_dx_init(struct ext4_inode_ref *dir,
		     struct ext4_inode_ref *parent);

/**@brief Try to find directory entry using directory index.
 * @param result    Output value - if entry will be found,
 *                  than will be passed through this parameter
 * @param inode_ref Directory i-node
 * @param name_len  Length of name to be found
 * @param name      Name to be found
 * @return Error code
 */
int ext4_dir_dx_find_entry(struct ext4_dir_search_result *result,
			   struct ext4_inode_ref *inode_ref, size_t name_len,
			   const char *name);

/**@brief The used entry with the smallest key (major hash, minor hash,
 *        inode) after a cursor, for a listing in hash order: an entry that
 *        moves when a leaf splits keeps its key. Changed by SOS
 *        (lib/lwext4/SOS-CHANGES.md).
 * @param dir    Directory i-node
 * @param first  No cursor: the smallest key
 * @param major  In: the cursor's major hash; out: the entry's
 * @param minor  In: the cursor's minor hash; out: the entry's
 * @param ino    In: the cursor's inode; out: the entry's
 * @param type   Out: the entry's type (EXT4_DE_*)
 * @param name   Out: its name, NUL-terminated (256 bytes)
 * @return EOK, ENOENT past the last, EIO for damage, EAGAIN when it passed many
 *         empty blocks and the key to go on from is in major, minor and ino, or
 *         another error
 */
int ext4_dir_entry_after_key(struct ext4_inode_ref *dir, bool first,
			     uint32_t *major, uint32_t *minor, uint32_t *ino,
			     uint8_t *type, char name[256]);

/**@brief A block of the volume was changed, or is about to be read again:
 *        what a listing remembers of it is forgotten. Changed by SOS
 *        (lib/lwext4/SOS-CHANGES.md).
 * @param bdev Block device
 * @param lba  The block
 */
void ext4_dir_idx_block_changed(struct ext4_blockdev *bdev, uint64_t lba);

/**@brief The same for whatever a listing remembers (a mount). */
void ext4_dir_idx_forget(void);

/**@brief Whether a directory of this volume gets an index when it outgrows its
 *        only block. Added by SOS (lib/lwext4/SOS-CHANGES.md).
 */
bool ext4_dir_dx_wanted(struct ext4_sblock *sb);

/**@brief Gives a directory of one block an index: its names go to a second
 *        block, and the first becomes the index's root. Nothing is changed
 *        when the block isn't sound (EIO), doesn't begin with "." and "..",
 *        or has a record in use without a name (ENOTSUP). Added by SOS (lib/lwext4/SOS-CHANGES.md).
 */
int ext4_dir_dx_convert(struct ext4_inode_ref *dir);

/**@brief Whether an indexed directory takes one more name of `name`'s hash:
 *        ENOSPC when as many leaves are full of them as are followed. Asked
 *        before a call changes anything; EOK for a directory without an index,
 *        or a damaged one. Added by SOS (lib/lwext4/SOS-CHANGES.md).
 */
int ext4_dir_dx_takes(struct ext4_inode_ref *dir, const char *name,
		      uint32_t name_len);

/**@brief Whether ext4_dir_dx_add_entry() of `name` would neither split the
 *        leaf nor grow the index. false also when that can't be told, or on an
 *        error. Nothing is changed. (SOS)
 * @param index_full Whether the index would grow by a block or a level if the
 *                   leaf is split; true also when that can't be told
 */
bool ext4_dir_dx_name_fits(struct ext4_inode_ref *parent, const char *name,
			   uint32_t name_len, bool *index_full);

/**@brief Add new entry to indexed directory
 * @param parent Directory i-node
 * @param child  I-node to be referenced from directory entry
 * @param name   Name of new directory entry
 * @return Error code
 */
int ext4_dir_dx_add_entry(struct ext4_inode_ref *parent,
			  struct ext4_inode_ref *child, const char *name, uint32_t name_len);

/**@brief Add new entry to indexed directory
 * @param dir           Directory i-node
 * @param parent_inode  parent inode index
 * @return Error code
 */
int ext4_dir_dx_reset_parent_inode(struct ext4_inode_ref *dir,
                                   uint32_t parent_inode);

#ifdef __cplusplus
}
#endif

#endif /* EXT4_DIR_IDX_H_ */

/**
 * @}
 */
