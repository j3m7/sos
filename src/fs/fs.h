// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The file layer (docs/design/ext4.md §4): one interface between SOS's callers and the file
// system on the card (ext4), so that the card could move from FatFs to ext4 without every caller
// changing twice. The layer checks what is the same over every backend (who may change a path,
// which files are open, whether a handle's card is still the one mounted) and sends the rest to
// one backend, chosen at run time by fs_init().
//
// This header names no backend: callers never see lwext4's types, and a handle's backend state
// is storage of a fixed size (FS_FILE_STORE, FS_DIR_STORE) that each backend checks its own
// state fits with a static assert.
//
// The rules the layer keeps for the second core (§4.6), from the start: its state is reached
// only through these calls; no call returns a pointer into the layer's memory; what a call
// needs comes in its arguments (no current directory, no last error, no time pinned for a
// later call); a handle belongs to one owner, recorded at open; the layer never writes the log.

#ifndef SOS_FS_FS_H
#define SOS_FS_FS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "fs/fs_types.h"

// One cause per code (§4.2). fs_strerror() gives each the words SOS prints today.
typedef enum {
    FS_OK = 0,
    FS_NOENT,                           // no such file
    FS_NOPATH,                          // a directory on the way is missing
    FS_EXIST,                           // the name is taken
    FS_NOTDIR,                          // a directory was wanted
    FS_ISDIR,                           // a file was wanted, the name is a directory
    FS_NOTEMPTY,                        // a directory to remove still has entries
    FS_ACCES,                           // not allowed: the credential's owner, group and others
                                        //   bits (permissions.md §3), or a handle's mode
    FS_BUSY,                            // open elsewhere (the open-file table, §4.3)
    FS_NOSPC,                           // the card is full (a short write says it too)
    FS_NFILE,                           // the open-file table or the handle records are full
    FS_NAMETOOLONG,                     // a name over 255 bytes
    FS_INVAL,                           // a bad argument or name
    FS_IO,                              // the card failed a read or write
    FS_NOMEM,                           // the backend could not allocate
    FS_NOCARD,                          // no card, or none mounted
    FS_STALE,                           // the card changed under the handle, or it is closed
    FS_REVOKED,                         // a reader whose file was taken (ext4.md §4.3)
    FS_CORRUPT,                         // the file system is damaged
    FS_ROFS,                            // over ext4: read-only after an error, until the next
                                        //   mount (decisions 32 and 34)
    FS_NOEXEC,                          // a file to run has no execute flag for the caller
                                        //   (permissions.md §3); only where the read right is there
} fs_err_t;

// The words for a code ("no such file"); never NULL.
const char *fs_strerror(fs_err_t err);

// Why a volume call failed (fs_volume(), fs/fs_vol.h), in the backend's own words and code, for the
// messages that print both ("mount failed: %s (%d)"): lwext4's error's words and errno. words is
// never NULL once a call has failed.
typedef struct {
    const char *words;
    int code;
} fs_why_t;

// Who asks (§4.1; docs/design/users.md §7 for whose credential is whose). Every call that names a
// path tests the credential's uid and gid against the owner, group and mode of what it reaches
// (docs/design/permissions.md §3, §4); FS_CRED_ROOT and FS_CRED_SYSTEM, the flags, never the uid,
// pass every test but one (fs_access_ok()). A file or directory a call makes is the credential's:
// its uid and gid, or 0 and 0 with either flag. `owner` says whose handles an open makes (§4.6
// rule 4): core 0's for everything in phase 2. `groups` are the gids of the groups the uid
// belongs to besides its own gid, the first `ngroups` of them (docs/design/groups.md §3.1): the
// group class of the access test matches them too. Only those slots count: a slot at or past
// `ngroups` is never read, so a zeroed credential is in no group.
#define FS_CRED_GROUPS_MAX 8            // CONFIG_MAX_GROUPS: a user may be in every group there is

typedef struct {
    uint16_t uid, gid;
    uint8_t flags;                      // FS_CRED_*
    uint8_t owner;                      // FS_OWNER_*
    uint8_t ngroups;                    // how many of groups[] are set (at most FS_CRED_GROUPS_MAX)
    uint16_t groups[FS_CRED_GROUPS_MAX];
} fs_cred_t;

