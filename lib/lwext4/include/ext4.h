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
 * @brief Ext4 high level operations (files, directories, mount points...).
 *        Client has to include only this file.
 */

#ifndef EXT4_H_
#define EXT4_H_

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>
#include <stddef.h>

#include <ext4_config.h>
#include <ext4_types.h>
#include <ext4_errno.h>
#include <ext4_oflags.h>
#include <ext4_debug.h>

#include <ext4_blockdev.h>

/********************************OS LOCK INFERFACE***************************/

/**@brief   OS dependent lock interface.*/
struct ext4_lock {

	/**@brief   Lock access to mount point.*/
	void (*lock)(void);

	/**@brief   Unlock access to mount point.*/
	void (*unlock)(void);
};

/********************************FILE DESCRIPTOR*****************************/

/**@brief   File descriptor. */
typedef struct ext4_file {

	/**@brief   Mount point handle.*/
	struct ext4_mountpoint *mp;

	/**@brief   File inode id.*/
	uint32_t inode;

	/**@brief   Open flags.*/
	uint32_t flags;

	/**@brief   File size.*/
	uint64_t fsize;

	/**@brief   Actual file position.*/
	uint64_t fpos;
} ext4_file;

/*****************************DIRECTORY DESCRIPTOR***************************/

/**@brief   Directory entry descriptor. */
typedef struct ext4_direntry {
	uint32_t inode;
	uint16_t entry_length;
	uint8_t name_length;
	uint8_t inode_type;
	uint8_t name[255];
} ext4_direntry;

/**@brief   Directory descriptor. */
typedef struct ext4_dir {
	/**@brief   File descriptor.*/
	ext4_file f;
	/**@brief   Current directory entry.*/
	ext4_direntry de;
	/**@brief   Next entry offset.*/
	uint64_t next_off;
} ext4_dir;

/* Changed by SOS (lib/lwext4/SOS-CHANGES.md): called at the start of every
 * journalled transaction, before anything is changed; a result other than EOK
 * (ENOMEM) refuses the transaction, and the call that started it returns it.
 * SOS's allocator budget refuses here while it can't leave room for a whole
 * transaction (docs/design/ext4.md §12, 33). NULL: none. */
extern int (*ext4_trans_start_hook)(void);

/* Changed by SOS (lib/lwext4/SOS-CHANGES.md): called before a call that
 * doesn't join commits the group left open; a result other than EOK
 * (ENOMEM) refuses the call, and the group stays open. NULL: none. */
extern int (*ext4_trans_group_hook)(void);

/* Changed by SOS (lib/lwext4/SOS-CHANGES.md): asked by ext4_fwrite() before
 * each block it allocates: does the transaction have room for one more, whose
 * extent may take `tree` new blocks of the file's extent tree? False ends the
 * call there: EOK with fewer bytes written than asked for, and the caller
 * writes the rest in a call of its own; or ENOMEM, with nothing changed, when
 * it is the call's first block. `first`: it is. NULL: always. */
extern bool (*ext4_write_room_hook)(bool first, uint32_t tree);

/* Changed by SOS (lib/lwext4/SOS-CHANGES.md): a transaction held open across
 * calls, a group (docs/design/ext4.md §16). Every writing call here starts a
 * transaction and stops it. While the hold is on, a start joins the transaction
 * left open (or starts one) and a stop leaves it open. A start made with the
 * hold off commits the one left open before starting its own. An abort under
 * the hold drops the whole group if the call changed a block, and leaves the
 * group as it was if it didn't.
 * ext4_trans_hold(): the hold, on or off; the caller sets it around one call.
 * ext4_trans_group_blocks(): the blocks the group holds; -1 when none is open.
 * ext4_trans_group_commit(): commits it now; EOK when none is open.
 * ext4_trans_group_abort(): drops it, as a failed call's transaction. */
