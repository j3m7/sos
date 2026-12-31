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
 * @file  ext4.h
 * @brief Ext4 high level operations (file, directory, mountpoints...)
 */

#include <ext4_config.h>
#include <ext4_types.h>
#include <ext4_misc.h>
#include <ext4_errno.h>
#include <ext4_oflags.h>
#include <ext4_debug.h>

#include <ext4.h>
#include <ext4_trans.h>
#include <ext4_blockdev.h>
#include <ext4_fs.h>
#include <ext4_extent.h>
#include <ext4_dir.h>
#include <ext4_inode.h>
#include <ext4_super.h>
#include <ext4_block_group.h>
#include <ext4_dir_idx.h>
#include <ext4_xattr.h>
#include <ext4_journal.h>


#include <stdlib.h>
#include <string.h>

/**@brief   Mount point OS dependent lock*/
#define EXT4_MP_LOCK(_m)                                                       \
	do {                                                                   \
		if ((_m)->os_locks)                                            \
			(_m)->os_locks->lock();                                \
	} while (0)

/**@brief   Mount point OS dependent unlock*/
#define EXT4_MP_UNLOCK(_m)                                                     \
	do {                                                                   \
		if ((_m)->os_locks)                                            \
			(_m)->os_locks->unlock();                              \
	} while (0)

/**@brief   Mount point descriptor.*/
struct ext4_mountpoint {

	/**@brief   Mount done flag.*/
	bool mounted;

	/**@brief   Mount point name (@ref ext4_mount)*/
	char name[CONFIG_EXT4_MAX_MP_NAME + 1];

	/**@brief   OS dependent lock/unlock functions.*/
	const struct ext4_lock *os_locks;

	/**@brief   Ext4 filesystem internals.*/
	struct ext4_fs fs;

	/**@brief   JBD fs.*/
	struct jbd_fs jbd_fs;

	/**@brief   Journal.*/
	struct jbd_journal jbd_journal;

	/**@brief   Block cache.*/
	struct ext4_bcache bc;
};

/**@brief   Block devices descriptor.*/
struct ext4_block_devices {

	/**@brief   Block device name.*/
	char name[CONFIG_EXT4_MAX_BLOCKDEV_NAME + 1];

	/**@brief   Block device handle.*/
	struct ext4_blockdev *bd;
};

/**@brief   Block devices.*/
static struct ext4_block_devices s_bdevices[CONFIG_EXT4_BLOCKDEVS_COUNT];

/**@brief   Mountpoints.*/
static struct ext4_mountpoint s_mp[CONFIG_EXT4_MOUNTPOINTS_COUNT];

int ext4_device_register(struct ext4_blockdev *bd,
			 const char *dev_name)
{
	ext4_assert(bd && dev_name);

	if (strlen(dev_name) > CONFIG_EXT4_MAX_BLOCKDEV_NAME)
		return EINVAL;

	for (size_t i = 0; i < CONFIG_EXT4_BLOCKDEVS_COUNT; ++i) {
		if (!strcmp(s_bdevices[i].name, dev_name))
			return EEXIST;
	}

	for (size_t i = 0; i < CONFIG_EXT4_BLOCKDEVS_COUNT; ++i) {
		if (!s_bdevices[i].bd) {
			strcpy(s_bdevices[i].name, dev_name);
			s_bdevices[i].bd = bd;
			return EOK;
		}
	}

	return ENOSPC;
}

int ext4_device_unregister(const char *dev_name)
{
	ext4_assert(dev_name);

	for (size_t i = 0; i < CONFIG_EXT4_BLOCKDEVS_COUNT; ++i) {
		if (strcmp(s_bdevices[i].name, dev_name))
			continue;

		memset(&s_bdevices[i], 0, sizeof(s_bdevices[i]));
		return EOK;
	}

	return ENOENT;
}

int ext4_device_unregister_all(void)
{
	memset(s_bdevices, 0, sizeof(s_bdevices));

	return EOK;
}

/****************************************************************************/

static bool ext4_is_dots(const uint8_t *name, size_t name_size)
{
	if ((name_size == 1) && (name[0] == '.'))
		return true;

	if ((name_size == 2) && (name[0] == '.') && (name[1] == '.'))
		return true;

	return false;
}

/* Changed by SOS (lib/lwext4/SOS-CHANGES.md): from *pos, an entry's place in
 * the directory, and through at most `blocks` blocks; EAGAIN when there are
 * more, with *pos where to go on. */
static int ext4_has_children_from(bool *has_children,
				  struct ext4_inode_ref *enode, uint64_t *pos,
				  uint32_t blocks)
{
	struct ext4_sblock *sb = &enode->fs->sb;
	const uint32_t bs = ext4_sb_get_block_size(sb);
	uint64_t block = *pos / bs;

	/* Check if node is directory */
	if (!ext4_inode_is_type(sb, enode->inode, EXT4_INODE_MODE_DIRECTORY)) {
		*has_children = false;
		return EOK;
	}

	struct ext4_dir_iter it;
	int rc = ext4_dir_iterator_init(&it, enode, *pos);
	if (rc != EOK)
		return rc;

	/* Find a non-empty directory entry */
	bool found = false;
	while (it.curr != NULL) {
		if (it.curr_off / bs != block) {
			block = it.curr_off / bs;
			if (--blocks == 0) {
				*pos = it.curr_off;
				rc = ext4_dir_iterator_fini(&it);
				return rc != EOK ? rc : EAGAIN;
			}
		}
		if (ext4_dir_en_get_inode(it.curr) != 0) {
			uint16_t nsize;
			nsize = ext4_dir_en_get_name_len(sb, it.curr);
			if (!ext4_is_dots(it.curr->name, nsize)) {
				found = true;
				break;
			}
		}

		rc = ext4_dir_iterator_step(&it);
		if (rc != EOK) {
			ext4_dir_iterator_fini(&it);
			return rc;
		}
	}

	rc = ext4_dir_iterator_fini(&it);
	if (rc != EOK)
		return rc;

	*has_children = found;

	return EOK;
}

static int ext4_has_children(bool *has_children, struct ext4_inode_ref *enode)
{
	uint64_t pos = 0;
	return ext4_has_children_from(has_children, enode, &pos, UINT32_MAX);
}

/* Changed by SOS (lib/lwext4/SOS-CHANGES.md): creates and new names refused
 * (ENOSPC) before a call changes anything when the card is nearly full.
 * Running out halfway would abort a transaction that has changed blocks, and
 * the card would refuse writes until the next mount: a full card is ordinary,
 * an error isn't. Checked once per call, for all the names it adds. Per name:
 * a new directory's blocks (an index root and a leaf), the parent's growth, an
 * index split, and extent nodes for each new block down a deep tree. */
#define EXT4_ROOM_BLOCKS_PER_NAME 16
static int ext4_room_to_add(struct ext4_fs *fs, uint32_t inodes,
			    uint32_t names)
{
	if (ext4_get32(&fs->sb, free_inodes_count) < inodes)
		return ENOSPC;
	if (ext4_sb_get_free_blocks_cnt(&fs->sb) <
	    (uint64_t)EXT4_ROOM_BLOCKS_PER_NAME * names)
		return ENOSPC;
	return EOK;
}

/* Changed by SOS (lib/lwext4/SOS-CHANGES.md): whether `dir` can count another
 * subdirectory: EMLINK when that would reach EXT4_LINK_MAX, where
 * ext4_fs_inode_links_count_inc() sets the volume's dir_nlink feature, which
 * SOS's volumes don't have. A count of 1 is that feature's "too many". */
static int ext4_room_for_subdir(struct ext4_inode_ref *dir)
{
	uint32_t links = ext4_inode_get_links_cnt(dir->inode);
	return links == 1 || links + 1 >= EXT4_LINK_MAX ? EMLINK : EOK;
}

/* Changed by SOS: the path's components from here on (a create makes each
 * one that is missing). */
static uint32_t ext4_path_parts(const char *path)
{
	uint32_t n = 0;
	bool in = false;
	for (; *path; path++) {
		if (*path == '/')
			in = false;
		else if (!in) {
			in = true;
			n++;
		}
	}
	return n;
}

/* Changed by SOS (lib/lwext4/SOS-CHANGES.md): a directory whose entries
 * change gets the hook's time as its modification and change time, in the
 * same transaction (upstream left it as a TODO, having no clock). */
static void ext4_dir_stamp(struct ext4_inode_ref *dir)
{
	if (!ext4_time_hook)
		return;
	struct ext4_time now = ext4_time_hook();
	struct ext4_sblock *sb = &dir->fs->sb;
	ext4_inode_set_modif_time(sb, dir->inode, now);
	ext4_inode_set_change_inode_time(sb, dir->inode, now);
	dir->dirty = true;
}

static int ext4_link(struct ext4_mountpoint *mp, struct ext4_inode_ref *parent,
		     struct ext4_inode_ref *ch, const char *n,
		     uint32_t len, bool rename)
{
	/* Check maximum name length */
	if (len > EXT4_DIRECTORY_FILENAME_LEN)
		return EINVAL;

	/* Add entry to parent directory */
	int r = ext4_dir_add_entry(parent, n, len, ch);
	if (r != EOK)
		return r;
	ext4_dir_stamp(parent);	/* Changed by SOS */

	/* Fill new dir -> add '.' and '..' entries.
	 * Also newly allocated inode should have 0 link count.
	 */

	bool is_dir = ext4_inode_is_type(&mp->fs.sb, ch->inode,
			       EXT4_INODE_MODE_DIRECTORY);
	if (is_dir && !rename) {

#if CONFIG_DIR_INDEX_ENABLE
		/* Initialize directory index if supported */
		if (ext4_sb_feature_com(&mp->fs.sb, EXT4_FCOM_DIR_INDEX)) {
			r = ext4_dir_dx_init(ch, parent);
			if (r != EOK)
				return r;

			ext4_inode_set_flag(ch->inode, EXT4_INODE_FLAG_INDEX);
			ch->dirty = true;
		} else
#endif
		{
			r = ext4_dir_add_entry(ch, ".", strlen("."), ch);
			if (r != EOK) {
				ext4_dir_remove_entry(parent, n, strlen(n));
				return r;
			}

			r = ext4_dir_add_entry(ch, "..", strlen(".."), parent);
			if (r != EOK) {
				ext4_dir_remove_entry(parent, n, strlen(n));
				ext4_dir_remove_entry(ch, ".", strlen("."));
				return r;
			}
		}

		/*New empty directory. Two links (. and ..) */
		ext4_inode_set_links_cnt(ch->inode, 2);
		ext4_fs_inode_links_count_inc(parent);
		ch->dirty = true;
		parent->dirty = true;
		return r;
	}
	/*
	 * In case we want to rename a directory,
	 * we reset the original '..' pointer.
	 */
	if (is_dir) {
		bool idx;
		idx = ext4_inode_has_flag(ch->inode, EXT4_INODE_FLAG_INDEX);
		struct ext4_dir_search_result res;
		if (!idx) {
			r = ext4_dir_find_entry(&res, ch, "..", strlen(".."));
			if (r != EOK)
				return EIO;

			ext4_dir_en_set_inode(res.dentry, parent->index);
			ext4_dir_set_csum(ch, (void *)res.block.data);
			ext4_trans_set_block_dirty(res.block.buf);
			r = ext4_dir_destroy_result(ch, &res);
			if (r != EOK)
				return r;

		} else {
#if CONFIG_DIR_INDEX_ENABLE
			r = ext4_dir_dx_reset_parent_inode(ch, parent->index);
			if (r != EOK)
				return r;

#endif
		}

		ext4_fs_inode_links_count_inc(parent);
		parent->dirty = true;
	}
	if (!rename) {
		ext4_fs_inode_links_count_inc(ch);
		ch->dirty = true;
	}

	return r;
}

static int ext4_unlink(struct ext4_mountpoint *mp,
		       struct ext4_inode_ref *parent,
		       struct ext4_inode_ref *child, const char *name,
		       uint32_t name_len)
{
	bool has_children;
	int rc = ext4_has_children(&has_children, child);
	if (rc != EOK)
		return rc;

	/* Cannot unlink non-empty node */
	if (has_children)
		return ENOTEMPTY;

	/* Remove entry from parent directory */
	rc = ext4_dir_remove_entry(parent, name, name_len);
	if (rc != EOK)
		return rc;
	ext4_dir_stamp(parent);	/* Changed by SOS */

	bool is_dir = ext4_inode_is_type(&mp->fs.sb, child->inode,
					 EXT4_INODE_MODE_DIRECTORY);

	/* If directory - handle links from parent */
	if (is_dir) {
		ext4_fs_inode_links_count_dec(parent);
		parent->dirty = true;
	}

	/*
	 * TODO: Update timestamps of the parent
	 * (when we have wall-clock time).
	 *
	 * ext4_inode_set_change_inode_time(parent->inode, (uint32_t) now);
	 * ext4_inode_set_modification_time(parent->inode, (uint32_t) now);
	 * parent->dirty = true;
	 */

	/*
	 * TODO: Update timestamp for inode.
	 *
	 * ext4_inode_set_change_inode_time(child->inode,
	 *     (uint32_t) now);
	 */
	if (ext4_inode_get_links_cnt(child->inode)) {
		ext4_fs_inode_links_count_dec(child);
		child->dirty = true;
	}

	return EOK;
}

/****************************************************************************/

int ext4_mount(const char *dev_name, const char *mount_point,
	       bool read_only)
{
	int r;
	uint32_t bsize;
	struct ext4_bcache *bc;
	struct ext4_blockdev *bd = 0;
	struct ext4_mountpoint *mp = 0;

	ext4_assert(mount_point && dev_name);

	size_t mp_len = strlen(mount_point);

	if (mp_len > CONFIG_EXT4_MAX_MP_NAME)
		return EINVAL;

	if (mount_point[mp_len - 1] != '/')
		return ENOTSUP;

	for (size_t i = 0; i < CONFIG_EXT4_BLOCKDEVS_COUNT; ++i) {
		if (!strcmp(dev_name, s_bdevices[i].name)) {
			bd = s_bdevices[i].bd;
			break;
		}
	}

	if (!bd)
		return ENODEV;

	for (size_t i = 0; i < CONFIG_EXT4_MOUNTPOINTS_COUNT; ++i) {
		if (!s_mp[i].mounted) {
			strcpy(s_mp[i].name, mount_point);
			mp = &s_mp[i];
			break;
		}

		if (!strcmp(s_mp[i].name, mount_point))
			return EOK;
	}

	if (!mp)
		return ENOMEM;

	r = ext4_block_init(bd);
	if (r != EOK)
		return r;

	r = ext4_fs_init(&mp->fs, bd, read_only);
	if (r != EOK) {
		ext4_block_fini(bd);
		return r;
	}

	bsize = ext4_sb_get_block_size(&mp->fs.sb);
	r = ext4_block_set_lb_size(bd, bsize);
	if (r != EOK) {
		ext4_fs_fini(&mp->fs);
		ext4_block_fini(bd);
		return r;
	}
	bc = &mp->bc;

	r = ext4_bcache_init_dynamic(bc, CONFIG_BLOCK_DEV_CACHE_SIZE, bsize);
	if (r != EOK) {
		ext4_block_fini(bd);
		return r;
	}

	if (bsize != bc->itemsize)
		return ENOTSUP;

	/* Changed by SOS (lib/lwext4/SOS-CHANGES.md): another volume, maybe. */
	ext4_dir_idx_forget();

	/*Bind block cache to block device*/
	r = ext4_block_bind_bcache(bd, bc);
	if (r != EOK) {
		ext4_bcache_cleanup(bc);
		ext4_block_fini(bd);
		ext4_bcache_fini_dynamic(bc);
		return r;
	}

	bd->fs = &mp->fs;
	mp->mounted = 1;
	return r;
}


int ext4_umount(const char *mount_point)
{
	int i;
	int r;
	struct ext4_mountpoint *mp = 0;

	/* Changed by SOS (lib/lwext4/SOS-CHANGES.md): a mounted one. The slot of
	 * a volume let go keeps its name, and its superblock isn't written. */
	for (i = 0; i < CONFIG_EXT4_MOUNTPOINTS_COUNT; ++i) {
		if (s_mp[i].mounted && !strcmp(s_mp[i].name, mount_point)) {
			mp = &s_mp[i];
			break;
		}
	}

	if (!mp)
		return ENODEV;

	/* Changed by SOS (lib/lwext4/SOS-CHANGES.md): a device that refuses
	 * writes can't take the superblock or the cache's blocks; the
	 * unmount would fail halfway and leave the mount registered. It is
	 * let go without writing, and says so. */
	if (mp->fs.bdev && mp->fs.bdev->write_error) {
		r = ext4_umount_drop(mount_point);
		return r == EOK ? EROFS : r;
	}

	/* Changed by SOS (lib/lwext4/SOS-CHANGES.md): the same when the card
	 * fails the superblock's write now. A mount left registered would be
	 * taken for the next one, of another card too. */
	r = ext4_fs_fini(&mp->fs);
	if (r != EOK) {
		ext4_umount_drop(mount_point);
		return r;
	}

	mp->mounted = 0;

	ext4_bcache_cleanup(mp->fs.bdev->bc);
	ext4_bcache_fini_dynamic(mp->fs.bdev->bc);

	r = ext4_block_fini(mp->fs.bdev);
	mp->fs.bdev->fs = NULL;
	return r;
}