_Static_assert(sizeof(fs_cred_t) == 24, "a credential is 24 bytes (groups.md §3.1)");

#define FS_CRED_ROOT    0x01            // root's: passes the access tests (users.md §7)
#define FS_CRED_SYSTEM  0x02            // the firmware writing from fixed sources: the same
#define FS_OWNER_CORE0  0
#define FS_UID_NOBODY   65534           // the unprivileged credential's uid and gid (users.md §7)

extern const fs_cred_t FS_ROOT;         // root's: the file commands on the console
extern const fs_cred_t FS_USER;         // "nobody": no shell
extern const fs_cred_t FS_SYSTEM;       // the firmware writing from fixed sources

// Open flags. At least one of READ and WRITE. CREATE makes the file if it is missing; with EXCL
// only if it is missing (FS_EXIST otherwise: every `.part`), with TRUNC emptied if it is there.
// APPEND places the handle at the end once, when it opens (lwext4's "a"), not at each write. EXCL
// or TRUNC without CREATE, or EXCL with TRUNC, are FS_INVAL.
#define FS_O_READ   0x01u
#define FS_O_WRITE  0x02u
#define FS_O_CREATE 0x04u
#define FS_O_EXCL   0x08u
#define FS_O_TRUNC  0x10u
#define FS_O_APPEND 0x20u
// What a create makes is private: 0600, and 0700 for fs_mkdir_flags(); without it 0644 and 0755.
// Always under FS_UMASK (permissions.md §3). Nothing on a file that is there already.
#define FS_O_PRIVATE 0x40u
// With READ: the open is to run the file (`sh <file>`, `lua <file>`, a scheduled entry's script,
// the boot script), which needs read and execute on it (permissions.md §3, §4): without the execute
// flag FS_NOEXEC, but only for a caller who may read it. Not with WRITE, CREATE, TRUNC or APPEND.
#define FS_O_EXEC 0x80u
// With READ alone: the reader gives way to anyone (ext4.md §4.3). It never makes an open, a remove
// or a rename over it FS_BUSY; when one takes the file, its next read or seek is FS_REVOKED, and it can
// open the name again. For a reader that keeps a file open at a stranger's pace (the web server).
#define FS_O_YIELD 0x100u

// The modes a create gives, and the mask every mode a call makes goes under (permissions.md §3);
// there is no call to change the mask. fs_set_mode() widens past it.
#define FS_MODE_FILE    0644u
#define FS_MODE_DIR     0755u
#define FS_MODE_FILE_PRIVATE 0600u
#define FS_MODE_DIR_PRIVATE  0700u
#define FS_UMASK        0022u
#define FS_MODE_SETID   06000u          // set-uid, set-gid: never set by SOS
#define FS_MODE_STICKY  01000u          // on a directory only

typedef enum {
    FS_KIND_FILE,
    FS_KIND_DIR,
    FS_KIND_LINK,                       // a symbolic link, listed and never followed (§4.7)
    FS_KIND_OTHER,                      // a device file, a pipe, a socket
} fs_kind_t;

// A file's or directory's identity: the inode number and generation (decision 23), from
// fs_file_id(), fs_dir_id(), fs_stat() and fs_readdir(). Compare the size and time too to see a
// change.
typedef struct {
    uint32_t ino, gen;
} fs_id_t;

// What fs_stat() and fs_readdir() give: 296 bytes.
typedef struct {
    uint64_t size;                      // a directory's: the space it takes (its blocks)
    fs_time_t mtime;
    fs_id_t id;
    uint16_t mode, uid, gid;
    uint8_t kind;                       // fs_kind_t, in one byte
    char name[256];                     // the last component, as UTF-8
} fs_stat_t;

// The card mounted now: moves on at every mount, and is 0 while none is (before the first
// mount, and after an unmount, a format or a mount that failed or was refused: decision Q5).
// A card id kept from before is the same card only if it isn't 0 and fs_card_id() still says it.
typedef uint32_t fs_card_t;