void ext4_trans_hold(const char *mount_point, bool on);
int ext4_trans_group_blocks(const char *mount_point);
int ext4_trans_group_commit(const char *mount_point);
void ext4_trans_group_abort(const char *mount_point);

/* Changed by SOS (lib/lwext4/SOS-CHANGES.md): drops the clean blocks nothing
 * holds from the cache (ext4_bcache_trim()); the number dropped. The
 * budget's reserve is asked for after this (docs/design/ext4.md §12, 33). */
size_t ext4_cache_trim(const char *mount_point, bool write_home);

/* Changed by SOS (lib/lwext4/SOS-CHANGES.md): while the device refuses writes,
 * the whole cache emptied, unwritten, as the first read that needs room
 * empties it (ext4_block_cache_shake()). Nothing otherwise, or once done. */
void ext4_cache_drain(const char *mount_point);

/********************************MOUNT OPERATIONS****************************/

/**@brief   Register block device.
 *
 * @param   bd Block device.
 * @param   dev_name Block device name.
 *
 * @return  Standard error code.*/
int ext4_device_register(struct ext4_blockdev *bd,
			 const char *dev_name);

/**@brief   Un-register block device.
 *
 * @param   dev_name Block device name.
 *
 * @return  Standard error code.*/
int ext4_device_unregister(const char *dev_name);

/**@brief   Un-register all block devices.
 *
 * @return  Standard error code.*/
int ext4_device_unregister_all(void);

/**@brief   Mount a block device with EXT4 partition to the mount point.
 *
 * @param   dev_name Block device name (@ref ext4_device_register).
 * @param   mount_point Mount point, for example:
 *          -   /
 *          -   /my_partition/
 *          -   /my_second_partition/
 * @param   read_only mount as read-only mode.
 *
 * @return Standard error code */
int ext4_mount(const char *dev_name,
	       const char *mount_point,
	       bool read_only);

/**@brief   Umount operation. Changed by SOS (lib/lwext4/SOS-CHANGES.md): the
 *          volume is let go whatever the result; an error says that not
 *          everything was written.
 *
 * @param   mount_point Mount point.
 *
 * @return  Standard error code */
int ext4_umount(const char *mount_point);

/* Changed by SOS (lib/lwext4/SOS-CHANGES.md): lets a mount go with no I/O
 * but the device's close: no journal stop, no cache flush, no superblock.
 * The journal's state and the cache are freed, dirty blocks lost; a journal
 * that was running keeps its needs-recovery flag on the card, so the next
 * mount replays the log. For a mount whose state is in doubt (a journal
 * error, an allocation failure inside a transaction: docs/design/ext4.md
 * §12, 32 and 34), also after a failed ext4_journal_stop(). */
int ext4_umount_drop(const char *mount_point);

/**@brief   Starts journaling. Journaling start/stop functions are transparent
 *          and might be used on filesystems without journaling support.
 * @warning Usage:
 *              ext4_mount("sda1", "/");
 *              ext4_journal_start("/");
 *
 *              //File operations here...
 *
 *              ext4_journal_stop("/");
 *              ext4_umount("/");
 * @param   mount_point Mount point.
 *
 * @return  Standard error code. */
int ext4_journal_start(const char *mount_point);

/**@brief   Stops journaling. Journaling start/stop functions are transparent
 *          and might be used on filesystems without journaling support.
 *
 * @param   mount_point Mount point name.
 *
 * @return  Standard error code. */
int ext4_journal_stop(const char *mount_point);

/**@brief   Journal recovery.
 * @warning Must be called after @ref ext4_mount.
 *
 * @param   mount_point Mount point.
 *
 * @return Standard error code. */
int ext4_recover(const char *mount_point);

/**@brief   Some of the filesystem stats. */
struct ext4_mount_stats {
	uint32_t inodes_count;
	uint32_t free_inodes_count;
	uint64_t blocks_count;
	uint64_t free_blocks_count;