/* Changed by SOS (lib/lwext4/SOS-CHANGES.md): see ext4.h. */
int ext4_umount_drop(const char *mount_point)
{
	struct ext4_mountpoint *mp = 0;
	for (int i = 0; i < CONFIG_EXT4_MOUNTPOINTS_COUNT; ++i) {
		if (s_mp[i].mounted && !strcmp(s_mp[i].name, mount_point)) {
			mp = &s_mp[i];
			break;
		}
	}
	/* A mount that failed left its name in an unmounted slot, and maybe
	 * no cache: nothing to let go. */
	if (!mp || !mp->fs.bdev || !mp->fs.bdev->bc)
		return ENODEV;

	struct ext4_bcache *bc = mp->fs.bdev->bc;
#if CONFIG_JOURNALING_ENABLE
	/* The mount's own journal: a failed stop has already let go of
	 * fs.jbd_journal, and left its transactions behind. */
	if (ext4_sb_feature_com(&mp->fs.sb, EXT4_FCOM_HAS_JOURNAL))
		jbd_journal_drop(&mp->jbd_journal, mp->fs.curr_trans);
	mp->fs.curr_trans = NULL;
	mp->fs.group_open = false;	/* Changed by SOS: no group either */
	mp->fs.trans_hold = false;
	mp->fs.jbd_journal = NULL;
	mp->fs.jbd_fs = NULL;
#endif
	/* Every buffer goes, written or not: their write callbacks never run. */
	ext4_bcache_drop_all(bc);
	mp->mounted = 0;
	ext4_bcache_fini_dynamic(bc);
	int r = ext4_block_fini(mp->fs.bdev);
	mp->fs.bdev->fs = NULL;
	return r;
}

static struct ext4_mountpoint *ext4_get_mount(const char *path)
{
	for (size_t i = 0; i < CONFIG_EXT4_MOUNTPOINTS_COUNT; ++i) {

		if (!s_mp[i].mounted)
			continue;

		if (!strncmp(s_mp[i].name, path, strlen(s_mp[i].name)))
			return &s_mp[i];
	}

	return NULL;
}

__unused
static int __ext4_journal_start(const char *mount_point)
{
	int r = EOK;
	struct ext4_mountpoint *mp = ext4_get_mount(mount_point);

	if (!mp)
		return ENOENT;

	if (mp->fs.read_only)
		return EOK;

	if (ext4_sb_feature_com(&mp->fs.sb,
				EXT4_FCOM_HAS_JOURNAL)) {
		r = jbd_get_fs(&mp->fs, &mp->jbd_fs);
		if (r != EOK)
			goto Finish;

		r = jbd_journal_start(&mp->jbd_fs, &mp->jbd_journal);
		if (r != EOK) {
			mp->jbd_fs.dirty = false;
			jbd_put_fs(&mp->jbd_fs);
			goto Finish;
		}
		mp->fs.jbd_fs = &mp->jbd_fs;
		mp->fs.jbd_journal = &mp->jbd_journal;
	}
	/* Added by SOS (lib/lwext4/SOS-CHANGES.md): after a replay, which can
	 * write a descriptor. */
	ext4_fs_learn_layout(&mp->fs);
Finish:
	return r;
}

__unused
static int __ext4_journal_stop(const char *mount_point)
{
	int r = EOK;
	struct ext4_mountpoint *mp = ext4_get_mount(mount_point);

	if (!mp)
		return ENOENT;

	if (mp->fs.read_only)
		return EOK;

	if (ext4_sb_feature_com(&mp->fs.sb,
				EXT4_FCOM_HAS_JOURNAL)) {
		r = jbd_journal_stop(&mp->jbd_journal);
		if (r != EOK) {
			mp->jbd_fs.dirty = false;
			jbd_put_fs(&mp->jbd_fs);
			mp->fs.jbd_journal = NULL;
			mp->fs.jbd_fs = NULL;
			goto Finish;
		}

		r = jbd_put_fs(&mp->jbd_fs);
		if (r != EOK) {
			mp->fs.jbd_journal = NULL;
			mp->fs.jbd_fs = NULL;
			goto Finish;
		}

		mp->fs.jbd_journal = NULL;
		mp->fs.jbd_fs = NULL;
	}
Finish:
	return r;
}

__unused
static int __ext4_recover(const char *mount_point)
{
	struct ext4_mountpoint *mp = ext4_get_mount(mount_point);
	int r = ENOTSUP;

	if (!mp)
		return ENOENT;

	EXT4_MP_LOCK(mp);
	if (ext4_sb_feature_com(&mp->fs.sb, EXT4_FCOM_HAS_JOURNAL)) {
		struct jbd_fs *jbd_fs = ext4_calloc(1, sizeof(struct jbd_fs));
		if (!jbd_fs) {
			 r = ENOMEM;
			 goto Finish;
		}

		r = jbd_get_fs(&mp->fs, jbd_fs);
		if (r != EOK) {
			ext4_free(jbd_fs);
			goto Finish;
		}

		/* Changed by SOS (lib/lwext4/SOS-CHANGES.md): the journal's
		 * superblock not written is an error too: it still names the
		 * log just replayed. */
		r = jbd_recover(jbd_fs);
		int put = jbd_put_fs(jbd_fs);
		if (r == EOK)
			r = put;
		ext4_free(jbd_fs);
	}
	if (r == EOK && !mp->fs.read_only) {
		uint32_t bgid;
		uint64_t free_blocks_count = 0;
		uint32_t free_inodes_count = 0;
		struct ext4_block_group_ref bg_ref;

		/* Update superblock's stats */
		for (bgid = 0;bgid < ext4_block_group_cnt(&mp->fs.sb);bgid++) {
			r = ext4_fs_get_block_group_ref(&mp->fs, bgid, &bg_ref);
			if (r != EOK)
				goto Finish;

			free_blocks_count +=
				ext4_bg_get_free_blocks_count(bg_ref.block_group,
						&mp->fs.sb);
			free_inodes_count +=
				ext4_bg_get_free_inodes_count(bg_ref.block_group,
						&mp->fs.sb);

			ext4_fs_put_block_group_ref(&bg_ref);
		}
		ext4_sb_set_free_blocks_cnt(&mp->fs.sb, free_blocks_count);
		ext4_set32(&mp->fs.sb, free_inodes_count, free_inodes_count);
		/* We don't need to save the superblock stats immediately. */
	}

Finish:
	EXT4_MP_UNLOCK(mp);
	return r;
}

/* Changed by SOS (lib/lwext4/SOS-CHANGES.md): see ext4.h. */
int (*ext4_trans_start_hook)(void);
int (*ext4_trans_group_hook)(void);
bool (*ext4_write_room_hook)(bool first, uint32_t tree);

/* Changed by SOS (lib/lwext4/SOS-CHANGES.md): may ext4_fwrite() go on to block
 * iblock? Asked before anything is changed for it. *ends: not in this
 * transaction. ENOSPC: the card hasn't the blocks its extent tree may take as
 * well; a tree that found that out half way would be left part done. EPERM: a
 * hole of a file without extents, which nothing here can fill. A block that is
 * there already takes none. *tree: how many blocks the tree may take. With
 * none, an ENOSPC that comes after this changed nothing. With some it means the
 * count of free blocks is wrong and the tree may be part done: abort. */
static int ext4_write_room(struct ext4_inode_ref *ref, ext4_lblk_t iblock,
			   uint32_t file_blocks, bool first, bool *ends,
			   uint32_t *tree)
{
	uint64_t most = 1;
	int r = EOK;
	*tree = 0;
	*ends = false;
	if (iblock < file_blocks) {
		ext4_fsblk_t there;
		r = ext4_fs_get_inode_dblk_idx(ref, iblock, &there, true);
		if (r != EOK || there)
			return r;
		if (!ext4_inode_has_flag(ref->inode, EXT4_INODE_FLAG_EXTENTS))
			r = EPERM;
	}
	if (r == EOK)
		r = ext4_extent_new_blocks(ref, iblock, tree);
	/* A block in the middle of an unwritten extent puts in two. */
	if (r == EOK && *tree)
		most += iblock < file_blocks ? 2 * *tree : *tree;
	if (r == EOK && *tree && ext4_sb_get_free_blocks_cnt(&ref->fs->sb) < most)
		r = ENOSPC;
	if (r == EOK && ext4_write_room_hook &&
	    !ext4_write_room_hook(first, *tree))
		r = ENOMEM;
	if ((r == ENOMEM || r == EPERM) && !first) {
		*ends = true;
		r = EOK;
	}
	return r;
}

__unused
static int __ext4_trans_start(struct ext4_mountpoint *mp)
{
	int r = EOK;

	/* Changed by SOS (lib/lwext4/SOS-CHANGES.md): a call that doesn't
	 * join commits the group left open before it starts its own
	 * transaction. A commit that fails leaves its changes in the cache,
	 * unjournalled, as in __ext4_trans_stop(). */
	if (mp->fs.jbd_journal && mp->fs.curr_trans && mp->fs.group_open &&
	    !mp->fs.trans_hold) {
		struct jbd_trans *held = mp->fs.curr_trans;
		if (ext4_trans_group_hook &&
		    (r = ext4_trans_group_hook()) != EOK)
			return r;
		mp->fs.group_open = false;
		mp->fs.curr_trans = NULL;
		r = jbd_journal_commit_trans(mp->fs.jbd_journal, held);
		if (r != EOK) {
			mp->fs.bdev->write_error = EROFS;
			return r;
		}
	}
	if (mp->fs.jbd_journal && !mp->fs.curr_trans) {
		struct jbd_journal *journal = mp->fs.jbd_journal;
		struct jbd_trans *trans;
		if (ext4_trans_start_hook &&
		    (r = ext4_trans_start_hook()) != EOK)
			goto Finish;
		trans = jbd_journal_new_trans(journal);
		if (!trans) {
			r = ENOMEM;
			goto Finish;
		}
		mp->fs.curr_trans = trans;
		mp->fs.trans_changed = false;	/* Changed by SOS */
	}
Finish:
	return r;
}

__unused
static int __ext4_trans_stop(struct ext4_mountpoint *mp)
{
	int r = EOK;

	/* Changed by SOS (lib/lwext4/SOS-CHANGES.md): a joining call leaves
	 * the transaction open. */
	if (mp->fs.jbd_journal && mp->fs.curr_trans && mp->fs.trans_hold) {
		mp->fs.group_open = true;
		return EOK;
	}
	if (mp->fs.jbd_journal && mp->fs.curr_trans) {
		struct jbd_journal *journal = mp->fs.jbd_journal;
		struct jbd_trans *trans = mp->fs.curr_trans;
		mp->fs.group_open = false;
		r = jbd_journal_commit_trans(journal, trans);
		mp->fs.curr_trans = NULL;
		/* Changed by SOS (lib/lwext4/SOS-CHANGES.md): a commit that
		 * fails leaves its changes in the cache, unjournalled. */
		if (r != EOK)
			mp->fs.bdev->write_error = EROFS;
	}
	return r;
}

__unused
static void __ext4_trans_abort(struct ext4_mountpoint *mp)
{
	/* Changed by SOS (lib/lwext4/SOS-CHANGES.md): a joining call that
	 * changed nothing (a refusal) leaves the group as it was. One that
	 * changed a block takes the group with it, below. */
	if (mp->fs.jbd_journal && mp->fs.curr_trans && mp->fs.trans_hold &&
	    mp->fs.group_open && !mp->fs.call_changed)
		return;
	if (mp->fs.jbd_journal && mp->fs.curr_trans) {
		struct jbd_journal *journal = mp->fs.jbd_journal;
		struct jbd_trans *trans = mp->fs.curr_trans;
		mp->fs.group_open = false;
		/* Changed by SOS (lib/lwext4/SOS-CHANGES.md): the abort rolls
		 * back only blocks an older transaction holds, so a change it
		 * leaves in the cache must not be written (decision 32). An
		 * abort before any change (a refusal) leaves the card
		 * writable. Set before the abort's own work. */
		if (mp->fs.trans_changed)
			mp->fs.bdev->write_error = EROFS;
		jbd_journal_free_trans(journal, trans, true);
		mp->fs.curr_trans = NULL;
	}
}

/* Changed by SOS (lib/lwext4/SOS-CHANGES.md): see ext4.h. */
void ext4_trans_hold(const char *mount_point, bool on)
{
	struct ext4_mountpoint *mp = ext4_get_mount(mount_point);
	if (!mp)
		return;
	mp->fs.trans_hold = on;
	if (on)
		mp->fs.call_changed = false;
}

int ext4_trans_group_blocks(const char *mount_point)
{
	struct ext4_mountpoint *mp = ext4_get_mount(mount_point);
	if (!mp || !mp->fs.jbd_journal || !mp->fs.curr_trans ||
	    !mp->fs.group_open)
		return -1;
	return mp->fs.curr_trans->data_cnt;
}

size_t ext4_cache_trim(const char *mount_point, bool write_home)
{
	struct ext4_mountpoint *mp = ext4_get_mount(mount_point);
	if (!mp || !mp->mounted || !mp->fs.bdev)
		return 0;
	return ext4_bcache_trim(mp->fs.bdev->bc, write_home);
}

void ext4_cache_drain(const char *mount_point)
{
	struct ext4_mountpoint *mp = ext4_get_mount(mount_point);
	if (mp && mp->mounted && mp->fs.bdev && mp->fs.bdev->write_error &&
	    !mp->fs.bdev->drained)
		ext4_block_drain(mp->fs.bdev);
}

void ext4_trans_group_abort(const char *mount_point)
{
	struct ext4_mountpoint *mp = ext4_get_mount(mount_point);
	if (!mp)
		return;
	mp->fs.trans_hold = false;
	if (mp->fs.jbd_journal && mp->fs.curr_trans && mp->fs.group_open)
		__ext4_trans_abort(mp);
}

int ext4_trans_group_commit(const char *mount_point)
{
	struct ext4_mountpoint *mp = ext4_get_mount(mount_point);
	int r = EOK;
	if (!mp)
		return ENOENT;
	mp->fs.trans_hold = false;
	if (mp->fs.jbd_journal && mp->fs.curr_trans && mp->fs.group_open)
		r = __ext4_trans_stop(mp);
	return r;
}

int ext4_journal_start(const char *mount_point __unused)
{
	int r = EOK;
#if CONFIG_JOURNALING_ENABLE
	r = __ext4_journal_start(mount_point);
#endif
	return r;
}

int ext4_journal_stop(const char *mount_point __unused)
{
	int r = EOK;
#if CONFIG_JOURNALING_ENABLE
	r = __ext4_journal_stop(mount_point);
#endif
	return r;
}

int ext4_recover(const char *mount_point __unused)
{
	int r = EOK;
#if CONFIG_JOURNALING_ENABLE
	r = __ext4_recover(mount_point);
#endif
	return r;
}

static int ext4_trans_start(struct ext4_mountpoint *mp __unused)
{
	int r = EOK;
#if CONFIG_JOURNALING_ENABLE
	r = __ext4_trans_start(mp);
#endif
	return r;
}

static int ext4_trans_stop(struct ext4_mountpoint *mp __unused)
{
	int r = EOK;
#if CONFIG_JOURNALING_ENABLE
	r = __ext4_trans_stop(mp);
#endif
	return r;
}

static void ext4_trans_abort(struct ext4_mountpoint *mp __unused)
{
#if CONFIG_JOURNALING_ENABLE
	/* Changed by SOS (lib/lwext4/SOS-CHANGES.md): a call that doesn't
	 * join and whose start was refused (ext4_trans_group_hook) has no
	 * transaction: the one open is the group, which stays. */
	if (mp->fs.group_open && !mp->fs.trans_hold)
		return;
	__ext4_trans_abort(mp);
#endif
}


int ext4_mount_point_stats(const char *mount_point,
			   struct ext4_mount_stats *stats)
{
	struct ext4_mountpoint *mp = ext4_get_mount(mount_point);

	if (!mp)
		return ENOENT;

	EXT4_MP_LOCK(mp);
	stats->inodes_count = ext4_get32(&mp->fs.sb, inodes_count);
	stats->free_inodes_count = ext4_get32(&mp->fs.sb, free_inodes_count);
	stats->blocks_count = ext4_sb_get_blocks_cnt(&mp->fs.sb);
	stats->free_blocks_count = ext4_sb_get_free_blocks_cnt(&mp->fs.sb);
	stats->block_size = ext4_sb_get_block_size(&mp->fs.sb);

	stats->block_group_count = ext4_block_group_cnt(&mp->fs.sb);
	stats->blocks_per_group = ext4_get32(&mp->fs.sb, blocks_per_group);
	stats->inodes_per_group = ext4_get32(&mp->fs.sb, inodes_per_group);

	memcpy(stats->volume_name, mp->fs.sb.volume_name, 16);
	EXT4_MP_UNLOCK(mp);

	return EOK;
}

int ext4_mount_setup_locks(const char *mount_point,
			   const struct ext4_lock *locks)
{
	uint32_t i;
	struct ext4_mountpoint *mp = 0;

	for (i = 0; i < CONFIG_EXT4_MOUNTPOINTS_COUNT; ++i) {
		if (!strcmp(s_mp[i].name, mount_point)) {
			mp = &s_mp[i];
			break;
		}
	}
	if (!mp)
		return ENOENT;

	mp->os_locks = locks;
	return EOK;
}

/********************************FILE OPERATIONS*****************************/

static int ext4_path_check(const char *path, bool *is_goal)
{
	int i;

	/* Changed by SOS (lib/lwext4/SOS-CHANGES.md): <=, so that a name of
	 * EXT4_DIRECTORY_FILENAME_LEN bytes, the longest ext4 holds, is read
	 * to its end (upstream's < returned 0 for it: no name at all). */
	for (i = 0; i <= EXT4_DIRECTORY_FILENAME_LEN; ++i) {

		if (path[i] == '/') {
			*is_goal = false;
			return i;
		}

		if (path[i] == 0) {
			*is_goal = true;
			return i;
		}
	}

	return 0;
}

static bool ext4_parse_flags(const char *flags, uint32_t *file_flags)
{
	if (!flags)
		return false;

	if (!strcmp(flags, "r") || !strcmp(flags, "rb")) {
		*file_flags = O_RDONLY;
		return true;
	}

	if (!strcmp(flags, "w") || !strcmp(flags, "wb")) {
		*file_flags = O_WRONLY | O_CREAT | O_TRUNC;
		return true;
	}

	if (!strcmp(flags, "a") || !strcmp(flags, "ab")) {
		*file_flags = O_WRONLY | O_CREAT | O_APPEND;
		return true;
	}

	if (!strcmp(flags, "r+") || !strcmp(flags, "rb+") ||
	    !strcmp(flags, "r+b")) {
		*file_flags = O_RDWR;
		return true;
	}

	if (!strcmp(flags, "w+") || !strcmp(flags, "wb+") ||
	    !strcmp(flags, "w+b")) {
		*file_flags = O_RDWR | O_CREAT | O_TRUNC;
		return true;
	}

	if (!strcmp(flags, "a+") || !strcmp(flags, "ab+") ||
	    !strcmp(flags, "a+b")) {
		*file_flags = O_RDWR | O_CREAT | O_APPEND;
		return true;
	}

	return false;
}