// Handles and directory handles at once, files and directories together (§4.6 rule 4). More
// is FS_NFILE; of those at most FS_TABLE_ENTRIES (16) distinct files (fs_table.h).
#define FS_HANDLES 32
// Room kept for root and the system (docs/design/permissions.md §11), first figures. Of the 16
// files and 32 handles the last 4 and 8 are theirs: an ordinary open past the rest is FS_NFILE.
// Of the card, the larger of FS_RESERVE_FLOOR and 1% is theirs, and the same share of its inodes:
// an ordinary credential's write or create that would cut into it is FS_NOSPC. A card under four
// times the floor keeps none. The free space and inodes come from the backend (fs_room_t), cached.
#define FS_ROOT_FILES 4
#define FS_ROOT_HANDLES 8
#define FS_RESERVE_FLOOR (16u * 1024 * 1024)
// Tests: the floor in bytes (0: FS_RESERVE_FLOOR again).
void fs_reserve_floor(uint64_t bytes);

// The backend's storage in a handle: the ext4 backend's state, which fs_ext4.c asserts is
// exactly this (lwext4's ext4_file and two fields of its own; a directory is a cursor, not
// lwext4's ext4_dir), on the board and on a 64-bit host alike. The in-memory backend's fits.
// Neither holds a buffer: a handle is no DMA target (FS_HEAP_FILES below).
#define FS_FILE_STORE 40
#define FS_DIR_STORE  24

// The heap class (core/heaptag.h) for a block that holds open handles or is the buffer of an
// fs_read() or fs_write() (docs/design/psram.md §3.2, §7 phase 4). A handle holds no sector
// buffer, and the block glue takes a buffer in PSRAM through SRAM (ext4.md §5.3): such a block
// may be HEAP_BULK, and is on the board with a PSRAM pool (the Plus 2 W). On the Pico 2 W it is
// HEAP_INTERNAL: a HEAP_BULK request there always lands in SRAM keeping the 64 KB reserve
// (psram.md §4.3), which these blocks never kept. A block that is also a secret, or is wiped
// before it is freed, stays HEAP_INTERNAL whatever this says (psram.md §3.3).
#if SOS_BOARD_PLUS2
#define FS_HEAP_FILES HEAP_BULK
#else
#define FS_HEAP_FILES HEAP_INTERNAL
#endif

// The same class for a block that took no reserve before it moved, because no start check counts
// it (psram.md §4.3): the pool, else SRAM with no reserve kept (heap_alloc_bulk_unreserved()), and
// on the Pico 2 W the plain allocation it always was. A block an admission counts takes
// heap_alloc_in(tag, FS_HEAP_FILES, n), whose fallback keeps the reserve.
#if SOS_BOARD_PLUS2
#define fs_files_alloc(tag, n)  heap_alloc_bulk_unreserved((tag), (n))
#define fs_files_zalloc(tag, n) heap_zalloc_bulk_unreserved((tag), (n))
#else
#define fs_files_alloc(tag, n)  heap_alloc_in((tag), HEAP_INTERNAL, (n))
#define fs_files_zalloc(tag, n) heap_zalloc_in((tag), HEAP_INTERNAL, (n))
#endif

typedef union {
    uint8_t bytes[FS_FILE_STORE];
    uint64_t align_u64;
    void *align_ptr;
} fs_file_store_t;

typedef union {
    uint8_t bytes[FS_DIR_STORE];
    uint64_t align_u64;
    void *align_ptr;
} fs_dir_store_t;

// The layer's part of a handle. Callers never look inside: the fields are fs.c's.
typedef struct {
    fs_card_t card;                     // fs_card_id() at open
    uint32_t cookie;                    // matches the handle's record while it is open
    uint8_t rec;                        // the record
} fs_part_t;

// A file handle: the caller's memory, used by the owner that opened it. An open handle must
// not be copied or moved: the layer knows it by its address.
typedef struct {
    fs_part_t part;
    uint8_t flags;                      // FS_O_* at open
    bool log;                           // its path is in /sys/log
    bool ordinary;                      // opened with neither root's nor the system's credential
    fs_key_t key;                       // the file in the open-file table
    fs_ticket_t ticket;
    fs_file_store_t store;
} fs_file_t;

typedef struct {
    fs_part_t part;
    fs_dir_store_t store;
} fs_dir_t;

// The backend the layer calls (fs_backend.h). The firmware calls it once at start; a host test
// before each test. Every handle open before is forgotten.
struct fs_backend;
void fs_init(const struct fs_backend *backend);