	uint32_t block_size;
	uint32_t block_group_count;
	uint32_t blocks_per_group;
	uint32_t inodes_per_group;

	char volume_name[16];
};

/**@brief   Get file mount point stats.
 *
 * @param   mount_point Mount point.
 * @param   stats Filesystem stats.
 *
 * @return Standard error code. */
int ext4_mount_point_stats(const char *mount_point,
			   struct ext4_mount_stats *stats);

/**@brief   Setup OS lock routines.
 *
 * @param   mount_point Mount point.
 * @param   locks  Lock and unlock functions
 *
 * @return Standard error code. */
int ext4_mount_setup_locks(const char *mount_point,
			   const struct ext4_lock *locks);

/**@brief   Acquire the filesystem superblock pointer of a mp.
 *
 * @param   mount_point Mount point.
 * @param   sb Superblock handle
 *
 * @return Standard error code. */
int ext4_get_sblock(const char *mount_point, struct ext4_sblock **sb);

/**@brief   Enable/disable write back cache mode.
 * @warning Default model of cache is write trough. It means that when You do:
 *
 *          ext4_fopen(...);
 *          ext4_fwrite(...);
 *                           < --- data is flushed to physical drive
 *
 *          When you do:
 *          ext4_cache_write_back(..., 1);
 *          ext4_fopen(...);
 *          ext4_fwrite(...);
 *                           < --- metadata (inodes, bitmaps, directories)
 *                                 is NOT flushed to physical drive; the
 *                                 file data written by ext4_fwrite is not
 *                                 cached and is always written directly
 *          ext4_cache_write_back(..., 0);
 *                           < --- when write back mode is disabled all
 *                                 cache data will be flushed
 * To enable write back mode permanently just call this function
 * once after ext4_mount (and disable before ext4_umount).
 *
 * Some of the function use write back cache mode internally.
 * If you enable write back mode twice you have to disable it twice
 * to flush all data:
 *
 *      ext4_cache_write_back(..., 1);
 *      ext4_cache_write_back(..., 1);
 *
 *      ext4_cache_write_back(..., 0);
 *      ext4_cache_write_back(..., 0);
 *
 * Write back mode is useful when you want to create a lot of empty
 * files/directories.
 *
 * @param   path Mount point.
 * @param   on Enable/disable cache writeback mode.
 *
 * @return Standard error code. */
int ext4_cache_write_back(const char *path, bool on);


/**@brief   Force cache flush.
 *
 * @param   path Mount point.
 *
 * @return  Standard error code. */
int ext4_cache_flush(const char *path);

/********************************FILE OPERATIONS*****************************/

/**@brief   Added by SOS (lib/lwext4/SOS-CHANGES.md): where a call may begin
 *          to walk its path: at the directory the last name is in, which the
 *          caller has just found itself, and still in that place. The
 *          ..._from() calls take one (NULL: from the root, as the calls
 *          without it); a start that isn't a directory in use is EIO. */
struct ext4_walk_from {
	uint32_t dir;	/**< The directory's inode */
	uint32_t name;	/**< The last name's offset in the path */
};

/**@brief   Remove file by path.
 *
 * @param   path Path to file. Directories are removed with ext4_dir_rm.
 *
 * @return  Standard error code (EISDIR if @p path is a directory). */
int ext4_fremove(const char *path);

/**@brief   Added by SOS: ext4_fremove(), see struct ext4_walk_from. */
int ext4_fremove_from(const char *path, const struct ext4_walk_from *from);

/**@brief   Create a hardlink for a file.
 *
 * @param   path Path to file.
 * @param   hardlink_path Path of hardlink.
 *
 * @return  Standard error code. */
int ext4_flink(const char *path, const char *hardlink_path);

/**@brief Rename file.
 * @param path Source.
 * @param new_path Destination.
 * @return  Standard error code. */
int ext4_frename(const char *path, const char *new_path);