static int ext4_trunc_inode(struct ext4_mountpoint *mp,
			    uint32_t index, uint64_t new_size)
{
	int r = EOK;
	struct ext4_fs *const fs = &mp->fs;
	struct ext4_inode_ref inode_ref;
	uint64_t inode_size;
	/* Changed by SOS (lib/lwext4/SOS-CHANGES.md): a group left open by
	 * earlier calls isn't this caller's transaction unless the caller
	 * holds it. Without the hold the truncation starts its own, which
	 * commits the group first. */
	bool has_trans = mp->fs.jbd_journal && mp->fs.curr_trans &&
			 (!mp->fs.group_open || mp->fs.trans_hold);
	r = ext4_fs_get_inode_ref(fs, index, &inode_ref);
	if (r != EOK)
		return r;

	/* Changed by SOS (lib/lwext4/SOS-CHANGES.md): from the last block, also
	 * past the size; and what one transaction may cut, by the block groups
	 * the blocks lie in too. */
	uint64_t step_to = new_size;
	r = ext4_fs_cut_from(&inode_ref, &inode_size);
	if (r == EOK)
		r = ext4_fs_truncate_step(&inode_ref, new_size, &step_to);
	/* A directory's removal is one transaction, as it was: its caller has
	 * unlinked it already. ext4_dir_cut() shortens a long one before. */
	if (ext4_inode_is_type(&fs->sb, inode_ref.inode,
			       EXT4_INODE_MODE_DIRECTORY) &&
	    inode_size <= new_size + CONFIG_MAX_TRUNCATE_SIZE)
		step_to = new_size;
	ext4_fs_put_inode_ref(&inode_ref);
	if (r != EOK)
		return r;

	/*
	 * A truncate that fits into a single step stays in the caller's
	 * transaction, so that e.g. unlinking a file or directory and
	 * releasing its blocks and inode are committed atomically. Only
	 * truncates larger than a step (ext4_fs_truncate_step()) are split into
	 * several transactions.
	 */
	if (has_trans && step_to <= new_size) {
		if (inode_size <= new_size)
			return EOK;

		r = ext4_fs_get_inode_ref(fs, index, &inode_ref);
		if (r != EOK)
			return r;

		r = ext4_fs_truncate_inode(&inode_ref, new_size);
		if (r != EOK) {
			ext4_fs_put_inode_ref(&inode_ref);
			return r;
		}
		return ext4_fs_put_inode_ref(&inode_ref);
	}

	/* Changed by SOS (lib/lwext4/SOS-CHANGES.md): here and below, a
	 * commit's error is returned. A commit that fails drops the
	 * transaction's changes, and the callers went on as if they held. */
	if (has_trans) {
		r = ext4_trans_stop(mp);
		if (r != EOK)
			goto Finish;
	}

	bool stepped = false;	/* Changed by SOS: a step was taken */
	while (inode_size > new_size) {

		/* Changed by SOS (lib/lwext4/SOS-CHANGES.md): each step starts
		 * at the last mapped block, so that a size far past the blocks
		 * (a damaged inode, or a sparse file) isn't stepped through a
		 * transaction per CONFIG_MAX_TRUNCATE_SIZE of holes. */
		uint64_t mapped;
		r = ext4_fs_get_inode_ref(fs, index, &inode_ref);
		if (r != EOK)
			goto Finish;
		r = ext4_fs_mapped_end(&inode_ref, &mapped);
		if (r == EOK)
			r = ext4_fs_truncate_step(&inode_ref, new_size,
						  &step_to);
		ext4_fs_put_inode_ref(&inode_ref);
		if (r != EOK)
			goto Finish;
		mapped *= ext4_sb_get_block_size(&fs->sb);
		if (stepped && mapped > inode_size) {
			/* Blocks still mapped past the size the last step set:
			 * the step didn't free them, so the inode is damaged. */
			r = EIO;
			goto Finish;
		}
		stepped = true;
		if (step_to <= new_size)
			break;		/* the last step below does the rest */
		inode_size = step_to;

		/* Changed by SOS (lib/lwext4/SOS-CHANGES.md) */
		r = ext4_trans_start(mp);
		if (r != EOK)
			goto Finish;
		r = ext4_fs_get_inode_ref(fs, index, &inode_ref);
		if (r != EOK) {
			ext4_trans_abort(mp);
			break;
		}
		r = ext4_fs_truncate_inode(&inode_ref, inode_size);
		if (r != EOK)
			ext4_fs_put_inode_ref(&inode_ref);
		else
			r = ext4_fs_put_inode_ref(&inode_ref);

		if (r != EOK) {
			ext4_trans_abort(mp);
			goto Finish;
		}
		r = ext4_trans_stop(mp);
		if (r != EOK)
			goto Finish;

		/* Changed by SOS (lib/lwext4/SOS-CHANGES.md): each step's
		 * blocks are written now, so that the journal lets go of their
		 * records and the memory a long truncation holds stays that of
		 * one step (docs/design/ext4.md §9.1). */
		r = ext4_block_cache_flush(fs->bdev);
		if (r != EOK)
			goto Finish;
	}

	if (inode_size > new_size) {

		inode_size = new_size;

		/* Changed by SOS (lib/lwext4/SOS-CHANGES.md) */
		r = ext4_trans_start(mp);
		if (r != EOK)
			goto Finish;
		r = ext4_fs_get_inode_ref(fs, index, &inode_ref);
		if (r != EOK) {
			ext4_trans_abort(mp);
			goto Finish;
		}
		r = ext4_fs_truncate_inode(&inode_ref, inode_size);
		if (r != EOK)
			ext4_fs_put_inode_ref(&inode_ref);
		else
			r = ext4_fs_put_inode_ref(&inode_ref);

		if (r != EOK)
			ext4_trans_abort(mp);
		else
			r = ext4_trans_stop(mp);

	}

Finish:

	/* Changed by SOS (lib/lwext4/SOS-CHANGES.md): the caller's
	 * transaction that doesn't start again is the call's error. */
	if (has_trans) {
		int r2 = ext4_trans_start(mp);
		if (r == EOK)
			r = r2;
	}

	return r;
}

static int ext4_trunc_dir(struct ext4_mountpoint *mp,
			  struct ext4_inode_ref *parent,
			  struct ext4_inode_ref *dir)
{
	int r = EOK;
	bool is_dir = ext4_inode_is_type(&mp->fs.sb, dir->inode,
			EXT4_INODE_MODE_DIRECTORY);
	uint32_t block_size = ext4_sb_get_block_size(&mp->fs.sb);
	if (!is_dir)
		return EINVAL;

#if CONFIG_DIR_INDEX_ENABLE
	/* Initialize directory index if supported */
	if (ext4_sb_feature_com(&mp->fs.sb, EXT4_FCOM_DIR_INDEX)) {
		r = ext4_dir_dx_init(dir, parent);
		if (r != EOK)
			return r;

		r = ext4_trunc_inode(mp, dir->index,
				     EXT4_DIR_DX_INIT_BCNT * block_size);
		if (r != EOK)
			return r;
	} else
#endif
	{
		r = ext4_trunc_inode(mp, dir->index, block_size);
		if (r != EOK)
			return r;
	}

	return ext4_fs_truncate_inode(dir, 0);
}

/* Changed by SOS (lib/lwext4/SOS-CHANGES.md): where a walk of `*path` begins:
 * at the root, or with `from` at the directory the caller found, for the last
 * name alone. `*path` and `*off` go to the first name to look up. A start that
 * isn't a directory in use, or a rest of more than one name, is EIO: the
 * caller and the volume disagree. */
static int ext4_walk_begin(struct ext4_mountpoint *mp, const char **path,
			   uint32_t *off, const struct ext4_walk_from *from,
			   struct ext4_inode_ref *ref)
{
	bool is_goal = false;
	int r;

	*off = from ? from->name : strlen(mp->name);
	*path += *off;
	if (!from)
		return ext4_fs_get_inode_ref(&mp->fs, EXT4_INODE_ROOT_INDEX, ref);

	if (!ext4_path_check(*path, &is_goal) || !is_goal)
		return EIO;
	r = ext4_fs_get_inode_ref(&mp->fs, from->dir, ref);
	if (r != EOK)
		return r;
	if (!ext4_inode_is_type(&mp->fs.sb, ref->inode, EXT4_INODE_MODE_DIRECTORY) ||
	    !ext4_inode_get_links_cnt(ref->inode)) {
		ext4_fs_put_inode_ref(ref);
		return EIO;
	}
	return EOK;
}

/*
 * NOTICE: if filetype is equal to EXT4_DIRENTRY_UNKNOWN,
 * any filetype of the target dir entry will be accepted.
 */
/* Changed by SOS (lib/lwext4/SOS-CHANGES.md): `owner` for what a create
 * makes (NULL: ext4_fs_alloc_inode()'s defaults), and `from`, where the walk
 * begins (ext4_walk_begin()); ext4_generic_open2() is this with neither. */
static int ext4_generic_open_owned(ext4_file *f, const char *path, int flags,
				   int ftype, uint32_t *parent_inode,
				   uint32_t *name_off,
				   const struct ext4_inode_owner *owner,
				   const struct ext4_walk_from *from)
{
	bool is_goal = false;
	uint32_t imode = EXT4_INODE_MODE_DIRECTORY;
	uint32_t next_inode;

	int r;
	int len;
	struct ext4_mountpoint *mp = ext4_get_mount(path);
	struct ext4_dir_search_result result;
	struct ext4_inode_ref ref;

	f->mp = 0;

	if (!mp)
		return ENOENT;

	struct ext4_fs *const fs = &mp->fs;
	struct ext4_sblock *const sb = &mp->fs.sb;

	if (fs->read_only && flags & O_CREAT)
		return EROFS;

	f->flags = flags;

	/*Skip mount point, load root*/
	uint32_t off;
	r = ext4_walk_begin(mp, &path, &off, from, &ref);
	if (r != EOK)
		return r;

	if (name_off)
		*name_off = off;

	if (parent_inode)
		*parent_inode = ref.index;

	bool room_checked = false;	/* Changed by SOS */
	len = ext4_path_check(path, &is_goal);
	while (1) {

		len = ext4_path_check(path, &is_goal);
		if (!len) {
			/*If root open was request.*/
			if (ftype == EXT4_DE_DIR || ftype == EXT4_DE_UNKNOWN)
				if (is_goal)
					break;

			r = ENOENT;
			break;
		}

		r = ext4_dir_find_entry(&result, &ref, path, len);
		if (r != EOK) {

			/*Destroy last result*/
			ext4_dir_destroy_result(&ref, &result);
			if (r != ENOENT)
				break;

			if (!(f->flags & O_CREAT))
				break;

			/* Changed by SOS (lib/lwext4/SOS-CHANGES.md): no room
			 * is refused before anything changes: at the first
			 * missing part, for it and every part after it. */
			if (!room_checked) {
				uint32_t n = ext4_path_parts(path);
				r = ext4_room_to_add(fs, n, n);
				if (r == EOK && (!is_goal || ftype == EXT4_DE_DIR))
					r = ext4_room_for_subdir(&ref);
				if (r == EOK)
					r = ext4_dir_room_for(&ref, path, len);
				if (r != EOK)
					break;
				room_checked = true;
			}

			/*O_CREAT allows create new entry*/
			struct ext4_inode_ref child_ref;
			/* Changed by SOS (lib/lwext4/SOS-CHANGES.md): a
			 * directory on the way gets the owner, and execute
			 * where the bits give read. */
			struct ext4_inode_owner way;
			const struct ext4_inode_owner *made = owner;
			if (owner && !is_goal) {
				way = *owner;
				way.mode |= (way.mode & 0444) >> 2;
				made = &way;
			}
			r = ext4_fs_alloc_inode(fs, &child_ref,
					is_goal ? ftype : EXT4_DE_DIR, made);

			if (r != EOK)
				break;

			ext4_fs_inode_blocks_init(fs, &child_ref);

			/*Link with root dir.*/
			r = ext4_link(mp, &ref, &child_ref, path, len, false);
			if (r != EOK) {
				/*Fail. Free new inode.*/
				ext4_fs_free_inode(&child_ref);
				/*We do not want to write new inode.
				  But block has to be released.*/
				child_ref.dirty = false;
				ext4_fs_put_inode_ref(&child_ref);
				break;
			}

			ext4_fs_put_inode_ref(&child_ref);
			continue;
		}

		if (parent_inode)
			*parent_inode = ref.index;

		next_inode = ext4_dir_en_get_inode(result.dentry);
		if (ext4_sb_feature_incom(sb, EXT4_FINCOM_FILETYPE)) {
			uint8_t t;
			t = ext4_dir_en_get_inode_type(sb, result.dentry);
			imode = ext4_fs_correspond_inode_mode(t);
		} else {
			struct ext4_inode_ref child_ref;
			r = ext4_fs_get_inode_ref(fs, next_inode, &child_ref);
			if (r != EOK)
				break;

			imode = ext4_inode_type(sb, child_ref.inode);
			ext4_fs_put_inode_ref(&child_ref);
		}

		r = ext4_dir_destroy_result(&ref, &result);
		if (r != EOK)
			break;

		/*If expected file error*/
		if (imode != EXT4_INODE_MODE_DIRECTORY && !is_goal) {
			r = ENOENT;
			break;
		}
		if (ftype != EXT4_DE_UNKNOWN) {
			bool df = imode != ext4_fs_correspond_inode_mode(ftype);
			if (df && is_goal) {
				r = ENOENT;
				break;
			}
		}

		/* On errors ref is released (put) or was not taken (get):
		 * return without the put below. */
		r = ext4_fs_put_inode_ref(&ref);
		if (r != EOK)
			return r;

		r = ext4_fs_get_inode_ref(fs, next_inode, &ref);
		if (r != EOK)
			return r;

		if (is_goal)
			break;

		path += len + 1;

		if (name_off)
			*name_off += len + 1;
	}

	if (r != EOK) {
		ext4_fs_put_inode_ref(&ref);
		return r;
	}

	if (is_goal) {

		if ((f->flags & O_TRUNC) && (imode == EXT4_INODE_MODE_FILE)) {
			r = ext4_trunc_inode(mp, ref.index, 0);
			if (r != EOK) {
				ext4_fs_put_inode_ref(&ref);
				return r;
			}
		}

		f->mp = mp;
		f->fsize = ext4_inode_get_size(sb, ref.inode);
		f->inode = ref.index;
		f->fpos = 0;

		if (f->flags & O_APPEND)
			f->fpos = f->fsize;
	}

	return ext4_fs_put_inode_ref(&ref);
}

/****************************************************************************/

/* Changed by SOS: see ext4_generic_open_owned(). */
static int ext4_generic_open2(ext4_file *f, const char *path, int flags,
			      int ftype, uint32_t *parent_inode,
			      uint32_t *name_off)
{
	return ext4_generic_open_owned(f, path, flags, ftype, parent_inode,
				       name_off, NULL, NULL);
}

/* Changed by SOS (lib/lwext4/SOS-CHANGES.md): `owner`, as in
 * ext4_generic_open_owned(). */
static int ext4_generic_open(ext4_file *f, const char *path, const char *flags,
			     bool file_expect, uint32_t *parent_inode,
			     uint32_t *name_off,
			     const struct ext4_inode_owner *owner)
{
	uint32_t iflags;
	int filetype;
	int r;
	struct ext4_mountpoint *mp = ext4_get_mount(path);

	if (ext4_parse_flags(flags, &iflags) == false)
		return EINVAL;

	if (file_expect == true)
		filetype = EXT4_DE_REG_FILE;
	else
		filetype = EXT4_DE_DIR;

	/* Changed by SOS (lib/lwext4/SOS-CHANGES.md): a transaction that
	 * doesn't start ends the call before it changes anything. */
	if (iflags & O_CREAT) {
		r = ext4_trans_start(mp);
		if (r != EOK)
			return r;
	}

	r = ext4_generic_open_owned(f, path, iflags, filetype, parent_inode,
				    name_off, owner, NULL);

	if (iflags & O_CREAT) {
		if (r == EOK)
			r = ext4_trans_stop(mp);
		else
			ext4_trans_abort(mp);
	}

	return r;
}

/* Changed by SOS (lib/lwext4/SOS-CHANGES.md): room, whether to check for room
 * first (false: the caller checked, before its first change); from, where the
 * walk begins (ext4_walk_begin()), never for a directory: the walk is what
 * finds that it would go into itself. */
