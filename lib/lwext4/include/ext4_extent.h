/*
 * Copyright (c) 2013 Grzegorz Kostka (kostka.grzegorz@gmail.com)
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
 * @file  ext4_extent.h
 * @brief More complex filesystem functions.
 */
#ifndef EXT4_EXTENT_H_
#define EXT4_EXTENT_H_

#ifdef __cplusplus
extern "C" {
#endif

#include <ext4_config.h>
#include <ext4_types.h>
#include <ext4_inode.h>

void ext4_extent_tree_init(struct ext4_inode_ref *inode_ref);


int ext4_extent_get_blocks(struct ext4_inode_ref *inode_ref, ext4_lblk_t iblock,
			   uint32_t max_blocks, ext4_fsblk_t *result, bool create,
			   uint32_t *blocks_count);


/**@brief Release all data blocks starting from specified logical block.
 * @param inode_ref   I-node to release blocks from
 * @param iblock_from First logical block to release
 * @return Error code */
int ext4_extent_remove_space(struct ext4_inode_ref *inode_ref, ext4_lblk_t from,
			     ext4_lblk_t to);

/* Changed by SOS (lib/lwext4/SOS-CHANGES.md): the logical block after the
 * inode's last extent, 0 with none. */
int ext4_extent_mapped_end(struct ext4_inode_ref *inode_ref, uint64_t *end);

/* Changed by SOS (lib/lwext4/SOS-CHANGES.md): an extent, unwritten or not: its
 * first logical block, its length and its first physical block; and the n_tree
 * blocks of the tree that are empty, and freed, once it and all after it are
 * cut. */
#define EXT4_EXTENT_TREE_MAX 5
struct ext4_extent_run {
	ext4_lblk_t first;
	uint32_t len;
	ext4_fsblk_t pblock;
	uint32_t n_tree;
	ext4_fsblk_t tree[EXT4_EXTENT_TREE_MAX];
};

/* Changed by SOS (lib/lwext4/SOS-CHANGES.md): the extent that holds logical
 * block iblock, or else the last one before it; len is 0 when there is none. */
int ext4_extent_at_or_before(struct ext4_inode_ref *inode_ref,
			     ext4_lblk_t iblock, struct ext4_extent_run *run);

/* Changed by SOS (lib/lwext4/SOS-CHANGES.md): how many new blocks the tree may
 * take for an extent put in at iblock: one for each full level from the leaf
 * up, the inode's own included. A level that takes only one more entry counts
 * as full: a block written in an unwritten extent can put in two. 0 for an
 * inode without a tree of extents. */
int ext4_extent_new_blocks(struct ext4_inode_ref *inode_ref, ext4_lblk_t iblock,
			   uint32_t *n);

/**@brief The levels of an inode's extent tree under the inode, 0 when it holds
 *        the extents itself. Only for an inode with extents. (SOS) */
uint32_t ext4_extent_depth(struct ext4_inode *inode);

#ifdef __cplusplus
}
#endif

#endif /* EXT4_EXTENT_H_ */
/**
* @}
*/