/**@brief   Added by SOS: ext4_frename(), see struct ext4_walk_from. For a
 *          directory `new_from` isn't used: the walk to its new name is what
 *          finds that it would go into itself. */
int ext4_frename_from(const char *path, const char *new_path,
		      const struct ext4_walk_from *from,
		      const struct ext4_walk_from *new_from);

/**@brief   Rename a file over another: in one transaction, the file at
 *          new_path (if any) moves to displaced, and path takes its
 *          place. Only files, not directories. Changed by SOS
 *          (lib/lwext4/SOS-CHANGES.md): upstream has no replace.
 *
 * @param   path       the file to rename
 * @param   new_path   its new name, where a file may already be
 * @param   displaced  where that file goes; must not exist; the caller
 *                     removes it afterwards
 *
 * @return  standard error code */
int ext4_frename_replace(const char *path, const char *new_path,
			 const char *displaced);

/**@brief   File open function.
 *
 * @param   file  File handle.
 * @param   path  File path, has to start from mount point:/my_partition/file.
 * @param   flags File open flags.
 *  |---------------------------------------------------------------|
 *  |   r or rb                 O_RDONLY                            |
 *  |---------------------------------------------------------------|
 *  |   w or wb                 O_WRONLY|O_CREAT|O_TRUNC            |
 *  |---------------------------------------------------------------|
 *  |   a or ab                 O_WRONLY|O_CREAT|O_APPEND           |
 *  |---------------------------------------------------------------|
 *  |   r+ or rb+ or r+b        O_RDWR                              |
 *  |---------------------------------------------------------------|
 *  |   w+ or wb+ or w+b        O_RDWR|O_CREAT|O_TRUNC              |
 *  |---------------------------------------------------------------|
 *  |   a+ or ab+ or a+b        O_RDWR|O_CREAT|O_APPEND             |
 *  |---------------------------------------------------------------|
 *
 * @return  Standard error code.*/
int ext4_fopen(ext4_file *file, const char *path, const char *flags);

/**@brief   Alternate file open function.
 *
 * @param   file  File handle.
 * @param   path  File path, has to start from mount point:/my_partition/file.
 * @param   flags File open flags.
 *
 * @return  Standard error code.*/
int ext4_fopen2(ext4_file *file, const char *path, int flags);

struct ext4_inode_owner;	/* Changed by SOS: ext4_fs.h */

/**@brief   Changed by SOS (lib/lwext4/SOS-CHANGES.md): ext4_fopen2(), where
 *          a create gives the new inode `owner`'s uid, gid and permission
 *          bits in the transaction that makes it (NULL: as ext4_fopen2()).
 *
 * @return  Standard error code.*/
int ext4_fopen_owned(ext4_file *file, const char *path, int flags,
		     const struct ext4_inode_owner *owner);

/**@brief   Added by SOS: ext4_fopen_owned(), see struct ext4_walk_from. */
int ext4_fopen_from(ext4_file *file, const char *path, int flags,
		    const struct ext4_inode_owner *owner,
		    const struct ext4_walk_from *from);

/**@brief   Added by SOS (lib/lwext4/SOS-CHANGES.md): opens the file with
 *          inode `ino`, which the caller has just looked up, without walking
 *          its path. The caller knows that it is a regular file in use.
 *
 * @param   mount_point The mount point it is under.
 * @param   flags       As ext4_fopen2()'s; O_CREAT, O_TRUNC and O_APPEND are
 *                      EINVAL.
 *
 * @return  Standard error code.*/
int ext4_fopen_inode(ext4_file *file, const char *mount_point, uint32_t ino,
		     int flags);

/**@brief   File close function.
 *
 * @param   file File handle.
 *
 * @return  Standard error code.*/
int ext4_fclose(ext4_file *file);


/**@brief   File truncate function.
 *
 * @param   file File handle.
 * @param   size New file size.
 *
 * @return  Standard error code.*/