static int ext4_create_hardlink(const char *path,
		struct ext4_inode_ref *child_ref, bool rename, bool room,
		const struct ext4_walk_from *from)
{
	bool is_goal = false;
	uint32_t inode_mode = EXT4_INODE_MODE_DIRECTORY;
	uint32_t next_inode;

	int r;
	int len;
	struct ext4_mountpoint *mp = ext4_get_mount(path);
	struct ext4_dir_search_result result;
	struct ext4_inode_ref ref;

	if (!mp)
		return ENOENT;

	struct ext4_fs *const fs = &mp->fs;
	struct ext4_sblock *const sb = &mp->fs.sb;

	if (from && ext4_inode_is_type(sb, child_ref->inode,
				       EXT4_INODE_MODE_DIRECTORY))
		from = NULL;

	/*Skip mount point, load root*/
	uint32_t off;
	r = ext4_walk_begin(mp, &path, &off, from, &ref);
	if (r != EOK)
		return r;

	len = ext4_path_check(path, &is_goal);
	while (1) {

		len = ext4_path_check(path, &is_goal);
		if (!len) {
			/*If root open was request.*/
			r = is_goal ? EINVAL : ENOENT;
			break;
		}

		r = ext4_dir_find_entry(&result, &ref, path, len);
		if (r != EOK) {

			/*Destroy last result*/
			ext4_dir_destroy_result(&ref, &result);

			if (r != ENOENT || !is_goal)
				break;

			/* Changed by SOS: as at a create. */
			r = room ? ext4_room_to_add(&mp->fs, 0, 1) : EOK;
			if (r == EOK && ext4_inode_is_type(sb, child_ref->inode,
						EXT4_INODE_MODE_DIRECTORY))
				r = ext4_room_for_subdir(&ref);
			if (r == EOK)
				r = ext4_dir_room_for(&ref, path, len);
			if (r != EOK)
				break;

			/*Link with root dir.*/
			r = ext4_link(mp, &ref, child_ref, path, len, rename);
			break;
		} else if (r == EOK && is_goal) {
			/*Destroy last result*/
			ext4_dir_destroy_result(&ref, &result);
			r = EEXIST;
			break;
		}

		next_inode = ext4_dir_en_get_inode(result.dentry);
		if (ext4_sb_feature_incom(sb, EXT4_FINCOM_FILETYPE)) {
			uint8_t t;
			t = ext4_dir_en_get_inode_type(sb, result.dentry);
			inode_mode = ext4_fs_correspond_inode_mode(t);
		} else {
			struct ext4_inode_ref child_ref;
			r = ext4_fs_get_inode_ref(fs, next_inode, &child_ref);
			if (r != EOK)
				break;

			inode_mode = ext4_inode_type(sb, child_ref.inode);
			ext4_fs_put_inode_ref(&child_ref);
		}

		r = ext4_dir_destroy_result(&ref, &result);
		if (r != EOK)
			break;

		/* The new name must not be inside the directory being
		 * renamed: its subtree can only be reached through it. */
		if (rename && next_inode == child_ref->index) {
			r = EINVAL;
			break;
		}

		if (inode_mode != EXT4_INODE_MODE_DIRECTORY) {
			r = is_goal ? EEXIST : ENOENT;
			break;
		}

		/* On errors ref is released (put) or was not taken (get):
		 * return without the put below. */
		r = ext4_fs_put_inode_ref(&ref);
		if (r != EOK)
			return r;

		r = ext4_fs_get_inode_ref(fs, next_inode, &ref);
		if (r != EOK)
			return r;

		if (is_goal)
			break;

		path += len + 1;
	};

	if (r != EOK) {
		ext4_fs_put_inode_ref(&ref);
		return r;
	}

	r = ext4_fs_put_inode_ref(&ref);
	return r;
}

static int ext4_remove_orig_reference(const char *path, uint32_t name_off,
				      struct ext4_inode_ref *parent_ref,
				      struct ext4_inode_ref *child_ref)
{
	bool is_goal;
	int r;
	int len;
	struct ext4_mountpoint *mp = ext4_get_mount(path);

	if (!mp)
		return ENOENT;

	/*Set path*/
	path += name_off;

	len = ext4_path_check(path, &is_goal);

	/* Remove entry from parent directory */
	r = ext4_dir_remove_entry(parent_ref, path, len);
	if (r != EOK)
		goto Finish;
	ext4_dir_stamp(parent_ref);	/* Changed by SOS: a rename's source */

	if (ext4_inode_is_type(&mp->fs.sb, child_ref->inode,
			       EXT4_INODE_MODE_DIRECTORY)) {
		ext4_fs_inode_links_count_dec(parent_ref);
		parent_ref->dirty = true;
	}
Finish:
	return r;
}

int ext4_flink(const char *path, const char *hardlink_path)
{
	int r;
	ext4_file f;
	uint32_t name_off;
	bool child_loaded = false;
	uint32_t parent_inode, child_inode;
	struct ext4_mountpoint *mp = ext4_get_mount(path);
	struct ext4_mountpoint *target_mp = ext4_get_mount(hardlink_path);
	struct ext4_inode_ref child_ref;

	if (!mp)
		return ENOENT;

	if (mp->fs.read_only)
		return EROFS;

	/* Will that happen? Anyway return EINVAL for such case. */
	if (mp != target_mp)
		return EINVAL;

	EXT4_MP_LOCK(mp);
	r = ext4_generic_open2(&f, path, O_RDONLY, EXT4_DE_UNKNOWN,
			       &parent_inode, &name_off);
	if (r != EOK) {
		EXT4_MP_UNLOCK(mp);
		return r;
	}

	child_inode = f.inode;
	ext4_fclose(&f);
	/* Changed by SOS (lib/lwext4/SOS-CHANGES.md): a transaction that
	 * doesn't start ends the call before it changes anything. */
	r = ext4_trans_start(mp);
	if (r != EOK)
		goto Finish;

	/*We have file to unlink. Load it.*/
	r = ext4_fs_get_inode_ref(&mp->fs, child_inode, &child_ref);
	if (r != EOK)
		goto Finish;

	child_loaded = true;

	/* Creating hardlink for directory is not allowed. */
	if (ext4_inode_is_type(&mp->fs.sb, child_ref.inode,
			       EXT4_INODE_MODE_DIRECTORY)) {
		r = EINVAL;
		goto Finish;
	}

	r = ext4_create_hardlink(hardlink_path, &child_ref, false, true, NULL);

Finish:
	if (child_loaded)
		ext4_fs_put_inode_ref(&child_ref);

	if (r != EOK)
		ext4_trans_abort(mp);
	else
		r = ext4_trans_stop(mp);

	EXT4_MP_UNLOCK(mp);
	return r;

}

int ext4_frename(const char *path, const char *new_path)
{
	return ext4_frename_from(path, new_path, NULL, NULL);
}

/* Changed by SOS (lib/lwext4/SOS-CHANGES.md): see ext4.h. */
int ext4_frename_from(const char *path, const char *new_path,
		      const struct ext4_walk_from *from,
		      const struct ext4_walk_from *new_from)
{
	int r;
	ext4_file f;
	uint32_t name_off;
	bool parent_loaded = false, child_loaded = false;
	uint32_t parent_inode, child_inode;
	struct ext4_mountpoint *mp = ext4_get_mount(path);
	struct ext4_inode_ref child_ref, parent_ref;

	if (!mp)
		return ENOENT;

	if (mp->fs.read_only)
		return EROFS;

	EXT4_MP_LOCK(mp);

	r = ext4_generic_open_owned(&f, path, O_RDONLY, EXT4_DE_UNKNOWN,
				    &parent_inode, &name_off, NULL, from);
	if (r != EOK) {
		EXT4_MP_UNLOCK(mp);
		return r;
	}

	child_inode = f.inode;
	ext4_fclose(&f);
	/* Changed by SOS (lib/lwext4/SOS-CHANGES.md): a transaction that
	 * doesn't start ends the call before it changes anything. */
	r = ext4_trans_start(mp);
	if (r != EOK)
		goto Finish;

	/*Load parent*/
	r = ext4_fs_get_inode_ref(&mp->fs, parent_inode, &parent_ref);
	if (r != EOK)
		goto Finish;

	parent_loaded = true;

	/*We have file to unlink. Load it.*/
	r = ext4_fs_get_inode_ref(&mp->fs, child_inode, &child_ref);
	if (r != EOK)
		goto Finish;

	child_loaded = true;

	r = ext4_create_hardlink(new_path, &child_ref, true, true, new_from);
	if (r != EOK)
		goto Finish;

	r = ext4_remove_orig_reference(path, name_off, &parent_ref, &child_ref);
	if (r != EOK)
		goto Finish;

Finish:
	if (parent_loaded)
		ext4_fs_put_inode_ref(&parent_ref);

	if (child_loaded)
		ext4_fs_put_inode_ref(&child_ref);

	if (r != EOK)
		ext4_trans_abort(mp);
	else
		r = ext4_trans_stop(mp);

	EXT4_MP_UNLOCK(mp);
	return r;

}

/* Changed by SOS (lib/lwext4/SOS-CHANGES.md): replace on rename. */
int ext4_frename_replace(const char *path, const char *new_path,
			 const char *displaced)
{
	int r;
	ext4_file f;
	uint32_t name_off, dname_off;
	bool parent_loaded = false, child_loaded = false;
	bool dparent_loaded = false, dest_loaded = false;
	uint32_t parent_inode, child_inode, dparent_inode, dest_inode;
	struct ext4_mountpoint *mp = ext4_get_mount(path);
	struct ext4_inode_ref child_ref, parent_ref, dest_ref, dparent_ref;

	if (!mp)
		return ENOENT;
	if (mp != ext4_get_mount(new_path) || mp != ext4_get_mount(displaced))
		return EINVAL;
	if (mp->fs.read_only)
		return EROFS;

	EXT4_MP_LOCK(mp);

	r = ext4_generic_open2(&f, path, O_RDONLY, EXT4_DE_UNKNOWN,
				&parent_inode, &name_off);
	if (r != EOK) {
		EXT4_MP_UNLOCK(mp);
		return r;
	}
	child_inode = f.inode;
	ext4_fclose(&f);

	r = ext4_generic_open2(&f, new_path, O_RDONLY, EXT4_DE_UNKNOWN,
				&dparent_inode, &dname_off);
	if (r == ENOENT) {
		/* Nothing to replace: a plain rename. */
		EXT4_MP_UNLOCK(mp);
		return ext4_frename(path, new_path);
	}
	if (r != EOK) {
		EXT4_MP_UNLOCK(mp);
		return r;
	}
	dest_inode = f.inode;
	ext4_fclose(&f);
	if (dest_inode == child_inode) {
		/* A rename onto a name of the same file changes nothing. */
		EXT4_MP_UNLOCK(mp);
		return EOK;
	}

	/* Changed by SOS (lib/lwext4/SOS-CHANGES.md): a transaction that
	 * doesn't start ends the call before it changes anything. */
	r = ext4_trans_start(mp);
	if (r != EOK)
		goto Finish;

	r = ext4_fs_get_inode_ref(&mp->fs, parent_inode, &parent_ref);
	if (r != EOK)
		goto Finish;
	parent_loaded = true;
	r = ext4_fs_get_inode_ref(&mp->fs, child_inode, &child_ref);
	if (r != EOK)
		goto Finish;
	child_loaded = true;
	r = ext4_fs_get_inode_ref(&mp->fs, dparent_inode, &dparent_ref);
	if (r != EOK)
		goto Finish;
	dparent_loaded = true;
	r = ext4_fs_get_inode_ref(&mp->fs, dest_inode, &dest_ref);
	if (r != EOK)
		goto Finish;
	dest_loaded = true;

	/* Only a file replaces a file: no directories either way. */
	if (ext4_inode_is_type(&mp->fs.sb, dest_ref.inode,
			       EXT4_INODE_MODE_DIRECTORY) ||
	    ext4_inode_is_type(&mp->fs.sb, child_ref.inode,
			       EXT4_INODE_MODE_DIRECTORY)) {
		r = EISDIR;
		goto Finish;
	}

	/* The old file to the name the caller gave, the new one to its
	 * place, the new one's old name gone: one transaction.
	 * Changed by SOS (lib/lwext4/SOS-CHANGES.md): room for both new
	 * names, before the first change. In a directory without an index
	 * the new file's name fits where the old one's was. */
	r = ext4_room_to_add(&mp->fs, 0, 2);
	if (r == EOK) {
		bool is_goal;
		const char *name = new_path + dname_off;
		r = ext4_dir_dx_takes(&dparent_ref, name,
				      ext4_path_check(name, &is_goal));
	}
	if (r != EOK)
		goto Finish;
	r = ext4_create_hardlink(displaced, &dest_ref, true, false, NULL);
	if (r != EOK)
		goto Finish;
	r = ext4_remove_orig_reference(new_path, dname_off, &dparent_ref,
				       &dest_ref);
	if (r != EOK)
		goto Finish;
	r = ext4_create_hardlink(new_path, &child_ref, true, false, NULL);
	if (r != EOK)
		goto Finish;
	r = ext4_remove_orig_reference(path, name_off, &parent_ref, &child_ref);

Finish:
	if (dest_loaded)
		ext4_fs_put_inode_ref(&dest_ref);
	if (dparent_loaded)
		ext4_fs_put_inode_ref(&dparent_ref);
	if (child_loaded)
		ext4_fs_put_inode_ref(&child_ref);
	if (parent_loaded)
		ext4_fs_put_inode_ref(&parent_ref);

	if (r != EOK)
		ext4_trans_abort(mp);
	else
		r = ext4_trans_stop(mp);

	EXT4_MP_UNLOCK(mp);
	return r;
}

/****************************************************************************/

int ext4_get_sblock(const char *mount_point, struct ext4_sblock **sb)
{
	struct ext4_mountpoint *mp = ext4_get_mount(mount_point);

	if (!mp)
		return ENOENT;

	*sb = &mp->fs.sb;
	return EOK;
}

int ext4_cache_write_back(const char *path, bool on)
{
	struct ext4_mountpoint *mp = ext4_get_mount(path);
	int ret;

	if (!mp)
		return ENOENT;

	EXT4_MP_LOCK(mp);
	ret = ext4_block_cache_write_back(mp->fs.bdev, on);
	EXT4_MP_UNLOCK(mp);
	return ret;
}

int ext4_cache_flush(const char *path)
{
	struct ext4_mountpoint *mp = ext4_get_mount(path);
	int ret;

	if (!mp)
		return ENOENT;

	EXT4_MP_LOCK(mp);
	ret = ext4_block_cache_flush(mp->fs.bdev);
	EXT4_MP_UNLOCK(mp);
	return ret;
}

int ext4_fremove(const char *path)
{
	return ext4_fremove_from(path, NULL);
}

/* Changed by SOS (lib/lwext4/SOS-CHANGES.md): see ext4.h. */
int ext4_fremove_from(const char *path, const struct ext4_walk_from *from)
{
	ext4_file f;
	uint32_t parent_inode;
	uint32_t child_inode;
	uint32_t name_off;
	bool is_goal;
	int r;
	int len;
	struct ext4_inode_ref child;
	struct ext4_inode_ref parent;
	struct ext4_mountpoint *mp = ext4_get_mount(path);

	if (!mp)
		return ENOENT;

	if (mp->fs.read_only)
		return EROFS;

	EXT4_MP_LOCK(mp);
	r = ext4_generic_open_owned(&f, path, O_RDONLY, EXT4_DE_UNKNOWN,
				    &parent_inode, &name_off, NULL, from);
	if (r != EOK) {
		EXT4_MP_UNLOCK(mp);
		return r;
	}

	child_inode = f.inode;
	ext4_fclose(&f);
	/* Changed by SOS (lib/lwext4/SOS-CHANGES.md): a transaction that
	 * doesn't start ends the call before it changes anything. */
	r = ext4_trans_start(mp);
	if (r != EOK) {
		EXT4_MP_UNLOCK(mp);
		return r;
	}

	/*Load parent*/
	r = ext4_fs_get_inode_ref(&mp->fs, parent_inode, &parent);
	if (r != EOK) {
		ext4_trans_abort(mp);
		EXT4_MP_UNLOCK(mp);
		return r;
	}

	/*We have file to delete. Load it.*/
	r = ext4_fs_get_inode_ref(&mp->fs, child_inode, &child);
	if (r != EOK) {
		ext4_fs_put_inode_ref(&parent);
		ext4_trans_abort(mp);
		EXT4_MP_UNLOCK(mp);
		return r;
	}
	/* Directories are removed with ext4_dir_rm. */
	if (ext4_inode_type(&mp->fs.sb, child.inode) ==
	    EXT4_INODE_MODE_DIRECTORY) {
		ext4_fs_put_inode_ref(&parent);
		ext4_fs_put_inode_ref(&child);
		ext4_trans_abort(mp);
		EXT4_MP_UNLOCK(mp);
		return EISDIR;
	}

	/*Link count will be zero, the inode should be freed. */
	if (ext4_inode_get_links_cnt(child.inode) == 1) {
		ext4_block_cache_write_back(mp->fs.bdev, 1);
		r = ext4_trunc_inode(mp, child.index, 0);
		ext4_block_cache_write_back(mp->fs.bdev, 0);
		if (r != EOK) {
			ext4_fs_put_inode_ref(&parent);
			ext4_fs_put_inode_ref(&child);
			ext4_trans_abort(mp);
			EXT4_MP_UNLOCK(mp);
			return r;
		}
	}

	/*Set path*/
	path += name_off;

	len = ext4_path_check(path, &is_goal);

	/*Unlink from parent*/
	r = ext4_unlink(mp, &parent, &child, path, len);
	if (r != EOK)
		goto Finish;

	/*Link count is zero, the inode should be freed. */
	if (!ext4_inode_get_links_cnt(child.inode)) {
		ext4_inode_set_del_time(child.inode, -1L);

		r = ext4_fs_free_inode(&child);
		if (r != EOK)
			goto Finish;
	}

Finish:
	ext4_fs_put_inode_ref(&child);
	ext4_fs_put_inode_ref(&parent);

	if (r != EOK)
		ext4_trans_abort(mp);
	else
		r = ext4_trans_stop(mp);

	EXT4_MP_UNLOCK(mp);
	return r;
}

int ext4_fopen(ext4_file *file, const char *path, const char *flags)
{
	struct ext4_mountpoint *mp = ext4_get_mount(path);
	int r;

	if (!mp)
		return ENOENT;

	EXT4_MP_LOCK(mp);

	ext4_block_cache_write_back(mp->fs.bdev, 1);
	r = ext4_generic_open(file, path, flags, true, 0, 0, NULL);
	ext4_block_cache_write_back(mp->fs.bdev, 0);

	EXT4_MP_UNLOCK(mp);
	return r;
}

int ext4_fopen2(ext4_file *file, const char *path, int flags)
{
	return ext4_fopen_owned(file, path, flags, NULL);
}

/* Changed by SOS (lib/lwext4/SOS-CHANGES.md): see ext4.h. */
int ext4_fopen_owned(ext4_file *file, const char *path, int flags,
		     const struct ext4_inode_owner *owner)
{
	return ext4_fopen_from(file, path, flags, owner, NULL);
}