// Files. `who` and `path` are never NULL (an assert). A handle whose open failed is closed:
// any call on it but fs_open() says FS_STALE. Opening into a handle that is still open closes
// it first.
fs_err_t fs_open(fs_file_t *f, const fs_cred_t *who, const char *path, unsigned flags);
fs_err_t fs_read(fs_file_t *f, void *buf, size_t n, size_t *got);
fs_err_t fs_write(fs_file_t *f, const void *buf, size_t n, size_t *put);  // short: FS_NOSPC, FS_NOMEM
fs_err_t fs_seek(fs_file_t *f, uint64_t pos);   // past the end of a written file: extends it
uint64_t fs_tell(const fs_file_t *f);           // 0 on a stale handle, as fs_size()
uint64_t fs_size(const fs_file_t *f);
fs_err_t fs_file_id(const fs_file_t *f, fs_id_t *id);
// What fs_stat() says, of the open file and not of its path, with no name. The size counts what
// this handle wrote; the time is the card's, which a write moves at the close.
fs_err_t fs_fstat(const fs_file_t *f, fs_stat_t *st);
// At the position. Over ext4 a cut that would free more than 1 MB is FS_INVAL (#1297): lwext4
// frees blocks in the call. (An FS_O_TRUNC open of such a file is bounded: the backend swaps in
// a new empty file, whose identity is new.)
fs_err_t fs_truncate(fs_file_t *f);
// The file's written data and its time on the card when it returns. Over ext4 it commits every
// change made so far, by any handle and any call (docs/design/ext4.md §16): until a sync, a
// write is only promised to reach the card within the backend's limits, and in its default mode
// a close promises no more than that.
fs_err_t fs_sync(fs_file_t *f);
// The same with no handle: every change made so far is on the card when it returns (the `sync`
// command, `poweroff`, a reboot). FS_NOCARD when nothing is mounted; FS_ROFS while the card is
// read-only after an error, when nothing more reaches it.
fs_err_t fs_sync_all(void);
// fs_sync_all() just before a reset, which ends what isn't on the card: tried whatever the heap
// has, where fs_sync_all() says FS_NOMEM and leaves it for later.
fs_err_t fs_sync_for_reset(void);
fs_err_t fs_close(fs_file_t *f);
// Closed with this modification time, for a handle opened to write, written or
// not; a handle opened only to read closes as fs_close() does.
fs_err_t fs_close_at(fs_file_t *f, fs_time_t mtime);
// Closed with this modification time and this mode, both in the close's one change to the file:
// what writes a file private and gives it its mode at the end (`tar x`, `unzip`). No name is
// looked up: the mode goes to the file the handle has open. `mtime` NULL: the time as fs_close()
// leaves it; else as fs_close_at()'s. The mode is given as fs_set_mode() gives one: the handle
// was opened to write (else FS_ACCES), `who` is the file's owner or root (else FS_ACCES; on a
// card that isn't adopted, root), `mode` is at most 07777 (else FS_INVAL), and set-uid, set-gid
// and sticky are dropped. The handle is closed whatever the result. A mode that is refused is
// refused before anything changes: the file is closed as fs_close_at() closes it, with the mode
// it had. When the close itself fails the file has the mode it had, too. For a file that
// existed before and is written in place, a power cut can leave new data under the old mode: a
// file that must become narrower is narrowed before it is written.
fs_err_t fs_close_as(fs_file_t *f, const fs_cred_t *who, const fs_time_t *mtime, unsigned mode);

// The same without the close, for a program's futimens() and fchmod(): the time, the mode or both (NULL: as it is), at
// once and in one change. The rules are fs_close_as()'s, for the time too, and what is refused changes nothing; a time
// the card can't hold is FS_INVAL. What is written after it stamps the file anew.
fs_err_t fs_set_open(fs_file_t *f, const fs_cred_t *who, const fs_time_t *mtime, const unsigned *mode);