int ext4_ftruncate(ext4_file *file, uint64_t size);

/**@brief   Read data from file.
 *
 * @param   file File handle.
 * @param   buf  Output buffer.
 * @param   size Bytes to read.
 * @param   rcnt Bytes read (NULL allowed).
 *
 * @return  Standard error code.*/
int ext4_fread(ext4_file *file, void *buf, size_t size, size_t *rcnt);

/**@brief   Write data to file.
 *
 * @param   file File handle.
 * @param   buf  Data to write
 * @param   size Write length..
 * @param   wcnt Bytes written (NULL allowed).
 *
 * @return  Standard error code.*/
int ext4_fwrite(ext4_file *file, const void *buf, size_t size, size_t *wcnt);

/**@brief   File seek operation.
 *
 * @param   file File handle.
 * @param   offset Offset to seek.
 * @param   origin Seek type:
 *              @ref SEEK_SET
 *              @ref SEEK_CUR
 *              @ref SEEK_END
 *
 * @return  Standard error code.*/
int ext4_fseek(ext4_file *file, int64_t offset, uint32_t origin);

/**@brief   Get file position.
 *
 * @param   file File handle.
 *
 * @return  Actual file position */
uint64_t ext4_ftell(ext4_file *file);

/**@brief   Get file size.
 *
 * @param   file File handle.
 *
 * @return  File size. */
uint64_t ext4_fsize(ext4_file *file);


/**@brief Get inode of file/directory/link.
 *
 * @param path    Parh to file/dir/link.
 * @param ret_ino Inode number.
 * @param inode   Inode internals.
 *
 * @return  Standard error code.*/
int ext4_raw_inode_fill(const char *path, uint32_t *ret_ino,
			struct ext4_inode *inode);

/**@brief Check if inode exists.
 *
 * @param path    Parh to file/dir/link.
 * @param type    Inode type.
 *                @ref EXT4_DIRENTRY_UNKNOWN
 *                @ref EXT4_DE_REG_FILE
 *                @ref EXT4_DE_DIR
 *                @ref EXT4_DE_CHRDEV
 *                @ref EXT4_DE_BLKDEV
 *                @ref EXT4_DE_FIFO
 *                @ref EXT4_DE_SOCK
 *                @ref EXT4_DE_SYMLINK
 *
 * @return  Standard error code.*/
int ext4_inode_exist(const char *path, int type);

/**@brief Change file/directory/link mode bits.
 *
 * @param path Path to file/dir/link.
 * @param mode New mode bits (for example 0777).
 *
 * @return  Standard error code.*/
int ext4_mode_set(const char *path, uint32_t mode);

/**@brief   Added by SOS (lib/lwext4/SOS-CHANGES.md): the same, `ino` being
 *          what the path names, which the caller has just looked up. */
int ext4_mode_set_inode(const char *path, uint32_t ino, uint32_t mode);


/**@brief Get file/directory/link mode bits.
 *
 * @param path Path to file/dir/link.
 * @param mode New mode bits (for example 0777).
 *
 * @return  Standard error code.*/
int ext4_mode_get(const char *path, uint32_t *mode);

/**@brief Change file owner and group.
 *
 * @param path Path to file/dir/link.
 * @param uid  User id.
 * @param gid  Group id.
 *
 * @return  Standard error code.*/
int ext4_owner_set(const char *path, uint32_t uid, uint32_t gid);

/**@brief   Added by SOS: the same, as ext4_mode_set_inode(). */
int ext4_owner_set_inode(const char *path, uint32_t ino, uint32_t uid,
			 uint32_t gid);

/**@brief Get file/directory/link owner and group.
 *
 * @param path Path to file/dir/link.
 * @param uid  User id.
 * @param gid  Group id.
 *
 * @return  Standard error code.*/
int ext4_owner_get(const char *path, uint32_t *uid, uint32_t *gid);