/* Changed by SOS (lib/lwext4/SOS-CHANGES.md): see ext4.h. */
int ext4_fopen_from(ext4_file *file, const char *path, int flags,
		    const struct ext4_inode_owner *owner,
		    const struct ext4_walk_from *from)
{
	struct ext4_mountpoint *mp = ext4_get_mount(path);
	int r;
	int filetype;

	if (!mp)
		return ENOENT;

        filetype = EXT4_DE_REG_FILE;

	EXT4_MP_LOCK(mp);
	ext4_block_cache_write_back(mp->fs.bdev, 1);

	/* Changed by SOS (lib/lwext4/SOS-CHANGES.md): a transaction that
	 * doesn't start ends the call before it changes anything. */
	r = EOK;
	if (flags & O_CREAT)
		r = ext4_trans_start(mp);

	if (r == EOK)
		r = ext4_generic_open_owned(file, path, flags, filetype, NULL,
					    NULL, owner, from);

	if (flags & O_CREAT) {
		if (r == EOK)
			r = ext4_trans_stop(mp);
		else
			ext4_trans_abort(mp);
	}

	ext4_block_cache_write_back(mp->fs.bdev, 0);
	EXT4_MP_UNLOCK(mp);

	return r;
}

/* Added by SOS (lib/lwext4/SOS-CHANGES.md): see ext4.h. */
int ext4_fopen_inode(ext4_file *file, const char *mount_point, uint32_t ino,
		     int flags)
{
	struct ext4_mountpoint *mp = ext4_get_mount(mount_point);
	struct ext4_inode_ref ref;
	int r;

	file->mp = 0;
	if (!mp)
		return ENOENT;
	if (flags & (O_CREAT | O_TRUNC | O_APPEND))
		return EINVAL;

	EXT4_MP_LOCK(mp);
	r = ext4_fs_get_inode_ref(&mp->fs, ino, &ref);
	if (r == EOK) {
		file->mp = mp;
		file->flags = flags;
		file->inode = ino;
		file->fsize = ext4_inode_get_size(&mp->fs.sb, ref.inode);
		file->fpos = 0;
		r = ext4_fs_put_inode_ref(&ref);
	}
	EXT4_MP_UNLOCK(mp);
	return r;
}

int ext4_fclose(ext4_file *file)
{
	ext4_assert(file && file->mp);

	file->mp = 0;
	file->flags = 0;
	file->inode = 0;
	file->fpos = file->fsize = 0;

	return EOK;
}

static int ext4_ftruncate_no_lock(ext4_file *file, uint64_t size)
{
	struct ext4_inode_ref ref;
	int r;


	r = ext4_fs_get_inode_ref(&file->mp->fs, file->inode, &ref);
	if (r != EOK)
		return r;

	/*Sync file size*/
	file->fsize = ext4_inode_get_size(&file->mp->fs.sb, ref.inode);
	/* Changed by SOS (lib/lwext4/SOS-CHANGES.md): blocks past the size are
	 * cut too. */
	uint64_t from;
	r = ext4_fs_cut_from(&ref, &from);
	if (r != EOK || from <= size)
		goto Finish;

	/*Start write back cache mode.*/
	r = ext4_block_cache_write_back(file->mp->fs.bdev, 1);
	if (r != EOK)
		goto Finish;

	r = ext4_trunc_inode(file->mp, ref.index, size);
	if (r == EOK) {
		if (file->fsize > size)
			file->fsize = size;
		if (file->fpos > size)
			file->fpos = size;
	}

	/*Stop write back cache mode, also when the truncation failed*/
	ext4_block_cache_write_back(file->mp->fs.bdev, 0);

Finish:
	ext4_fs_put_inode_ref(&ref);
	return r;

}

int ext4_ftruncate(ext4_file *f, uint64_t size)
{
	int r;
	ext4_assert(f && f->mp);

	if (f->mp->fs.read_only)
		return EROFS;

	if (!(f->flags & (O_WRONLY | O_RDWR)))
		return EPERM;

	EXT4_MP_LOCK(f->mp);

	/* Changed by SOS (lib/lwext4/SOS-CHANGES.md): a transaction that
	 * doesn't start ends the call before it changes anything. */
	r = ext4_trans_start(f->mp);
	if (r == EOK)
		r = ext4_ftruncate_no_lock(f, size);
	if (r != EOK)
		ext4_trans_abort(f->mp);
	else
		r = ext4_trans_stop(f->mp);

	EXT4_MP_UNLOCK(f->mp);
	return r;
}

int ext4_fread(ext4_file *file, void *buf, size_t size, size_t *rcnt)
{
	uint32_t unalg;
	uint32_t iblock_idx;
	uint32_t iblock_last;
	uint32_t block_size;

	ext4_fsblk_t fblock;
	ext4_fsblk_t fblock_start;
	uint32_t fblock_count;

	uint8_t *u8_buf = buf;
	int r;
	struct ext4_inode_ref ref;

	ext4_assert(file && file->mp);

	if (file->flags & O_WRONLY)
		return EPERM;

	if (!size)
		return EOK;

	EXT4_MP_LOCK(file->mp);

	struct ext4_fs *const fs = &file->mp->fs;
	struct ext4_sblock *const sb = &file->mp->fs.sb;

	if (rcnt)
		*rcnt = 0;

	r = ext4_fs_get_inode_ref(fs, file->inode, &ref);
	if (r != EOK) {
		EXT4_MP_UNLOCK(file->mp);
		return r;
	}

	/*Sync file size*/
	file->fsize = ext4_inode_get_size(sb, ref.inode);

	/* Added by SOS (lib/lwext4/SOS-CHANGES.md): at the end, or past it
	 * when the file was cut since. */
	if (file->fpos >= file->fsize) {
		r = EOK;
		goto Finish;
	}

	block_size = ext4_sb_get_block_size(sb);
	size = ((uint64_t)size > (file->fsize - file->fpos))
		? ((size_t)(file->fsize - file->fpos)) : size;

	/* Added by SOS (lib/lwext4/SOS-CHANGES.md): as for a write. */
	if (file->fpos + size > (uint64_t)EXT_MAX_BLOCKS * block_size) {
		r = EIO;
		goto Finish;
	}

	iblock_idx = (uint32_t)((file->fpos) / block_size);
	iblock_last = (uint32_t)((file->fpos + size) / block_size);
	unalg = (file->fpos) % block_size;

	/*Fast symlink: the target is stored in i_block*/
	if (ext4_inode_is_fast_symlink(sb, ref.inode)) {

		char *content = (char *)ref.inode->blocks;
		if (file->fpos < file->fsize) {
			size_t len = size;
			if (unalg + size > (uint32_t)file->fsize)
				len = (uint32_t)file->fsize - unalg;
			memcpy(buf, content + unalg, len);
			if (rcnt)
				*rcnt = len;

		}

		r = EOK;
		goto Finish;
	}

	if (unalg) {
		size_t len =  size;
		if (size > (block_size - unalg))
			len = block_size - unalg;

		r = ext4_fs_get_inode_dblk_idx(&ref, iblock_idx, &fblock, true);
		if (r != EOK)
			goto Finish;

		/* Do we get an unwritten range? */
		if (fblock != 0) {
			/* Added by SOS (lib/lwext4/SOS-CHANGES.md): the blocks
			 * that follow this one on the device are read with
			 * it, the request's last, partial one too. */
			uint32_t more = 0;
			while (len < size) {
				ext4_fsblk_t next;
				r = ext4_fs_get_inode_dblk_idx(
				    &ref, iblock_idx + more + 1, &next, true);
				if (r != EOK)
					goto Finish;
				if (next != fblock + more + 1)
					break;
				more++;
				len += size - len > block_size ? block_size
							       : size - len;
			}

			uint64_t off = fblock * block_size + unalg;
			r = ext4_block_readbytes(file->mp->fs.bdev, off, u8_buf, len);
			if (r != EOK)
				goto Finish;

		} else {
			/* Yes, we do. */
			memset(u8_buf, 0, len);
		}

		u8_buf += len;
		size -= len;
		file->fpos += len;

		if (rcnt)
			*rcnt += len;

		iblock_idx = (uint32_t)(file->fpos / block_size);
	}

	while (size >= block_size) {
		/* Collect a run of physically contiguous blocks, or a run of
		 * holes (fblock == 0), starting at iblock_idx. */
		r = ext4_fs_get_inode_dblk_idx(&ref, iblock_idx, &fblock_start,
					       true);
		if (r != EOK)
			goto Finish;

		fblock_count = 1;
		while (iblock_idx + fblock_count < iblock_last) {
			r = ext4_fs_get_inode_dblk_idx(&ref,
						       iblock_idx + fblock_count,
						       &fblock, true);
			if (r != EOK)
				goto Finish;

			if (fblock_start ? fblock != fblock_start + fblock_count
					 : fblock != 0)
				break;

			fblock_count++;
		}

		/* Added by SOS (lib/lwext4/SOS-CHANGES.md): the request's
		 * last, partial block is read with the run it follows on the
		 * device. */
		size_t tail = 0;
		if (fblock_start && iblock_idx + fblock_count == iblock_last &&
		    size > (size_t)block_size * fblock_count) {
			r = ext4_fs_get_inode_dblk_idx(&ref, iblock_last,
						       &fblock, true);
			if (r != EOK)
				goto Finish;
			if (fblock == fblock_start + fblock_count)
				tail = size - (size_t)block_size * fblock_count;
		}

		if (tail) {
			r = ext4_block_readbytes(
			    file->mp->fs.bdev, fblock_start * block_size,
			    u8_buf, block_size * fblock_count + (uint32_t)tail);
			if (r != EOK)
				goto Finish;
		} else if (fblock_start) {
			r = ext4_blocks_get_direct(file->mp->fs.bdev, u8_buf,
						   fblock_start, fblock_count);
			if (r != EOK)
				goto Finish;
		} else {
			/* Hole or unwritten range: never read the device. */
			memset(u8_buf, 0, block_size * fblock_count);
		}

		size -= block_size * fblock_count + tail;
		u8_buf += block_size * fblock_count + tail;
		file->fpos += block_size * fblock_count + tail;
		iblock_idx += fblock_count;

		if (rcnt)
			*rcnt += block_size * fblock_count + tail;
	}

	if (size) {
		r = ext4_fs_get_inode_dblk_idx(&ref, iblock_idx, &fblock, true);
		if (r != EOK)
			goto Finish;

		if (fblock != 0) {
			uint64_t off = fblock * block_size;
			r = ext4_block_readbytes(file->mp->fs.bdev, off, u8_buf,
						 size);
			if (r != EOK)
				goto Finish;
		} else {
			/* Hole or unwritten range. */
			memset(u8_buf, 0, size);
		}

		file->fpos += size;

		if (rcnt)
			*rcnt += size;
	}

Finish:
	ext4_fs_put_inode_ref(&ref);
	EXT4_MP_UNLOCK(file->mp);
	return r;
}

/* Changed by SOS (lib/lwext4/SOS-CHANGES.md): zeros to `len` bytes from
 * `off`, a byte offset on the volume. */
static int ext4_write_zeros(struct ext4_blockdev *bdev, uint64_t off,
			    size_t len)
{
	static const uint8_t zeros[512];
	int r = EOK;
	while (r == EOK && len) {
		size_t n = sizeof(zeros) - (size_t)(off % sizeof(zeros));
		if (n > len)
			n = len;
		r = ext4_block_writebytes(bdev, off, zeros, n);
		off += n;
		len -= n;
	}
	return r;
}

/* Changed by SOS (lib/lwext4/SOS-CHANGES.md): `len` bytes at `at` in the
 * file's block iblock, which lies below the file's end. A block allocated for
 * them (there was a hole) gets zeros in the rest. `last`: the file ends with
 * these bytes or before them (ext4_block_writebytes_last()). */
static int ext4_write_part(struct ext4_inode_ref *ref, ext4_lblk_t iblock,
			   uint32_t at, const uint8_t *buf, size_t len,
			   bool last)
{
	struct ext4_blockdev *bdev = ref->fs->bdev;
	uint32_t block_size = ext4_sb_get_block_size(&ref->fs->sb);
	ext4_fsblk_t there, fblk;
	int r = ext4_fs_get_inode_dblk_idx(ref, iblock, &there, true);
	if (r == EOK)
		r = ext4_fs_init_inode_dblk_idx(ref, iblock, &fblk);
	if (r != EOK)
		return r;

	if (!fblk)				/* never block 0 */
		return EIO;

	uint64_t off = fblk * block_size;
	if (!there) {
		r = ext4_write_zeros(bdev, off, at);
		if (r == EOK)
			r = ext4_write_zeros(bdev, off + at + len,
					     block_size - at - len);
		if (r != EOK)
			return r;
	}
	return ext4_block_writebytes_last(bdev, off + at, buf, len, last);
}

int ext4_fwrite(ext4_file *file, const void *buf, size_t size, size_t *wcnt)
{
	uint32_t unalg;
	uint32_t iblk_idx;
	uint32_t iblock_last;
	uint32_t ifile_blocks;
	uint32_t block_size;

	uint32_t fblock_count;
	ext4_fsblk_t fblk = 0;
	ext4_fsblk_t fblock_start;

	struct ext4_inode_ref ref;
	const uint8_t *u8_buf = buf;
	int r, rr = EOK;
	bool commit = false;
	bool first = true, ends = false, keep = false;
	uint32_t tree;

	ext4_assert(file && file->mp);
	const uint64_t start = file->fpos;

	if (file->mp->fs.read_only)
		return EROFS;

	if (!(file->flags & (O_WRONLY | O_RDWR)))
		return EPERM;

	if (!size)
		return EOK;

	EXT4_MP_LOCK(file->mp);
	/* Changed by SOS (lib/lwext4/SOS-CHANGES.md): a transaction that
	 * doesn't start ends the call before it changes anything. */
	r = ext4_trans_start(file->mp);
	if (r != EOK) {
		EXT4_MP_UNLOCK(file->mp);
		return r;
	}

	struct ext4_fs *const fs = &file->mp->fs;
	struct ext4_sblock *const sb = &file->mp->fs.sb;

	if (wcnt)
		*wcnt = 0;

	r = ext4_fs_get_inode_ref(fs, file->inode, &ref);
	if (r != EOK) {
		ext4_trans_abort(file->mp);
		EXT4_MP_UNLOCK(file->mp);
		return r;
	}

	/*Sync file size*/
	file->fsize = ext4_inode_get_size(sb, ref.inode);
	block_size = ext4_sb_get_block_size(sb);

	/*
	 * The file may have been truncated behind this handle's back, leaving
	 * fpos past EOF. New blocks are appended at i_size, not at fpos, so
	 * the block loop below would map more blocks than the request covers
	 * and write past the end of buf. Seeking past EOF is not supported
	 * either, so refuse the write.
	 */
	if (file->fpos > file->fsize) {
		ext4_fs_put_inode_ref(&ref);
		ext4_trans_abort(file->mp);
		EXT4_MP_UNLOCK(file->mp);
		return EINVAL;
	}

	/* Added by SOS (lib/lwext4/SOS-CHANGES.md): the format numbers a
	 * file's blocks with 32 bits. */
	const uint64_t most = (uint64_t)EXT_MAX_BLOCKS * block_size;
	if (file->fsize > most || size > most - file->fpos) {
		r = file->fsize > most ? EIO : EFBIG;
		ext4_fs_put_inode_ref(&ref);
		ext4_trans_abort(file->mp);
		EXT4_MP_UNLOCK(file->mp);
		return r;
	}

	/* Added by SOS (lib/lwext4/SOS-CHANGES.md): the file ends where this
	 * write ends, or before: behind its last bytes nothing needs keeping. */
	const bool to_end = file->fpos + size >= file->fsize;

	iblock_last = (uint32_t)((file->fpos + size) / block_size);
	iblk_idx = (uint32_t)(file->fpos / block_size);
	ifile_blocks = (uint32_t)((file->fsize + block_size - 1) / block_size);

	unalg = (file->fpos) % block_size;

	if (unalg) {
		size_t len =  size;
		if (size > (block_size - unalg))
			len = block_size - unalg;

		r = ext4_write_room(&ref, iblk_idx, ifile_blocks, first, &ends,
				    &tree);
		if (r == ENOSPC)
			goto out_fsize;
		if (r != EOK)
			goto Finish;
		first = false;
		r = ext4_write_part(&ref, iblk_idx, unalg, u8_buf, len,
				    to_end && len == size);
		if (r == ENOSPC && !tree)
			goto out_fsize;
		if (r != EOK)
			goto Finish;

		u8_buf += len;
		size -= len;
		file->fpos += len;

		if (wcnt)
			*wcnt += len;

		iblk_idx++;
	}

	/*Start write back cache mode.*/
	r = ext4_block_cache_write_back(file->mp->fs.bdev, 1);
	if (r != EOK)
		goto Finish;

	fblock_start = 0;
	fblock_count = 0;
	while (size >= block_size) {

		/* Changed by SOS: whole blocks of the request's rest. */
		while (iblk_idx < iblock_last &&
		       fblock_count < size / block_size) {
			r = ext4_write_room(&ref, iblk_idx, ifile_blocks,
					    first, &ends, &tree);
			if (r == ENOSPC) {
				rr = r;
				r = EOK;
			}
			if (r != EOK || rr != EOK || ends)
				break;
			first = false;
			if (iblk_idx < ifile_blocks) {
				r = ext4_fs_init_inode_dblk_idx(&ref, iblk_idx,
								&fblk);
				/* Changed by SOS: no block for a hole ends the
				 * write as none for the file's end does. */
				if (r == ENOSPC && !tree) {
					rr = r;
					r = EOK;
				}
				if (r == EOK && rr == EOK && !fblk)
					r = EIO;	/* never block 0 */
				if (r != EOK || rr != EOK)
					break;
			} else {
				const uint32_t here = iblk_idx;
				rr = ext4_fs_append_inode_dblk(&ref, &fblk,
							       &iblk_idx);
				if (rr == EOK && iblk_idx != here)
					r = EIO;	/* not where it writes */
				if (r != EOK)
					break;
				if (rr != EOK) {
					/* Unable to append more blocks. But
					 * some block might be allocated already
					 * */
					break;
				}
			}

			iblk_idx++;

			if (!fblock_start) {
				fblock_start = fblk;
			}

			if ((fblock_start + fblock_count) != fblk)
				break;

			fblock_count++;
		}

		/* Leave write-back mode below, also on errors. */
		if (r != EOK)
			break;

		/* Changed by SOS (lib/lwext4/SOS-CHANGES.md): none to write
		 * when the first block here was refused, or the card is full. */
		if (fblock_count)
			r = ext4_blocks_set_direct(file->mp->fs.bdev, u8_buf,
						   fblock_start, fblock_count);
		if (r != EOK)
			break;

		size -= block_size * fblock_count;
		u8_buf += block_size * fblock_count;
		file->fpos += block_size * fblock_count;

		if (wcnt)
			*wcnt += block_size * fblock_count;

		fblock_start = fblk;
		fblock_count = 1;

		if (rr != EOK) {
			/*ext4_fs_append_inode_block has failed and no
			 * more blocks might be written. But node size
			 * should be updated.*/
			r = rr;
			keep = true;
			break;
		}
		if (ends)
			break;
	}

	/*Stop write back cache mode*/
	ext4_block_cache_write_back(file->mp->fs.bdev, 0);

	/* No more blocks: keep what was written. Changed by SOS
	 * (lib/lwext4/SOS-CHANGES.md): only once it was. */
	if (keep)
		goto out_fsize;

	if (r != EOK)
		goto Finish;

	if (size && !ends)
		r = ext4_write_room(&ref, iblk_idx, ifile_blocks, first, &ends,
				    &tree);
	if (r == ENOSPC)
		goto out_fsize;
	if (r != EOK)
		goto Finish;
	if (ends)
		goto out_fsize;

	if (size) {
		if (iblk_idx < ifile_blocks) {
			r = ext4_write_part(&ref, iblk_idx, 0, u8_buf, size,
					    to_end);
			if (r == ENOSPC && !tree)
				goto out_fsize;
		} else {
			r = ext4_fs_append_inode_dblk(&ref, &fblk, &iblk_idx);
			if (r != EOK)
				/*Node size sholud be updated.*/
				goto out_fsize;
			r = ext4_block_writebytes_last(file->mp->fs.bdev,
						       fblk * block_size,
						       u8_buf, size, true);
		}
		if (r != EOK)
			goto Finish;

		file->fpos += size;

		if (wcnt)
			*wcnt += size;
	}

out_fsize:
	if (file->fpos > file->fsize) {
		file->fsize = file->fpos;
		ext4_inode_set_size(ref.inode, file->fsize);
		ref.dirty = true;
	}

	/* Everything up to fpos is written and accounted for: keep it, also
	 * when the rest did not fit (r is ENOSPC then). */
	commit = true;

Finish:
	rr = ext4_fs_put_inode_ref(&ref);
	if (r == EOK)
		r = rr;

	if (commit && rr == EOK) {
		rr = ext4_trans_stop(file->mp);
		if (rr != EOK) {
			r = rr;
			file->fpos = start;
			if (wcnt)
				*wcnt = 0;
		}
	} else {
		/* Changed by SOS: none of it counts. */
		ext4_trans_abort(file->mp);
		file->fpos = start;
		if (wcnt)
			*wcnt = 0;
	}

	EXT4_MP_UNLOCK(file->mp);
	return r;
}