// Names and directories.
fs_err_t fs_stat(const fs_cred_t *who, const char *path, fs_stat_t *st);
fs_err_t fs_opendir(fs_dir_t *d, const fs_cred_t *who, const char *path);
fs_err_t fs_readdir(fs_dir_t *d, fs_stat_t *st);        // st->name[0] == 0 at the end
// The same entries in the same order, with only the name and the kind (don't use the rest), for
// a caller that needs no more: over ext4 the entry's inode isn't read, which in a large directory
// is a card read for nearly every entry (#1335).
fs_err_t fs_readdir_name(fs_dir_t *d, fs_stat_t *st);
uint64_t fs_dir_size(const fs_dir_t *d);                // the directory's own space
fs_err_t fs_dir_id(const fs_dir_t *d, fs_id_t *id);     // its identity (fs_id_t)
uint64_t fs_dir_tell(const fs_dir_t *d);                // a place to come back to
fs_err_t fs_dir_seek(fs_dir_t *d, uint64_t pos);        // 0: the start
fs_err_t fs_closedir(fs_dir_t *d);

fs_err_t fs_mkdir(const fs_cred_t *who, const char *path);
// fs_mkdir() with flags: FS_O_PRIVATE or 0; any other FS_INVAL.
fs_err_t fs_mkdir_flags(const fs_cred_t *who, const char *path, unsigned flags);
fs_err_t fs_remove(const fs_cred_t *who, const char *path);     // a file or an empty directory
// An existing `to` is FS_EXIST, unless `flags` has FS_RENAME_REPLACE: then a file at `to` is
// replaced by `from` in one step, a cut leaving one or the other (docs/design/ext4.md §5.2, 3).
// Only files: onto a directory FS_ISDIR, a directory onto a file FS_NOTDIR. Any other flag:
// FS_INVAL. `from` may be open to read, and its readers read on (but in /sys/log: they lose it);
// open to write it is FS_BUSY (ext4.md §4.3). So a path kept beside an open handle may name another
// file later: compare fs_file_id() with fs_stat()'s before changing anything by that path.
#define FS_RENAME_REPLACE 0x01u
fs_err_t fs_rename(const fs_cred_t *who, const char *from, const char *to, unsigned flags);
fs_err_t fs_set_times(const fs_cred_t *who, const char *path, fs_time_t mtime);
// The permission bits of `path` (permissions.md §3): for its owner (the credential's uid is the
// file's) and for root and the system, else FS_ACCES. A mode past 07777 is FS_INVAL; the set-uid
// and set-gid bits are dropped, and the sticky bit on anything but a directory.
fs_err_t fs_set_mode(const fs_cred_t *who, const char *path, unsigned mode);
// A new owner and group for `path`: root's and the system's alone, else FS_ACCES. A file that is
// open is FS_BUSY, as for a remove: its writer would write on into a file not theirs. Ordinary
// users' readers lose it instead (ext4.md §4.3).
fs_err_t fs_set_owner(const fs_cred_t *who, const char *path, uint16_t uid, uint16_t gid);
// The mode a file written under a temporary name (a `.part`, a staged `.new`) takes before it is
// renamed over `dest` (permissions.md §5): made private (FS_O_PRIVATE) while it is written, it
// is given the mode of the file at `dest`, or, when there is none, `fresh` under the mask
// (FS_MODE_FILE, or a copy's source's). Only the bits of 0777. When root replaces a file (not
// FS_SYSTEM), it takes that file's owner and group too: they are root's to give, and anybody
// else's save stays whoever saved it. There is no file at `dest` only when the look says so
// (FS_NOENT, FS_NOPATH, FS_NOTDIR). Any other failure of the look, of the owner or of the mode
// is returned, and the file is private still: the caller doesn't rename it then.
// `path` must be a regular file (else FS_ISDIR, or FS_INVAL, and nothing is changed). Whether it
// is the caller's is the caller's to ask (files_not_made()).
fs_err_t fs_take_mode(const fs_cred_t *who, const char *path, const char *dest, unsigned fresh);
// The same step for a file made from one input (gzip, gunzip), whose mode, owner and group these are: `path`, private until here,
// takes the mode under the mask, and for root the owner and group first. Anybody else's `path` is their own; where the
// input's group isn't their own gid, its group gets no more than others. `same`: the mode as it is, for a copy that is to replace
// that file, as fs_take_mode() gives it.
fs_err_t fs_take_perm(const fs_cred_t *who, const char *path, unsigned mode, uint16_t uid, uint16_t gid, bool same);
// Whether `who` passes as root (FS_CRED_ROOT or FS_CRED_SYSTEM): never by its uid.
bool fs_cred_is_root(const fs_cred_t *who);