/**@brief Set file/directory/link access time.
 *
 * @param path  Path to file/dir/link.
 * @param atime Access timestamp.
 *
 * @return  Standard error code.*/
int ext4_atime_set(const char *path, struct ext4_time atime);

/**@brief Set file/directory/link modify time.
 *
 * @param path  Path to file/dir/link.
 * @param mtime Modify timestamp.
 *
 * @return  Standard error code.*/
int ext4_mtime_set(const char *path, struct ext4_time mtime);

/**@brief Set file/directory/link change time.
 *
 * @param path  Path to file/dir/link.
 * @param ctime Change timestamp.
 *
 * @return  Standard error code.*/
int ext4_ctime_set(const char *path, struct ext4_time ctime);

/**@brief Get file/directory/link access time.
 *
 * @param path  Path to file/dir/link.
 * @param atime Access timestamp.
 *
 * @return  Standard error code.*/
int ext4_atime_get(const char *path, struct ext4_time *atime);

/**@brief Get file/directory/link modify time.
 *
 * @param path  Path to file/dir/link.
 * @param mtime Modify timestamp.
 *
 * @return  Standard error code.*/
int ext4_mtime_get(const char *path, struct ext4_time *mtime);

/**@brief Get file/directory/link change time.
 *
 * @param path  Pathto file/dir/link.
 * @param ctime Change timestamp.
 *
 * @return  standard error code*/
int ext4_ctime_get(const char *path, struct ext4_time *ctime);

/**@brief Set file/directory/link creation time (crtime).
 *
 * @param path   Path to file/dir/link.
 * @param crtime Creation timestamp.
 *
 * @return  Standard error code.*/
int ext4_crtime_set(const char *path, struct ext4_time crtime);

/**@brief Get file/directory/link creation time (crtime).
 *
 * @param path   Path to file/dir/link.
 * @param crtime Creation timestamp.
 *
 * @return  Standard error code.*/
int ext4_crtime_get(const char *path, struct ext4_time *crtime);

/**@brief Create symbolic link.
 *
 * @param target Destination entry path.
 * @param path   Source entry path.
 *
 * @return  Standard error code.*/
int ext4_fsymlink(const char *target, const char *path);

/**@brief Create special file.
 * @param path     Path to new special file.
 * @param filetype Filetype of the new special file.
 * 	           (that must not be regular file, directory, or unknown type)
 * @param dev      If filetype is char device or block device,
 * 	           the device number will become the payload in the inode.
 * @return  Standard error code.*/
int ext4_mknod(const char *path, int filetype, uint32_t dev);

/**@brief Read symbolic link payload.
 *
 * @param path    Path to symlink.
 * @param buf     Output buffer.
 * @param bufsize Output buffer max size.
 * @param rcnt    Bytes read.
 *
 * @return  Standard error code.*/
int ext4_readlink(const char *path, char *buf, size_t bufsize, size_t *rcnt);

/**@brief Set extended attribute.
 *
 * @param path      Path to file/directory
 * @param name      Name of the entry to add.
 * @param name_len  Length of @name in bytes.
 * @param data      Data of the entry to add.
 * @param data_size Size of data to add.
 *
 * @return  Standard error code.*/
int ext4_setxattr(const char *path, const char *name, size_t name_len,
		  const void *data, size_t data_size);

/**@brief Get extended attribute.
 *
 * @param path      Path to file/directory.
 * @param name      Name of the entry to get.
 * @param name_len  Length of @name in bytes.
 * @param buf      Data of the entry to get.
 * @param buf_size Size of data to get.
 *
 * @return  Standard error code.*/
int ext4_getxattr(const char *path, const char *name, size_t name_len,
		  void *buf, size_t buf_size, size_t *data_size);

/**@brief List extended attributes.
 *
 * @param path     Path to file/directory.
 * @param list     List to hold the name of entries.
 * @param size     Size of @list in bytes.
 * @param ret_size Used bytes of @list.
 *
 * @return  Standard error code.*/