int ext4_fseek(ext4_file *file, int64_t offset, uint32_t origin)
{
	switch (origin) {
	case SEEK_SET:
		if (offset < 0 || (uint64_t)offset > file->fsize)
			return EINVAL;

		file->fpos = offset;
		return EOK;
	case SEEK_CUR:
		if ((offset < 0 && (uint64_t)(-offset) > file->fpos) ||
		    (offset > 0 &&
		     (uint64_t)offset > (file->fsize - file->fpos)))
			return EINVAL;

		file->fpos += offset;
		return EOK;
	case SEEK_END:
		if (offset < 0 || (uint64_t)offset > file->fsize)
			return EINVAL;

		file->fpos = file->fsize - offset;
		return EOK;
	}
	return EINVAL;
}

uint64_t ext4_ftell(ext4_file *file)
{
	return file->fpos;
}

uint64_t ext4_fsize(ext4_file *file)
{
	return file->fsize;
}


/* Changed by SOS (lib/lwext4/SOS-CHANGES.md): `ino`, the inode the path names
 * where the caller has just looked it up (0: walk the path). */
static int ext4_trans_get_inode_ref(const char *path, uint32_t ino,
				    struct ext4_mountpoint *mp,
				    struct ext4_inode_ref *inode_ref)
{
	int r;
	ext4_file f;

	if (!ino) {
		r = ext4_generic_open2(&f, path, O_RDONLY, EXT4_DE_UNKNOWN, NULL,
				       NULL);
		if (r != EOK)
			return r;
		ino = f.inode;
	}

	/* Changed by SOS (lib/lwext4/SOS-CHANGES.md): a transaction that
	 * doesn't start ends the call before it changes anything. */
	r = ext4_trans_start(mp);
	if (r != EOK)
		return r;

	r = ext4_fs_get_inode_ref(&mp->fs, ino, inode_ref);
	if (r != EOK) {
		ext4_trans_abort(mp);
		return r;
	}

	return r;
}

static int ext4_trans_put_inode_ref(struct ext4_mountpoint *mp,
				    struct ext4_inode_ref *inode_ref)
{
	int r;

	r = ext4_fs_put_inode_ref(inode_ref);
	if (r != EOK)
		ext4_trans_abort(mp);
	else
		r = ext4_trans_stop(mp);

	return r;
}


int ext4_raw_inode_fill(const char *path, uint32_t *ret_ino,
			struct ext4_inode *inode)
{
	int r;
	ext4_file f;
	struct ext4_inode_ref inode_ref;
	struct ext4_mountpoint *mp = ext4_get_mount(path);

	if (!mp)
		return ENOENT;

	EXT4_MP_LOCK(mp);

	r = ext4_generic_open2(&f, path, O_RDONLY, EXT4_DE_UNKNOWN, NULL, NULL);
	if (r != EOK) {
		EXT4_MP_UNLOCK(mp);
		return r;
	}

	/*Load parent*/
	r = ext4_fs_get_inode_ref(&mp->fs, f.inode, &inode_ref);
	if (r != EOK) {
		EXT4_MP_UNLOCK(mp);
		return r;
	}

	if (ret_ino)
		*ret_ino = f.inode;

	memcpy(inode, inode_ref.inode, sizeof(struct ext4_inode));
	ext4_fs_put_inode_ref(&inode_ref);
	EXT4_MP_UNLOCK(mp);

	return r;
}

int ext4_inode_exist(const char *path, int type)
{
	int r;
	ext4_file f;
	struct ext4_mountpoint *mp = ext4_get_mount(path);

	if (!mp)
		return ENOENT;

	EXT4_MP_LOCK(mp);
	r = ext4_generic_open2(&f, path, O_RDONLY, type, NULL, NULL);
	EXT4_MP_UNLOCK(mp);

	return r;
}

int ext4_mode_set(const char *path, uint32_t mode)
{
	return ext4_mode_set_inode(path, 0, mode);
}

/* Changed by SOS (lib/lwext4/SOS-CHANGES.md): see ext4.h. */
int ext4_mode_set_inode(const char *path, uint32_t ino, uint32_t mode)
{
	int r;
	uint32_t orig_mode;
	struct ext4_inode_ref inode_ref;
	struct ext4_mountpoint *mp = ext4_get_mount(path);

	if (!mp)
		return ENOENT;

	if (mp->fs.read_only)
		return EROFS;

	EXT4_MP_LOCK(mp);

	r = ext4_trans_get_inode_ref(path, ino, mp, &inode_ref);
	if (r != EOK)
		goto Finish;

	orig_mode = ext4_inode_get_mode(&mp->fs.sb, inode_ref.inode);
	orig_mode &= ~0xFFF;
	orig_mode |= mode & 0xFFF;
	ext4_inode_set_mode(&mp->fs.sb, inode_ref.inode, orig_mode);

	inode_ref.dirty = true;
	r = ext4_trans_put_inode_ref(mp, &inode_ref);

	Finish:
	EXT4_MP_UNLOCK(mp);

	return r;
}

int ext4_owner_set(const char *path, uint32_t uid, uint32_t gid)
{
	return ext4_owner_set_inode(path, 0, uid, gid);
}

/* Changed by SOS (lib/lwext4/SOS-CHANGES.md): see ext4.h. */
int ext4_owner_set_inode(const char *path, uint32_t ino, uint32_t uid,
			 uint32_t gid)
{
	int r;
	struct ext4_inode_ref inode_ref;
	struct ext4_mountpoint *mp = ext4_get_mount(path);

	if (!mp)
		return ENOENT;

	if (mp->fs.read_only)
		return EROFS;

	EXT4_MP_LOCK(mp);

	r = ext4_trans_get_inode_ref(path, ino, mp, &inode_ref);
	if (r != EOK)
		goto Finish;

	ext4_inode_set_uid(inode_ref.inode, uid);
	ext4_inode_set_gid(inode_ref.inode, gid);

	inode_ref.dirty = true;
	r = ext4_trans_put_inode_ref(mp, &inode_ref);

	Finish:
	EXT4_MP_UNLOCK(mp);

	return r;
}

int ext4_mode_get(const char *path, uint32_t *mode)
{
	struct ext4_inode_ref inode_ref;
	struct ext4_mountpoint *mp = ext4_get_mount(path);
	ext4_file f;
	int r;

	if (!mp)
		return ENOENT;

	EXT4_MP_LOCK(mp);

	r = ext4_generic_open2(&f, path, O_RDONLY, EXT4_DE_UNKNOWN, NULL, NULL);
	if (r != EOK)
		goto Finish;

	r = ext4_fs_get_inode_ref(&mp->fs, f.inode, &inode_ref);
	if (r != EOK)
		goto Finish;

	*mode = ext4_inode_get_mode(&mp->fs.sb, inode_ref.inode);
	r = ext4_fs_put_inode_ref(&inode_ref);

	Finish:
	EXT4_MP_UNLOCK(mp);

	return r;
}

int ext4_owner_get(const char *path, uint32_t *uid, uint32_t *gid)
{
	struct ext4_inode_ref inode_ref;
	struct ext4_mountpoint *mp = ext4_get_mount(path);
	ext4_file f;
	int r;

	if (!mp)
		return ENOENT;

	EXT4_MP_LOCK(mp);

	r = ext4_generic_open2(&f, path, O_RDONLY, EXT4_DE_UNKNOWN, NULL, NULL);
	if (r != EOK)
		goto Finish;

	r = ext4_fs_get_inode_ref(&mp->fs, f.inode, &inode_ref);
	if (r != EOK)
		goto Finish;

	*uid = ext4_inode_get_uid(inode_ref.inode);
	*gid = ext4_inode_get_gid(inode_ref.inode);
	r = ext4_fs_put_inode_ref(&inode_ref);

	Finish:
	EXT4_MP_UNLOCK(mp);

	return r;
}

int ext4_atime_set(const char *path, struct ext4_time atime)
{
	struct ext4_inode_ref inode_ref;
	struct ext4_mountpoint *mp = ext4_get_mount(path);
	int r;

	if (!mp)
		return ENOENT;

	if (mp->fs.read_only)
		return EROFS;

	EXT4_MP_LOCK(mp);

	r = ext4_trans_get_inode_ref(path, 0, mp, &inode_ref);
	if (r != EOK)
		goto Finish;

	ext4_inode_set_access_time(&mp->fs.sb, inode_ref.inode, atime);
	inode_ref.dirty = true;
	r = ext4_trans_put_inode_ref(mp, &inode_ref);

	Finish:
	EXT4_MP_UNLOCK(mp);

	return r;
}

int ext4_mtime_set(const char *path, struct ext4_time mtime)
{
	struct ext4_inode_ref inode_ref;
	struct ext4_mountpoint *mp = ext4_get_mount(path);
	int r;

	if (!mp)
		return ENOENT;

	if (mp->fs.read_only)
		return EROFS;

	EXT4_MP_LOCK(mp);

	r = ext4_trans_get_inode_ref(path, 0, mp, &inode_ref);
	if (r != EOK)
		goto Finish;

	ext4_inode_set_modif_time(&mp->fs.sb, inode_ref.inode, mtime);
	inode_ref.dirty = true;
	r = ext4_trans_put_inode_ref(mp, &inode_ref);

	Finish:
	EXT4_MP_UNLOCK(mp);

	return r;
}

int ext4_ctime_set(const char *path, struct ext4_time ctime)
{
	struct ext4_inode_ref inode_ref;
	struct ext4_mountpoint *mp = ext4_get_mount(path);
	int r;

	if (!mp)
		return ENOENT;

	if (mp->fs.read_only)
		return EROFS;

	EXT4_MP_LOCK(mp);

	r = ext4_trans_get_inode_ref(path, 0, mp, &inode_ref);
	if (r != EOK)
		goto Finish;

	ext4_inode_set_change_inode_time(&mp->fs.sb, inode_ref.inode, ctime);
	inode_ref.dirty = true;
	r = ext4_trans_put_inode_ref(mp, &inode_ref);

	Finish:
	EXT4_MP_UNLOCK(mp);

	return r;
}

int ext4_atime_get(const char *path, struct ext4_time *atime)
{
	struct ext4_inode_ref inode_ref;
	struct ext4_mountpoint *mp = ext4_get_mount(path);
	ext4_file f;
	int r;

	if (!mp)
		return ENOENT;

	EXT4_MP_LOCK(mp);

	r = ext4_generic_open2(&f, path, O_RDONLY, EXT4_DE_UNKNOWN, NULL, NULL);
	if (r != EOK)
		goto Finish;

	r = ext4_fs_get_inode_ref(&mp->fs, f.inode, &inode_ref);
	if (r != EOK)
		goto Finish;

	*atime = ext4_inode_get_access_time(&mp->fs.sb, inode_ref.inode);
	r = ext4_fs_put_inode_ref(&inode_ref);

	Finish:
	EXT4_MP_UNLOCK(mp);

	return r;
}

int ext4_mtime_get(const char *path, struct ext4_time *mtime)
{
	struct ext4_inode_ref inode_ref;
	struct ext4_mountpoint *mp = ext4_get_mount(path);
	ext4_file f;
	int r;

	if (!mp)
		return ENOENT;

	EXT4_MP_LOCK(mp);

	r = ext4_generic_open2(&f, path, O_RDONLY, EXT4_DE_UNKNOWN, NULL, NULL);
	if (r != EOK)
		goto Finish;

	r = ext4_fs_get_inode_ref(&mp->fs, f.inode, &inode_ref);
	if (r != EOK)
		goto Finish;

	*mtime = ext4_inode_get_modif_time(&mp->fs.sb, inode_ref.inode);
	r = ext4_fs_put_inode_ref(&inode_ref);

	Finish:
	EXT4_MP_UNLOCK(mp);

	return r;
}

int ext4_ctime_get(const char *path, struct ext4_time *ctime)
{
	struct ext4_inode_ref inode_ref;
	struct ext4_mountpoint *mp = ext4_get_mount(path);
	ext4_file f;
	int r;

	if (!mp)
		return ENOENT;

	EXT4_MP_LOCK(mp);

	r = ext4_generic_open2(&f, path, O_RDONLY, EXT4_DE_UNKNOWN, NULL, NULL);
	if (r != EOK)
		goto Finish;

	r = ext4_fs_get_inode_ref(&mp->fs, f.inode, &inode_ref);
	if (r != EOK)
		goto Finish;

	*ctime = ext4_inode_get_change_inode_time(&mp->fs.sb, inode_ref.inode);
	r = ext4_fs_put_inode_ref(&inode_ref);

	Finish:
	EXT4_MP_UNLOCK(mp);

	return r;
}

static bool ext4_inode_has_crtime(struct ext4_sblock *sb,
				  struct ext4_inode *inode)
{
	return ext4_inode_get_extra_isize(sb, inode) >=
	       offsetof(struct ext4_inode, crtime) + sizeof(inode->crtime) -
	       EXT4_GOOD_OLD_INODE_SIZE;
}

int ext4_crtime_set(const char *path, struct ext4_time crtime)
{
	struct ext4_inode_ref inode_ref;
	struct ext4_mountpoint *mp = ext4_get_mount(path);
	int r;

	if (!mp)
		return ENOENT;

	if (mp->fs.read_only)
		return EROFS;

	EXT4_MP_LOCK(mp);

	r = ext4_trans_get_inode_ref(path, 0, mp, &inode_ref);
	if (r != EOK)
		goto Finish;

	if (!ext4_inode_has_crtime(&mp->fs.sb, inode_ref.inode)) {
		ext4_trans_put_inode_ref(mp, &inode_ref);
		r = ENOTSUP;
		goto Finish;
	}

	ext4_inode_set_crtime(&mp->fs.sb, inode_ref.inode, crtime);
	inode_ref.dirty = true;
	r = ext4_trans_put_inode_ref(mp, &inode_ref);

	Finish:
	EXT4_MP_UNLOCK(mp);

	return r;
}

int ext4_crtime_get(const char *path, struct ext4_time *crtime)
{
	struct ext4_inode_ref inode_ref;
	struct ext4_mountpoint *mp = ext4_get_mount(path);
	ext4_file f;
	int r;

	if (!mp)
		return ENOENT;

	EXT4_MP_LOCK(mp);

	r = ext4_generic_open2(&f, path, O_RDONLY, EXT4_DE_UNKNOWN, NULL, NULL);
	if (r != EOK)
		goto Finish;

	r = ext4_fs_get_inode_ref(&mp->fs, f.inode, &inode_ref);
	if (r != EOK)
		goto Finish;

	if (ext4_inode_has_crtime(&mp->fs.sb, inode_ref.inode)) {
		*crtime = ext4_inode_get_crtime(&mp->fs.sb, inode_ref.inode);
		r = ext4_fs_put_inode_ref(&inode_ref);
	} else {
		ext4_fs_put_inode_ref(&inode_ref);
		r = ENOTSUP;
	}

	Finish:
	EXT4_MP_UNLOCK(mp);

	return r;
}