// Whose the mounted card is (docs/design/permissions.md §6), as the card's code found it at the
// mount (fs_set_card_owners(), fs_vol.h): its /sys/owners names this configuration (OURS), the
// card has no such file (NONE: made before owners, or on a computer), or it names another (OTHER).
// UNSET for a card nothing has mounted, and with none mounted: the layer refuses nothing for it.
// A mount (fs_mount()) sets NONE, and only fs_set_card_owners() widens it: a mounted card that
// nobody has judged is not adopted.
// On a card that is NONE or OTHER, *not adopted*, every call with an ordinary credential (neither
// root's nor the system's) is FS_ACCES before it looks at the path: fs_open(), fs_stat(),
// fs_opendir() and every call that changes a name, so no path is reached by any user; a handle
// opened before the mount is stale anyway. fs_strerror(FS_ACCES) then gives FS_OWNERS_*_WHY.
typedef enum {
    FS_OWNERS_UNSET,
    FS_OWNERS_OURS,
    FS_OWNERS_NONE,
    FS_OWNERS_OTHER,
} fs_owners_t;
fs_owners_t fs_card_owners(void);
// True on a card that isn't adopted (FS_OWNERS_NONE or _OTHER): nothing runs from it (no boot
// script, no scheduled entry) and nothing repairs it.
bool fs_card_not_adopted(void);
// The words of a refusal on a card that isn't adopted: another configuration's card is `sd adopt`'s
// (§6); one without the file is copied off and formatted (§2.2).
#define FS_OWNERS_NONE_WHY  "the card was made before owners: root copies off and runs 'sd format'"
#define FS_OWNERS_OTHER_WHY "the card's owners aren't this configuration's: root runs 'sd adopt'"
fs_err_t fs_space(uint64_t *total, uint64_t *free_bytes);

// The SRAM the file system may still take for its own use (ext4's cache and transactions, up to
// its budget: fs/ext4_mem.h's ext4_mem_sram_growth()), for a long job's admission to count with
// what the job itself takes (#1372). `pool_taken`: the bytes of the PSRAM pool the job takes
// for itself first, so the two don't count the same free bytes. 0 for a backend that takes none.
size_t fs_heap_growth(size_t pool_taken);

// The mounted volume as `sd` shows it: its kind ("ext4"), its size in bytes and the allocation unit
// (a block), and with FS_VOLUME_FREE its free bytes (from the superblock); without it free_bytes is
// 0. FS_NOCARD when nothing is mounted. Every failure fills *why, FS_NOCARD's too, with the
// backend's words ("free:   can't read the free space: %s").
typedef struct {
    char kind[8];
    uint64_t total, free_bytes;
    uint32_t unit;
} fs_volume_t;
#define FS_VOLUME_FREE 0x01u
fs_err_t fs_volume(fs_volume_t *v, unsigned flags, fs_why_t *why);
fs_card_t fs_card_id(void);                     // the card mounted now (§4.3)
// The card mounted last, also while none is mounted now (until the next mount), recorded as the
// volume is let go: for work that stops at another mount but lets an unmount pass. 0 before the
// first mount.
fs_card_t fs_card_last(void);
void fs_close_owner(uint8_t owner);             // everything an owner has open (§4.6)

// The clock, as files are stamped with it: the one to compare with a file's time. time() is its
// seconds alone, so a file written in the current second can be newer than time() says.
// It asks no backend and reads no card.
fs_time_t fs_now(void);

// Whether the backend holds `mtime` (UTC seconds) as a file's modification time, which
// fs_set_times() would otherwise refuse with FS_INVAL: 1970 to 2038 (ext4's 32-bit seconds). For
// callers that leave a date they can't keep rather than fail (SFTP's setstat, as tar does). False
// before fs_init(). It reads no card.
bool fs_time_ok(int64_t mtime);

// A helper over fs_read(), not a layer call: one line into `buf` (`cap` bytes, at least 5),
// with the rules of f_gets() in SOS's FatFs build, kept (fs_gets.c): the '\n' kept, no CR
// conversion, UTF-8 checked and invalid sequences dropped, and filling stops once fewer than
// 4 bytes of room are left, so a long line comes in pieces of about cap - 4 bytes. *len is the
// line's length, 0 at the end of the file; an error comes back with what was read before it.
fs_err_t fs_gets(fs_file_t *f, char *buf, size_t cap, size_t *len);

#endif