int ext4_listxattr(const char *path, char *list, size_t size, size_t *ret_size);

/**@brief Remove extended attribute.
 *
 * @param path     Path to file/directory.
 * @param name     Name of the entry to remove.
 * @param name_len Length of @name in bytes.
 *
 * @return  Standard error code.*/
int ext4_removexattr(const char *path, const char *name, size_t name_len);


/*********************************DIRECTORY OPERATION***********************/

/**@brief   Remove an empty directory.
 *
 * Changed by SOS (lib/lwext4/SOS-CHANGES.md): upstream removes a whole tree.
 *
 * @param   path Directory path to remove
 *
 * @return  Standard error code: ENOTEMPTY, with nothing changed, if it has an
 *          entry other than "." and "..".*/
int ext4_dir_rm(const char *path);

/* Changed by SOS (lib/lwext4/SOS-CHANGES.md): whether directory `dir_ino` has
 * no entry other than "." and "..", as ext4_dir_rm() finds it. The directory is
 * read up to the first other entry, from *pos (0 at first), at most
 * EXT4_DIR_EMPTY_BLOCKS blocks: EAGAIN when there are more, and *pos is where
 * the next call goes on. ENOTDIR if the inode isn't a directory. */
#define EXT4_DIR_EMPTY_BLOCKS 256
int ext4_dir_is_empty(const char *mount_point, uint32_t dir_ino, uint64_t *pos,
		      bool *empty);

/* Changed by SOS (lib/lwext4/SOS-CHANGES.md): one step of shortening directory
 * `index`, which the caller knows to be empty, to the two blocks its removal
 * starts from: a transaction, as large as ext4_fs_truncate_step() allows.
 * *more: another is needed. Between two it is an empty directory without an
 * index, in which no name can be looked up while it is over 64 blocks:
 * the caller moves it out of reach first. Not for a volume with metadata_csum (an index block's checksum isn't
 * where a list's is). */
int ext4_dir_cut(const char *mount_point, uint32_t index, bool *more);

/**@brief Rename/move directory.
 *
 * @param path     Source path.
 * @param new_path Destination path.
 *
 * @return  Standard error code. */
int ext4_dir_mv(const char *path, const char *new_path);

/**@brief   Create new directory.
 *
 * @param   path Directory name.
 *
 * @return  Standard error code.*/
int ext4_dir_mk(const char *path);

/**@brief   Changed by SOS (lib/lwext4/SOS-CHANGES.md): ext4_dir_mk(), the new
 *          directory with `owner`'s uid, gid and permission bits, written in
 *          the transaction that makes it (NULL: as ext4_dir_mk()).
 *
 * @return  Standard error code.*/
int ext4_dir_mk_owned(const char *path, const struct ext4_inode_owner *owner);

/**@brief   Directory open.
 *
 * @param   dir  Directory handle.
 * @param   path Directory path.
 *
 * @return  Standard error code.*/
int ext4_dir_open(ext4_dir *dir, const char *path);

/**@brief   Directory close.
 *
 * @param   dir directory handle.
 *
 * @return  Standard error code.*/
int ext4_dir_close(ext4_dir *dir);

/**@brief   Return next directory entry.
 *
 * @param   dir Directory handle.
 *
 * @return  Directory entry id (NULL if no entry)*/
const ext4_direntry *ext4_dir_entry_next(ext4_dir *dir);

/**@brief   Rewine directory entry offset.
 *
 * @param   dir Directory handle.*/
void ext4_dir_entry_rewind(ext4_dir *dir);

/* Changed by SOS (lib/lwext4/SOS-CHANGES.md): accessors for a backend that
 * keeps its own cursors (docs/design/ext4.md §15). */

/**@brief   The mounted file system, for ext4_fs.h's calls.
 *
 * @param   mount_point Mount point.
 *
 * @return  The mount's file system, NULL if nothing is mounted there.*/