static int ext4_fsymlink_set(ext4_file *f, const void *buf, uint32_t size)
{
	struct ext4_inode_ref ref;
	uint32_t sblock;
	ext4_fsblk_t fblock;
	uint32_t block_size;
	bool write_back = false;
	int r;

	ext4_assert(f && f->mp);

	if (!size)
		return EOK;

	r = ext4_fs_get_inode_ref(&f->mp->fs, f->inode, &ref);
	if (r != EOK)
		return r;

	/*Sync file size*/
	block_size = ext4_sb_get_block_size(&f->mp->fs.sb);
	if (size >= block_size) {
		r = EINVAL;
		goto Finish;
	}
	r = ext4_ftruncate_no_lock(f, 0);
	if (r != EOK)
		goto Finish;

	/*Start write back cache mode.*/
	r = ext4_block_cache_write_back(f->mp->fs.bdev, 1);
	if (r != EOK)
		goto Finish;
	write_back = true;

	/*If the size of symlink is smaller than 60 bytes*/
	if (size < sizeof(ref.inode->blocks)) {
		memset(ref.inode->blocks, 0, sizeof(ref.inode->blocks));
		memcpy(ref.inode->blocks, buf, size);
		ext4_inode_clear_flag(ref.inode, EXT4_INODE_FLAG_EXTENTS);
	} else {
		struct ext4_block b;

		ext4_fs_inode_blocks_init(&f->mp->fs, &ref);
		r = ext4_fs_append_inode_dblk(&ref, &fblock, &sblock);
		if (r != EOK)
			goto Finish;

		/* Zero the rest of the block: it may have been used before and
		 * the target has to be NUL terminated within the block. */
		r = ext4_trans_block_get_noread(f->mp->fs.bdev, &b, fblock);
		if (r != EOK)
			goto Finish;

		memset(b.data, 0, block_size);
		memcpy(b.data, buf, size);
		ext4_trans_set_block_dirty(b.buf);
		r = ext4_block_set(f->mp->fs.bdev, &b);
		if (r != EOK)
			goto Finish;
	}

	ext4_inode_set_size(ref.inode, size);
	ref.dirty = true;

	f->fsize = size;
	if (f->fpos > size)
		f->fpos = size;

Finish:
	/*Stop write back cache mode, also on errors*/
	if (write_back)
		ext4_block_cache_write_back(f->mp->fs.bdev, 0);

	ext4_fs_put_inode_ref(&ref);
	return r;
}

int ext4_fsymlink(const char *target, const char *path)
{
	struct ext4_mountpoint *mp = ext4_get_mount(path);
	int r;
	ext4_file f;
	int filetype;

	if (!mp)
		return ENOENT;

	if (mp->fs.read_only)
		return EROFS;

	filetype = EXT4_DE_SYMLINK;

	EXT4_MP_LOCK(mp);
	ext4_block_cache_write_back(mp->fs.bdev, 1);
	/* Changed by SOS (lib/lwext4/SOS-CHANGES.md): a transaction that
	 * doesn't start ends the call before it changes anything. */
	r = ext4_trans_start(mp);
	if (r != EOK)
		goto Finish;

	r = ext4_generic_open2(&f, path, O_RDWR | O_CREAT, filetype, NULL, NULL);
	if (r == EOK)
		r = ext4_fsymlink_set(&f, target, strlen(target));
	else
		goto Finish;

	ext4_fclose(&f);

Finish:
	if (r != EOK)
		ext4_trans_abort(mp);
	else
		r = ext4_trans_stop(mp);

	ext4_block_cache_write_back(mp->fs.bdev, 0);
	EXT4_MP_UNLOCK(mp);
	return r;
}

int ext4_readlink(const char *path, char *buf, size_t bufsize, size_t *rcnt)
{
	struct ext4_mountpoint *mp = ext4_get_mount(path);
	int r;
	ext4_file f;
	int filetype;

	if (!mp)
		return ENOENT;

	if (!buf)
		return EINVAL;

	filetype = EXT4_DE_SYMLINK;

	EXT4_MP_LOCK(mp);
	ext4_block_cache_write_back(mp->fs.bdev, 1);
	r = ext4_generic_open2(&f, path, O_RDONLY, filetype, NULL, NULL);
	if (r == EOK)
		r = ext4_fread(&f, buf, bufsize, rcnt);
	else
		goto Finish;

	ext4_fclose(&f);

Finish:
	ext4_block_cache_write_back(mp->fs.bdev, 0);
	EXT4_MP_UNLOCK(mp);
	return r;
}

static int ext4_mknod_set(ext4_file *f, uint32_t dev)
{
	struct ext4_inode_ref ref;
	int r;

	ext4_assert(f && f->mp);

	r = ext4_fs_get_inode_ref(&f->mp->fs, f->inode, &ref);
	if (r != EOK)
		return r;

	ext4_inode_set_dev(ref.inode, dev);

	ext4_inode_set_size(ref.inode, 0);
	ref.dirty = true;

	f->fsize = 0;
	f->fpos = 0;

	r = ext4_fs_put_inode_ref(&ref);
	return r;
}

int ext4_mknod(const char *path, int filetype, uint32_t dev)
{
	struct ext4_mountpoint *mp = ext4_get_mount(path);
	int r;
	ext4_file f;

	if (!mp)
		return ENOENT;

	if (mp->fs.read_only)
		return EROFS;

	/*
	 * The filetype shouldn't be normal file, directory or
	 * unknown.
	 */
	if (filetype == EXT4_DE_UNKNOWN ||
	    filetype == EXT4_DE_REG_FILE ||
	    filetype == EXT4_DE_DIR ||
	    filetype == EXT4_DE_SYMLINK)
		return EINVAL;

	/*
	 * Nor should it be any bogus value.
	 */
	if (filetype != EXT4_DE_CHRDEV &&
	    filetype != EXT4_DE_BLKDEV &&
	    filetype != EXT4_DE_FIFO &&
	    filetype != EXT4_DE_SOCK)
		return EINVAL;

	EXT4_MP_LOCK(mp);
	ext4_block_cache_write_back(mp->fs.bdev, 1);
	/* Changed by SOS (lib/lwext4/SOS-CHANGES.md): a transaction that
	 * doesn't start ends the call before it changes anything. */
	r = ext4_trans_start(mp);
	if (r != EOK)
		goto Finish;

	r = ext4_generic_open2(&f, path, O_RDWR | O_CREAT, filetype, NULL, NULL);
	if (r == EOK) {
		if (filetype == EXT4_DE_CHRDEV ||
		    filetype == EXT4_DE_BLKDEV)
			r = ext4_mknod_set(&f, dev);
	} else {
		goto Finish;
	}

	ext4_fclose(&f);

Finish:
	if (r != EOK)
		ext4_trans_abort(mp);
	else
		r = ext4_trans_stop(mp);

	ext4_block_cache_write_back(mp->fs.bdev, 0);
	EXT4_MP_UNLOCK(mp);
	return r;
}

#if CONFIG_XATTR_ENABLE
int ext4_setxattr(const char *path, const char *name, size_t name_len,
		  const void *data, size_t data_size)
{
	bool found;
	int r = EOK;
	ext4_file f;
	uint32_t inode;
	uint8_t name_index;
	const char *dissected_name = NULL;
	size_t dissected_len = 0;
	struct ext4_inode_ref inode_ref;
	struct ext4_mountpoint *mp = ext4_get_mount(path);
	if (!mp)
		return ENOENT;

	if (mp->fs.read_only)
		return EROFS;

	dissected_name = ext4_extract_xattr_name(name, name_len,
				&name_index, &dissected_len,
				&found);
	if (!found)
		return EINVAL;

	EXT4_MP_LOCK(mp);
	r = ext4_generic_open2(&f, path, O_RDONLY, EXT4_DE_UNKNOWN, NULL, NULL);
	if (r != EOK) {
		EXT4_MP_UNLOCK(mp);
		return r;
	}

	inode = f.inode;
	ext4_fclose(&f);
	/* Changed by SOS (lib/lwext4/SOS-CHANGES.md): a transaction that
	 * doesn't start ends the call before it changes anything. */
	r = ext4_trans_start(mp);
	if (r != EOK)
		goto Finish;

	r = ext4_fs_get_inode_ref(&mp->fs, inode, &inode_ref);
	if (r != EOK)
		goto Finish;

	r = ext4_xattr_set(&inode_ref, name_index, dissected_name,
			dissected_len, data, data_size);

	ext4_fs_put_inode_ref(&inode_ref);
Finish:
	if (r != EOK)
		ext4_trans_abort(mp);
	else
		r = ext4_trans_stop(mp);

	EXT4_MP_UNLOCK(mp);
	return r;
}

int ext4_getxattr(const char *path, const char *name, size_t name_len,
		  void *buf, size_t buf_size, size_t *data_size)
{
	bool found;
	int r = EOK;
	ext4_file f;
	uint32_t inode;
	uint8_t name_index;
	const char *dissected_name = NULL;
	size_t dissected_len = 0;
	struct ext4_inode_ref inode_ref;
	struct ext4_mountpoint *mp = ext4_get_mount(path);
	if (!mp)
		return ENOENT;

	dissected_name = ext4_extract_xattr_name(name, name_len,
				&name_index, &dissected_len,
				&found);
	if (!found)
		return EINVAL;

	EXT4_MP_LOCK(mp);
	r = ext4_generic_open2(&f, path, O_RDONLY, EXT4_DE_UNKNOWN, NULL, NULL);
	if (r != EOK)
		goto Finish;

	inode = f.inode;
	ext4_fclose(&f);

	r = ext4_fs_get_inode_ref(&mp->fs, inode, &inode_ref);
	if (r != EOK)
		goto Finish;

	r = ext4_xattr_get(&inode_ref, name_index, dissected_name,
				dissected_len, buf, buf_size, data_size);

	ext4_fs_put_inode_ref(&inode_ref);
Finish:
	EXT4_MP_UNLOCK(mp);
	return r;
}

int ext4_listxattr(const char *path, char *list, size_t size, size_t *ret_size)
{
	int r = EOK;
	ext4_file f;
	uint32_t inode;
	size_t list_len, list_size = 0;
	struct ext4_inode_ref inode_ref;
	struct ext4_xattr_list_entry *xattr_list = NULL,
				     *entry = NULL;
	struct ext4_mountpoint *mp = ext4_get_mount(path);
	if (!mp)
		return ENOENT;

	EXT4_MP_LOCK(mp);
	r = ext4_generic_open2(&f, path, O_RDONLY, EXT4_DE_UNKNOWN, NULL, NULL);
	if (r != EOK)
		goto Finish;
	inode = f.inode;
	ext4_fclose(&f);

	r = ext4_fs_get_inode_ref(&mp->fs, inode, &inode_ref);
	if (r != EOK)
		goto Finish;

	r = ext4_xattr_list(&inode_ref, NULL, &list_len);
	if (r == EOK && list_len) {
		xattr_list = ext4_malloc(list_len);
		if (!xattr_list) {
			ext4_fs_put_inode_ref(&inode_ref);
			r = ENOMEM;
			goto Finish;
		}
		entry = xattr_list;
		r = ext4_xattr_list(&inode_ref, entry, &list_len);
		if (r != EOK) {
			ext4_fs_put_inode_ref(&inode_ref);
			goto Finish;
		}

		for (;entry;entry = entry->next) {
			size_t prefix_len;
			const char *prefix =
				ext4_get_xattr_name_prefix(entry->name_index,
							   &prefix_len);
			if (size) {
				if (prefix_len + entry->name_len + 1 > size) {
					ext4_fs_put_inode_ref(&inode_ref);
					r = ERANGE;
					goto Finish;
				}
			}

			if (list && size) {
				memcpy(list, prefix, prefix_len);
				list += prefix_len;
				memcpy(list, entry->name,
					entry->name_len);
				list[entry->name_len] = 0;
				list += entry->name_len + 1;

				size -= prefix_len + entry->name_len + 1;
			}

			list_size += prefix_len + entry->name_len + 1;
		}
	}
	if (r == EOK && ret_size)
		*ret_size = list_size;
	ext4_fs_put_inode_ref(&inode_ref);
Finish:
	EXT4_MP_UNLOCK(mp);
	if (xattr_list)
		ext4_free(xattr_list);

	return r;

}

int ext4_removexattr(const char *path, const char *name, size_t name_len)
{
	bool found;
	int r = EOK;
	ext4_file f;
	uint32_t inode;
	uint8_t name_index;
	const char *dissected_name = NULL;
	size_t dissected_len = 0;
	struct ext4_inode_ref inode_ref;
	struct ext4_mountpoint *mp = ext4_get_mount(path);
	if (!mp)
		return ENOENT;

	if (mp->fs.read_only)
		return EROFS;

	dissected_name = ext4_extract_xattr_name(name, name_len,
						&name_index, &dissected_len,
						&found);
	if (!found)
		return EINVAL;

	EXT4_MP_LOCK(mp);
	r = ext4_generic_open2(&f, path, O_RDONLY, EXT4_DE_UNKNOWN, NULL, NULL);
	if (r != EOK) {
		EXT4_MP_UNLOCK(mp);
		return r;
	}

	inode = f.inode;
	ext4_fclose(&f);
	/* Changed by SOS (lib/lwext4/SOS-CHANGES.md): a transaction that
	 * doesn't start ends the call before it changes anything. */
	r = ext4_trans_start(mp);
	if (r != EOK)
		goto Finish;

	r = ext4_fs_get_inode_ref(&mp->fs, inode, &inode_ref);
	if (r != EOK)
		goto Finish;

	r = ext4_xattr_remove(&inode_ref, name_index, dissected_name,
			      dissected_len);

	ext4_fs_put_inode_ref(&inode_ref);
Finish:
	if (r != EOK)
		ext4_trans_abort(mp);
	else
		r = ext4_trans_stop(mp);

	EXT4_MP_UNLOCK(mp);
	return r;

}
#else
/* Extended attributes are compiled out (CONFIG_XATTR_ENABLE=0), e.g. to
 * build the library without the GPLv2 licensed ext4_xattr.c. */
int ext4_setxattr(const char *path __unused, const char *name __unused,
		  size_t name_len __unused, const void *data __unused,
		  size_t data_size __unused)
{
	return ENOTSUP;
}

int ext4_getxattr(const char *path __unused, const char *name __unused,
		  size_t name_len __unused, void *buf __unused,
		  size_t buf_size __unused, size_t *data_size __unused)
{
	return ENOTSUP;
}

int ext4_listxattr(const char *path __unused, char *list __unused,
		   size_t size __unused, size_t *ret_size __unused)
{
	return ENOTSUP;
}

int ext4_removexattr(const char *path __unused, const char *name __unused,
		     size_t name_len __unused)
{
	return ENOTSUP;
}
#endif

/*********************************DIRECTORY OPERATION************************/

int ext4_dir_rm(const char *path)
{
	int r;
	int len;
	ext4_file f;

	struct ext4_mountpoint *mp = ext4_get_mount(path);
	struct ext4_inode_ref act;
	struct ext4_inode_ref child;
	struct ext4_dir_iter it;

	uint32_t name_off;
	uint32_t inode_up;
	uint32_t inode_current;
	uint32_t depth = 1;

	bool has_children;
	bool is_goal;
	bool dir_end;
	bool last_link;

	if (!mp)
		return ENOENT;

	if (mp->fs.read_only)
		return EROFS;

	EXT4_MP_LOCK(mp);

	struct ext4_fs *const fs = &mp->fs;

	/*Check if exist.*/
	r = ext4_generic_open(&f, path, "r", false, &inode_up, &name_off,
			      NULL);
	if (r != EOK) {
		EXT4_MP_UNLOCK(mp);
		return r;
	}

	path += name_off;
	len = ext4_path_check(path, &is_goal);
	inode_current = f.inode;

	/* Changed by SOS (lib/lwext4/SOS-CHANGES.md): only an empty directory
	 * is removed, so the walk below never goes down. */
	r = ext4_fs_get_inode_ref(fs, inode_current, &act);
	if (r == EOK) {
		r = ext4_has_children(&has_children, &act);
		if (r == EOK && has_children)
			r = ENOTEMPTY;
		if (r == EOK)
			r = ext4_fs_put_inode_ref(&act);
		else
			ext4_fs_put_inode_ref(&act);
	}
	if (r != EOK) {
		EXT4_MP_UNLOCK(mp);
		return r;
	}

	ext4_block_cache_write_back(mp->fs.bdev, 1);

	do {

		uint64_t act_curr_pos = 0;
		has_children = false;
		dir_end = false;

		while (r == EOK && !has_children && !dir_end) {

			/*Load directory node.*/
			r = ext4_fs_get_inode_ref(fs, inode_current, &act);
			if (r != EOK) {
				break;
			}

			/*Initialize iterator.*/
			r = ext4_dir_iterator_init(&it, &act, act_curr_pos);
			if (r != EOK) {
				ext4_fs_put_inode_ref(&act);
				break;
			}

			if (!it.curr) {
				dir_end = true;
				goto End;
			}

			/* Changed by SOS (lib/lwext4/SOS-CHANGES.md): a
			 * transaction that doesn't start ends the call before
			 * it changes anything. */
			r = ext4_trans_start(mp);
			if (r != EOK)
				goto End;

			/* Changed by SOS (lib/lwext4/SOS-CHANGES.md): the
			 * directory above is the one the path led through. */

			/*If directory or file entry,  but not "." ".." entry*/
			if (!ext4_is_dots(it.curr->name, it.curr->name_len)) {

				/*Get child inode reference do unlink
				 * directory/file.*/
				uint32_t cinode;
				uint32_t inode_type;
				cinode = ext4_dir_en_get_inode(it.curr);
				r = ext4_fs_get_inode_ref(fs, cinode, &child);
				if (r != EOK)
					goto End;

				/*If directory with no leaf children*/
				r = ext4_has_children(&has_children, &child);
				if (r != EOK) {
					ext4_fs_put_inode_ref(&child);
					goto End;
				}

				if (has_children) {
					/*Has directory children. Go into this
					 * directory.*/
					inode_up = inode_current;
					inode_current = cinode;
					depth++;
					ext4_fs_put_inode_ref(&child);
					goto End;
				}
				inode_type = ext4_inode_type(&mp->fs.sb,
						child.inode);

				/* A file with names outside of the tree (hard
				 * links) only loses this name. */
				last_link = inode_type ==
						EXT4_INODE_MODE_DIRECTORY ||
					    ext4_inode_get_links_cnt(
						child.inode) <= 1;

				/* Truncate */
				if (inode_type == EXT4_INODE_MODE_DIRECTORY)
					r = ext4_trunc_dir(mp, &act, &child);
				else if (last_link)
					r = ext4_trunc_inode(mp, child.index, 0);

				if (r != EOK) {
					ext4_fs_put_inode_ref(&child);
					goto End;
				}

				/*No children in child directory or file. Just
				 * unlink.*/
				r = ext4_unlink(f.mp, &act, &child,
						(char *)it.curr->name,
						it.curr->name_len);
				if (r != EOK) {
					ext4_fs_put_inode_ref(&child);
					goto End;
				}

				/* Changed by SOS (lib/lwext4/SOS-CHANGES.md):
				 * the unlink finds the entry by name, so in a
				 * damaged directory it can clear another one
				 * and leave this one, and the walk would come
				 * back to it for ever, freeing the inode each
				 * time. The removed entry's inode is zero in
				 * the shared cached block. */
				if (ext4_dir_en_get_inode(it.curr)) {
					r = EIO;
					ext4_fs_put_inode_ref(&child);
					goto End;
				}

				if (last_link) {
					ext4_inode_set_del_time(child.inode,
								-1L);
					ext4_inode_set_links_cnt(child.inode,
								 0);
					child.dirty = true;

					r = ext4_fs_free_inode(&child);
					if (r != EOK) {
						ext4_fs_put_inode_ref(&child);
						goto End;
					}
				}

				r = ext4_fs_put_inode_ref(&child);
				if (r != EOK)
					goto End;

			}

			r = ext4_dir_iterator_next(&it);
			if (r != EOK)
				goto End;

			act_curr_pos = it.curr_off;
End:
			ext4_dir_iterator_fini(&it);
			if (r == EOK)
				r = ext4_fs_put_inode_ref(&act);
			else
				ext4_fs_put_inode_ref(&act);

			if (r != EOK)
				ext4_trans_abort(mp);
			else
				r = ext4_trans_stop(mp);
		}

		if (dir_end) {
			/*Directory iterator reached last entry*/
			depth--;
			if (depth)
				inode_current = inode_up;

		}

		if (r != EOK)
			break;

	} while (depth);

	/*Last unlink*/
	if (r == EOK && !depth) {
		/*Load parent.*/
		struct ext4_inode_ref parent;
		r = ext4_fs_get_inode_ref(&f.mp->fs, inode_up,
				&parent);
		if (r != EOK)
			goto Finish;
		r = ext4_fs_get_inode_ref(&f.mp->fs, inode_current,
				&act);
		if (r != EOK) {
			ext4_fs_put_inode_ref(&parent);
			goto Finish;
		}

		/* Changed by SOS (lib/lwext4/SOS-CHANGES.md): a transaction that
		 * doesn't start ends the call before it changes anything. */
		r = ext4_trans_start(mp);
		if (r != EOK) {
			ext4_fs_put_inode_ref(&parent);
			ext4_fs_put_inode_ref(&act);
			goto Finish;
		}

		/* In this place all directories should be
		 * unlinked.
		 * Last unlink from root of current directory*/
		r = ext4_unlink(f.mp, &parent, &act,
				(char *)path, len);
		if (r != EOK) {
			ext4_fs_put_inode_ref(&parent);
			ext4_fs_put_inode_ref(&act);
			goto Finish;
		}

		if (ext4_inode_get_links_cnt(act.inode) == 2) {
			ext4_inode_set_del_time(act.inode, -1L);
			ext4_inode_set_links_cnt(act.inode, 0);
			act.dirty = true;
			/*Truncate*/
			r = ext4_trunc_dir(mp, &parent, &act);
			if (r != EOK) {
				ext4_fs_put_inode_ref(&parent);
				ext4_fs_put_inode_ref(&act);
				goto Finish;
			}

			r = ext4_fs_free_inode(&act);
			if (r != EOK) {
				ext4_fs_put_inode_ref(&parent);
				ext4_fs_put_inode_ref(&act);
				goto Finish;
			}
		}

		r = ext4_fs_put_inode_ref(&parent);
		if (r != EOK)
			goto Finish;

		r = ext4_fs_put_inode_ref(&act);
	Finish:
		if (r != EOK)
			ext4_trans_abort(mp);
		else
			r = ext4_trans_stop(mp);
	}

	ext4_block_cache_write_back(mp->fs.bdev, 0);
	EXT4_MP_UNLOCK(mp);

	return r;
}

/* Changed by SOS (lib/lwext4/SOS-CHANGES.md): see ext4.h. */
int ext4_dir_cut(const char *mount_point, uint32_t index, bool *more)
{
	*more = false;
	struct ext4_mountpoint *mp = ext4_get_mount(mount_point);
	if (!mp)
		return ENOENT;
	if (mp->fs.read_only)
		return EROFS;

	EXT4_MP_LOCK(mp);
	struct ext4_sblock *sb = &mp->fs.sb;
	uint64_t keep = (uint64_t)EXT4_DIR_DX_INIT_BCNT *
			ext4_sb_get_block_size(sb);
	struct ext4_inode_ref dir;
	int r = ext4_trans_start(mp);
	if (r != EOK)
		goto Unlock;
	r = ext4_fs_get_inode_ref(&mp->fs, index, &dir);
	if (r != EOK)
		goto Finish;
	uint64_t size = ext4_inode_get_size(sb, dir.inode);
	uint64_t step = keep;
	if (!ext4_inode_is_type(sb, dir.inode, EXT4_INODE_MODE_DIRECTORY))
		r = ENOTDIR;
	else if (size > keep)
		r = ext4_fs_truncate_step(&dir, keep, &step);
	if (r == EOK && size > keep) {
		/* Without the index each block is a list of entries by itself,
		 * the index's own too, so that what is left is a whole, empty
		 * directory. */
		ext4_inode_clear_flag(dir.inode, EXT4_INODE_FLAG_INDEX);
		dir.dirty = true;
		r = ext4_fs_truncate_inode(&dir, step);
		*more = step > keep;
	}
	int put = ext4_fs_put_inode_ref(&dir);
	if (r == EOK)
		r = put;
Finish:
	if (r != EOK)
		ext4_trans_abort(mp);
	else
		r = ext4_trans_stop(mp);
Unlock:
	EXT4_MP_UNLOCK(mp);
	return r;
}

int ext4_dir_mv(const char *path, const char *new_path)
{
	return ext4_frename(path, new_path);
}

int ext4_dir_mk(const char *path)
{
	return ext4_dir_mk_owned(path, NULL);
}

/* Changed by SOS (lib/lwext4/SOS-CHANGES.md): see ext4.h. */
int ext4_dir_mk_owned(const char *path, const struct ext4_inode_owner *owner)
{
	int r;
	ext4_file f;
	struct ext4_mountpoint *mp = ext4_get_mount(path);

	if (!mp)
		return ENOENT;

	if (mp->fs.read_only)
		return EROFS;

	EXT4_MP_LOCK(mp);

	/*Check if exist.*/
	r = ext4_generic_open(&f, path, "r", false, 0, 0, NULL);
	if (r == EOK)
		goto Finish;

	/*Create new directory.*/
	r = ext4_generic_open(&f, path, "w", false, 0, 0, owner);

Finish:
	EXT4_MP_UNLOCK(mp);
	return r;
}

int ext4_dir_open(ext4_dir *dir, const char *path)
{
	struct ext4_mountpoint *mp = ext4_get_mount(path);
	int r;

	if (!mp)
		return ENOENT;

	EXT4_MP_LOCK(mp);
	r = ext4_generic_open(&dir->f, path, "r", false, 0, 0, NULL);
	dir->next_off = 0;
	EXT4_MP_UNLOCK(mp);
	return r;
}

int ext4_dir_close(ext4_dir *dir)
{
    return ext4_fclose(&dir->f);
}

const ext4_direntry *ext4_dir_entry_next(ext4_dir *dir)
{
#define EXT4_DIR_ENTRY_OFFSET_TERM (uint64_t)(-1)

	int r;
	uint16_t name_length;
	ext4_direntry *de = 0;
	struct ext4_inode_ref dir_inode;
	struct ext4_dir_iter it;

	EXT4_MP_LOCK(dir->f.mp);

	if (dir->next_off == EXT4_DIR_ENTRY_OFFSET_TERM) {
		EXT4_MP_UNLOCK(dir->f.mp);
		return 0;
	}

	r = ext4_fs_get_inode_ref(&dir->f.mp->fs, dir->f.inode, &dir_inode);
	if (r != EOK) {
		goto Finish;
	}

	r = ext4_dir_iterator_init(&it, &dir_inode, dir->next_off);
	if (r != EOK || !it.curr) {
		/* Corrupted entry or no entry at all (e.g. empty directory):
		 * either way, there is nothing more to return. */
		dir->next_off = EXT4_DIR_ENTRY_OFFSET_TERM;
		ext4_fs_put_inode_ref(&dir_inode);
		goto Finish;
	}

	memset(&dir->de.name, 0, sizeof(dir->de.name));
	name_length = ext4_dir_en_get_name_len(&dir->f.mp->fs.sb,
					       it.curr);
	memcpy(&dir->de.name, it.curr->name, name_length);

	/* Directly copying the content isn't safe for Big-endian targets*/
	dir->de.inode = ext4_dir_en_get_inode(it.curr);
	dir->de.entry_length = ext4_dir_en_get_entry_len(it.curr);
	dir->de.name_length = name_length;
	dir->de.inode_type = ext4_dir_en_get_inode_type(&dir->f.mp->fs.sb,
						      it.curr);

	de = &dir->de;

	ext4_dir_iterator_next(&it);

	dir->next_off = it.curr ? it.curr_off : EXT4_DIR_ENTRY_OFFSET_TERM;

	ext4_dir_iterator_fini(&it);
	ext4_fs_put_inode_ref(&dir_inode);

Finish:
	EXT4_MP_UNLOCK(dir->f.mp);
	return de;
}

void ext4_dir_entry_rewind(ext4_dir *dir)
{
	dir->next_off = 0;
}

/* Changed by SOS (lib/lwext4/SOS-CHANGES.md): include/ext4.h's accessors. */
struct ext4_fs *ext4_mount_fs(const char *mount_point)
{
	struct ext4_mountpoint *mp = ext4_get_mount(mount_point);
	return mp && mp->mounted ? &mp->fs : NULL;
}

int ext4_inode_generation(const char *mount_point, uint32_t ino,
			  uint32_t *gen)
{
	struct ext4_mountpoint *mp = ext4_get_mount(mount_point);
	struct ext4_inode_ref ref;
	int r;

	if (!mp)
		return ENOENT;
	EXT4_MP_LOCK(mp);
	r = ext4_fs_get_inode_ref(&mp->fs, ino, &ref);
	if (r == EOK) {
		*gen = ext4_inode_get_generation(ref.inode);
		r = ext4_fs_put_inode_ref(&ref);
	}
	EXT4_MP_UNLOCK(mp);
	return r;
}

int ext4_inode_mtime_set(const char *mount_point, uint32_t ino,
			 struct ext4_time mtime)
{
	return ext4_inode_stamp(mount_point, ino, mtime, EXT4_STAMP_MTIME);
}

int ext4_inode_stamp(const char *mount_point, uint32_t ino,
		     struct ext4_time mtime, uint32_t what)
{
	struct ext4_mountpoint *mp = ext4_get_mount(mount_point);
	struct ext4_inode_ref ref;
	int r;

	if (!mp)
		return ENOENT;
	if (mp->fs.read_only)
		return EROFS;
	EXT4_MP_LOCK(mp);
	r = ext4_trans_start(mp);
	if (r == EOK) {
		r = ext4_fs_get_inode_ref(&mp->fs, ino, &ref);
		if (r != EOK) {
			ext4_trans_abort(mp);
		} else {
			if (what & EXT4_STAMP_MTIME) {
				ext4_inode_set_modif_time(&mp->fs.sb, ref.inode,
							  mtime);
				ext4_inode_set_change_inode_time(&mp->fs.sb,
					ref.inode,
					ext4_time_hook ? ext4_time_hook() : mtime);
			}
			if (what & EXT4_STAMP_MODE) {
				uint32_t mode = ext4_inode_get_mode(&mp->fs.sb,
								    ref.inode);
				ext4_inode_set_mode(&mp->fs.sb, ref.inode,
					(mode & ~0xFFFu) | (what & 0xFFFu));
			}
			ref.dirty = true;
			r = ext4_trans_put_inode_ref(mp, &ref);
		}
	}
	EXT4_MP_UNLOCK(mp);
	return r;
}

int ext4_dir_entry_at(const char *mount_point, uint32_t dir_ino, uint64_t *off,
		      uint32_t *ino, uint8_t *type, char name[256])
{
	struct ext4_mountpoint *mp = ext4_get_mount(mount_point);
	struct ext4_inode_ref ref;
	struct ext4_dir_iter it;
	uint32_t bs;
	int r;

	if (!mp)
		return ENOENT;
	EXT4_MP_LOCK(mp);
	r = ext4_fs_get_inode_ref(&mp->fs, dir_ino, &ref);
	if (r != EOK)
		goto Unlock;
	if (!ext4_inode_is_type(&mp->fs.sb, ref.inode,
				EXT4_INODE_MODE_DIRECTORY)) {
		r = ENOTDIR;
		goto Put;
	}

	/* From the start of the offset's block: an entry removed since the
	 * offset was given is merged into the one before it, so the offset
	 * may now fall inside a record. Linux's readdir does the same. */
	bs = ext4_sb_get_block_size(&mp->fs.sb);
	r = ext4_dir_iterator_init(&it, &ref, *off - *off % bs);
	while (r == EOK && it.curr &&
	       (it.curr_off < *off || !ext4_dir_en_get_inode(it.curr)))
		r = ext4_dir_iterator_next(&it);
	if (r == EOK && !it.curr)
		r = ENOENT;
	if (r == EOK) {
		uint16_t len = ext4_dir_en_get_name_len(&mp->fs.sb, it.curr);
		if (len > 255) {
			r = EIO;	/* a damaged entry */
			goto Fini;
		}
		memcpy(name, it.curr->name, len);
		name[len] = 0;
		*ino = ext4_dir_en_get_inode(it.curr);
		*type = ext4_dir_en_get_inode_type(&mp->fs.sb, it.curr);
		*off = it.curr_off + ext4_dir_en_get_entry_len(it.curr);
	}
Fini:
	ext4_dir_iterator_fini(&it);
Put:
	if (r == EOK)
		r = ext4_fs_put_inode_ref(&ref);
	else
		ext4_fs_put_inode_ref(&ref);
Unlock:
	EXT4_MP_UNLOCK(mp);
	return r;
}

/* Changed by SOS (lib/lwext4/SOS-CHANGES.md): see ext4.h. */
int ext4_dir_is_empty(const char *mount_point, uint32_t dir_ino, uint64_t *pos,
		      bool *empty)
{
	struct ext4_mountpoint *mp = ext4_get_mount(mount_point);
	struct ext4_inode_ref ref;
	bool has_children = true;
	int r;

	*empty = false;
	if (!mp)
		return ENOENT;
	EXT4_MP_LOCK(mp);
	r = ext4_fs_get_inode_ref(&mp->fs, dir_ino, &ref);
	if (r != EOK)
		goto Unlock;
	if (!ext4_inode_is_type(&mp->fs.sb, ref.inode,
				EXT4_INODE_MODE_DIRECTORY))
		r = ENOTDIR;
	else
		r = ext4_has_children_from(&has_children, &ref, pos,
					   EXT4_DIR_EMPTY_BLOCKS);
	if (r == EOK)
		r = ext4_fs_put_inode_ref(&ref);
	else
		ext4_fs_put_inode_ref(&ref);
	if (r == EOK)
		*empty = !has_children;
Unlock:
	EXT4_MP_UNLOCK(mp);
	return r;
}

/* Changed by SOS (lib/lwext4/SOS-CHANGES.md): a listing in hash order. */
int ext4_dir_entry_after(const char *mount_point, uint32_t dir_ino, bool first,
			 uint32_t *major, uint32_t *minor, uint32_t *ino,
			 uint8_t *type, char name[256])
{
	struct ext4_mountpoint *mp = ext4_get_mount(mount_point);
	struct ext4_inode_ref ref;
	int r;

	if (!mp)
		return ENOENT;
	EXT4_MP_LOCK(mp);
	r = ext4_fs_get_inode_ref(&mp->fs, dir_ino, &ref);
	if (r != EOK)
		goto Unlock;
	if (!ext4_inode_is_type(&mp->fs.sb, ref.inode,
				EXT4_INODE_MODE_DIRECTORY))
		r = ENOTDIR;
	else
		r = ext4_dir_entry_after_key(&ref, first, major, minor, ino,
					     type, name);
	if (r == EOK || r == ENOENT) {
		int r2 = ext4_fs_put_inode_ref(&ref);
		if (r2 != EOK)
			r = r2;
	} else {
		ext4_fs_put_inode_ref(&ref);
	}
Unlock:
	EXT4_MP_UNLOCK(mp);
	return r;
}

/**
 * @}
 */