struct ext4_fs *ext4_mount_fs(const char *mount_point);

/**@brief   An inode's generation.
 *
 * @param   mount_point Mount point.
 * @param   ino Inode number.
 * @param   gen Its generation.
 *
 * @return  Standard error code.*/
int ext4_inode_generation(const char *mount_point, uint32_t ino,
			  uint32_t *gen);

/**@brief   Set an inode's modification time, in a transaction of its own;
 *          its change time becomes the time hook's (ext4_fs.h), or mtime
 *          without one. For a file open for writing, known by its inode.
 *
 * @param   mount_point Mount point.
 * @param   ino Inode number.
 * @param   mtime The modification time.
 *
 * @return  Standard error code.*/
int ext4_inode_mtime_set(const char *mount_point, uint32_t ino,
			 struct ext4_time mtime);

#define EXT4_STAMP_MTIME 0x10000u
#define EXT4_STAMP_MODE  0x20000u

/**@brief   Added by SOS: ext4_inode_mtime_set() for a file as it is closed,
 *          which may give it its permission bits too. Both go into the one
 *          write of the inode, in the one transaction: after a power cut the
 *          inode has both or neither.
 *
 * @param   mount_point Mount point.
 * @param   ino Inode number.
 * @param   mtime The modification time, set with EXT4_STAMP_MTIME (the
 *          change time then as ext4_inode_mtime_set() sets it); without it
 *          both times stay.
 * @param   what EXT4_STAMP_MTIME, EXT4_STAMP_MODE or both; with
 *          EXT4_STAMP_MODE the permission bits (07777) are its low 12 bits.
 *
 * @return  Standard error code.*/
int ext4_inode_stamp(const char *mount_point, uint32_t ino,
		     struct ext4_time mtime, uint32_t what);

/**@brief   The first used entry at or after an offset in a directory.
 *
 * An offset from an earlier call stays good after the directory changes: the
 * entry's block is read from its start.
 *
 * @param   mount_point Mount point.
 * @param   dir_ino The directory's inode number.
 * @param   off In: where to look from (0: the start). Out: where the next
 *          call looks from.
 * @param   ino The entry's inode number.
 * @param   type The entry's type (EXT4_DE_*).
 * @param   name The entry's name, NUL-terminated.
 *
 * @return  Standard error code: ENOENT past the last entry, ENOTDIR if the
 *          inode isn't a directory.*/
int ext4_dir_entry_at(const char *mount_point, uint32_t dir_ino, uint64_t *off,
		      uint32_t *ino, uint8_t *type, char name[256]);

/**@brief   The used entry after a key (major hash, minor hash, inode) in a
 *          directory, for a listing in hash order: entries that move when
 *          the index splits a leaf keep their keys, so a listing whose
 *          cursor is the last key it gave meets each once. Changed by SOS
 *          (lib/lwext4/SOS-CHANGES.md).
 *
 * @param   mount_point  the mount
 * @param   dir_ino      the directory's inode
 * @param   first        no cursor: the entry with the smallest key
 * @param   major, minor the cursor's hashes in; the entry's out
 * @param   ino          the cursor's inode in; the entry's out
 * @param   type         the entry's EXT4_DE_* type
 * @param   name         its name, NUL-terminated
 *
 * @return  Standard error code: ENOENT past the last entry, ENOTDIR if the
 *          inode isn't a directory; EAGAIN after many empty blocks: no entry
 *          yet, and major, minor and ino are the cursor to go on from.*/
int ext4_dir_entry_after(const char *mount_point, uint32_t dir_ino, bool first,
			 uint32_t *major, uint32_t *minor, uint32_t *ino,
			 uint8_t *type, char name[256]);


#ifdef __cplusplus
}
#endif

#endif /* EXT4_H_ */

/**
 * @}
 */
