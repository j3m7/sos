// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The file layer (docs/design/ext4.md §4): one interface between SOS's callers and the file
// system on the card, so that the card can move from FatFs to ext4 without every caller
// changing twice. The layer checks what is the same over every backend (who may change a path,
// which files are open, whether a handle's card is still the one mounted) and sends the rest to
// one backend, chosen at run time by fs_init().
//
// This header names no backend: callers never see FatFs's or lwext4's types, and a handle's
// backend state is storage of a fixed size (FS_FILE_STORE, FS_DIR_STORE) that each backend
// checks its own state fits with a static assert.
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
    FS_ACCES,                           // not allowed: a protected path, a handle's mode
    FS_BUSY,                            // open elsewhere (the open-file table, §4.3)
    FS_NOSPC,                           // the card is full (a short write says it too)
    FS_NFILE,                           // the open-file table or the handle records are full
    FS_NAMETOOLONG,                     // a name over 255 UTF-16 units
    FS_INVAL,                           // a bad argument or name
    FS_IO,                              // the card failed a read or write
    FS_NOMEM,                           // the backend could not allocate
    FS_NOCARD,                          // no card, or none mounted
    FS_STALE,                           // the card changed under the handle, or it is closed
    FS_REVOKED,                         // a reader of a log file that was rotated
    FS_CORRUPT,                         // the file system is damaged
    FS_ROFS,                            // over ext4: read-only after an error, until the next
                                        //   mount (decisions 32 and 34)
} fs_err_t;

// The words for a code ("no such file"); never NULL.
const char *fs_strerror(fs_err_t err);

// Why a volume call failed (fs_volume(), fs/fs_vol.h), in the backend's own words and code, for
// the messages that print both ("mount failed: %s (%d)"): over FatFs FRESULT_str() and the
// FRESULT, over lwext4 its error's words and errno. words is never NULL once a call has failed.
typedef struct {
    const char *words;
    int code;
} fs_why_t;

// Who asks (§4.1; docs/design/users.md §7 for whose credential is whose). The layer uses it for
// today's rule only: a protected path (path_is_protected()) is changed only with FS_CRED_ROOT or
// FS_CRED_SYSTEM, the flags, never the uid; nothing reads `uid` and `gid` yet, and the backends
// don't record them on a file they make. `owner` says whose handles an open makes (§4.6 rule
// 4): core 0's for everything in phase 2.
typedef struct {
    uint16_t uid, gid;
    uint8_t flags;                      // FS_CRED_*
    uint8_t owner;                      // FS_OWNER_*
} fs_cred_t;

#define FS_CRED_ROOT    0x01            // root's: may change protected paths (users.md §7)
#define FS_CRED_SYSTEM  0x02            // the firmware writing from fixed sources: the same
#define FS_OWNER_CORE0  0
#define FS_UID_NOBODY   65534           // the unprivileged credential's uid and gid (users.md §7)

extern const fs_cred_t FS_ROOT;         // root's: the file commands on the console
extern const fs_cred_t FS_USER;         // SSH shells, SFTP, Lua scripts
extern const fs_cred_t FS_SYSTEM;       // the firmware writing from fixed sources
// FS_ROOT's old name, until the tests (and the branches in review) that still use it have moved.
#define FS_CONSOLE FS_ROOT

// May `who` change `path`: false for a protected path unless `who` has FS_CRED_ROOT or
// FS_CRED_SYSTEM. The rule every changing call below checks itself; the file commands and SFTP
// ask it first, through files_write_allowed(), to word their refusals.
bool fs_may_change(const fs_cred_t *who, const char *path);

// Open flags. At least one of READ and WRITE. CREATE makes the file if it is missing; with EXCL
// only if it is missing (FS_EXIST otherwise: every `.part`), with TRUNC emptied if it is there.
// APPEND places the handle at the end once, when it opens (FatFs's FA_OPEN_APPEND, lwext4's
// "a"), not at each write. EXCL or TRUNC without CREATE, or EXCL with TRUNC, are FS_INVAL.
#define FS_O_READ   0x01u
#define FS_O_WRITE  0x02u
#define FS_O_CREATE 0x04u
#define FS_O_EXCL   0x08u
#define FS_O_TRUNC  0x10u
#define FS_O_APPEND 0x20u

typedef enum {
    FS_KIND_FILE,
    FS_KIND_DIR,
    FS_KIND_LINK,                       // a symbolic link, listed and never followed (§4.7)
    FS_KIND_OTHER,                      // a device file, a pipe, a socket
} fs_kind_t;

// A file's or directory's identity: over ext4 the inode number and generation; over FatFs the
// first data cluster, 0 for an empty file and for the root directory (decision 23), from
// fs_file_id() and fs_dir_id() only: FatFs's fs_stat() and fs_readdir() give 0. Compare the size
// and time too to see a change.
typedef struct {
    uint32_t ino, gen;
} fs_id_t;

// What fs_stat() and fs_readdir() give: 288 bytes.
typedef struct {
    uint64_t size;                      // a directory's: the space it takes (over FatFs 0,
                                        //   as f_stat() gives it; fs_dir_size() has it)
    int64_t mtime;                      // UTC seconds; 0: none yet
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
// is FS_NFILE. FatFs's own lock allows 16 objects, so this is above anything reachable today.
#define FS_HANDLES 32

// The backend's storage in a handle. It holds FatFs's FIL (608 bytes on the board, 616 on a
// 64-bit host, its sector buffer included) and DIR (88, 96) while FatFs is a backend
// (decision 14); both shrink when phase 4 deletes FatFs (§6): lwext4's file is about 48 bytes.
#define FS_FILE_STORE 640
#define FS_DIR_STORE  128

// The heap class (core/heaptag.h) for a block that holds open handles or is the buffer of an
// fs_read() or fs_write() (docs/design/psram.md §3.2, §7 phase 4). On an ext4 build a handle
// holds no sector buffer, and the block glue takes a buffer in PSRAM through SRAM (ext4.md §5.3):
// such a block may be HEAP_BULK, and is on the board with a PSRAM pool (the Plus 2 W). On the
// Pico 2 W it is HEAP_INTERNAL: a HEAP_BULK request there always lands in SRAM keeping the 64 KB
// reserve (psram.md §4.3), which these blocks never kept. On a FatFs build the handle embeds
// FatFs's sector buffer, which the card's DMA fills (ext4.md §12, decision 9): HEAP_INTERNAL; that
// case goes with FatFs (#1351). A block that is also a secret, or is wiped before it is freed,
// stays HEAP_INTERNAL whatever this says (psram.md §3.3).
#if defined(SOS_FS_EXT4) && SOS_BOARD_PLUS2
#define FS_HEAP_FILES HEAP_BULK
#else
#define FS_HEAP_FILES HEAP_INTERNAL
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

// Whether a buffer handed to fs_read() and fs_write(), and a handle, may lie in PSRAM (the pool's
// HEAP_BULK blocks, docs/design/psram.md §3.2). Over ext4 yes: a handle holds no buffer, and the
// card layer sends a PSRAM buffer through SRAM (docs/design/ext4.md §5.3). Over FatFs no: its
// handle embeds a sector buffer and whole sectors go by DMA straight to or from the caller's.
// A host test over the in-memory backend (fs_mem.c) sets it to choose.
#ifndef FS_BUFFERS_IN_PSRAM
#ifdef SOS_FS_EXT4
#define FS_BUFFERS_IN_PSRAM 1
#else
#define FS_BUFFERS_IN_PSRAM 0
#endif
#endif

// Files. `who` and `path` are never NULL (an assert). A handle whose open failed is closed:
// any call on it but fs_open() says FS_STALE. Opening into a handle that is still open closes
// it first.
fs_err_t fs_open(fs_file_t *f, const fs_cred_t *who, const char *path, unsigned flags);
fs_err_t fs_read(fs_file_t *f, void *buf, size_t n, size_t *got);
fs_err_t fs_write(fs_file_t *f, const void *buf, size_t n, size_t *put);  // short: FS_NOSPC
fs_err_t fs_seek(fs_file_t *f, uint64_t pos);   // past the end of a written file: extends it
uint64_t fs_tell(const fs_file_t *f);           // 0 on a stale handle, as fs_size()
uint64_t fs_size(const fs_file_t *f);
fs_err_t fs_file_id(const fs_file_t *f, fs_id_t *id);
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
// command, `poweroff`, a reboot). Over FatFs it does nothing: a file's data is written when its
// handle is synced or closed. FS_NOCARD when nothing is mounted; FS_ROFS while the card is
// read-only after an error, when nothing more reaches it.
fs_err_t fs_sync_all(void);
fs_err_t fs_close(fs_file_t *f);
// Closed with this modification time (UTC seconds), for a handle opened to write, written or
// not; a handle opened only to read closes as fs_close() does.
fs_err_t fs_close_at(fs_file_t *f, int64_t mtime);

// Names and directories.
fs_err_t fs_stat(const fs_cred_t *who, const char *path, fs_stat_t *st);
fs_err_t fs_opendir(fs_dir_t *d, const fs_cred_t *who, const char *path);
fs_err_t fs_readdir(fs_dir_t *d, fs_stat_t *st);        // st->name[0] == 0 at the end
uint64_t fs_dir_size(const fs_dir_t *d);                // the directory's own space
fs_err_t fs_dir_id(const fs_dir_t *d, fs_id_t *id);     // its identity (fs_id_t)
uint64_t fs_dir_tell(const fs_dir_t *d);                // a place to come back to
fs_err_t fs_dir_seek(fs_dir_t *d, uint64_t pos);        // 0: the start
fs_err_t fs_closedir(fs_dir_t *d);

fs_err_t fs_mkdir(const fs_cred_t *who, const char *path);
fs_err_t fs_remove(const fs_cred_t *who, const char *path);     // a file or an empty directory
// An existing `to` is FS_EXIST, unless `flags` has FS_RENAME_REPLACE: then a file at `to` is
// replaced by `from` in one step, a cut leaving one or the other (docs/design/ext4.md §5.2, 3).
// Only files: onto a directory FS_ISDIR, a directory onto a file FS_NOTDIR. Only over ext4:
// FS_INVAL from a backend that can't (FatFs). Any other flag: FS_INVAL.
#define FS_RENAME_REPLACE 0x01u
fs_err_t fs_rename(const fs_cred_t *who, const char *from, const char *to, unsigned flags);
fs_err_t fs_set_times(const fs_cred_t *who, const char *path, int64_t mtime);
fs_err_t fs_set_mode(const fs_cred_t *who, const char *path, unsigned mode);
fs_err_t fs_set_owner(const fs_cred_t *who, const char *path, uint16_t uid, uint16_t gid);
fs_err_t fs_space(uint64_t *total, uint64_t *free_bytes);

// The mounted volume as `sd` shows it: its kind ("exFAT"), its size in bytes and the allocation
// unit (a cluster), and with FS_VOLUME_FREE its free bytes, which over FatFs may count the whole
// allocation bitmap once after a mount (the watchdog fed, freecount.h); without it free_bytes
// is 0. FS_NOCARD when nothing is mounted. Every failure fills *why, FS_NOCARD's too, with the
// backend's words ("free:   f_getfree failed: %s").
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

// One character's case fold as the mounted backend compares names (decision 28): two names that
// differ in case are one name on the card when their code points, one by one, fold alike. Over
// FatFs a code point in the Basic Multilingual Plane goes through FatFs's up-case table
// (ff_wtoupper()) and one above U+FFFF stays itself, as exFAT compares names; a backend whose
// names are case-sensitive (ext4) gives c unchanged, as does the layer before fs_init(). For
// callers that must agree with the card on which names are the same (mail_folder_same(), the
// shell's patterns), so that they need no file system's header. Phase 4 makes names
// case-sensitive and deletes the folding (§6). It reads no card, and any code point (or a stray
// byte's value) is a valid argument.
uint32_t fs_name_fold(uint32_t c);

// Whether the backend holds `mtime` (UTC seconds) as a file's modification time, which
// fs_set_times() would otherwise refuse with FS_INVAL: over FatFs 1980 to 2107 (FAT's dates, in
// local time), over ext4 1970 to 2038. For callers that leave a date they can't keep rather than
// fail (SFTP's setstat, as tar does). False before fs_init(). It reads no card.
bool fs_time_ok(int64_t mtime);
// Whether `mtime` from fs_stat() or fs_readdir() is a date, not "none": 0 is none only on a
// backend that can't hold it (FatFs: a file made and not yet synced, which `ls` shows as
// "being written"). Over ext4 0 is 1970-01-01, the date of every entry in an archive made with
// `tar --mtime=@0` (as the man pages' bundle was): shown and archived as it is (decision of
// 2026-12-14, ls shows ext4's dates as they are).
bool fs_dated(int64_t mtime);

// A helper over fs_read(), not a layer call: one line into `buf` (`cap` bytes, at least 5),
// with f_gets()'s exact rules in SOS's FatFs build (fs_gets.c): the '\n' kept, no CR
// conversion, UTF-8 checked and invalid sequences dropped, and filling stops once fewer than
// 4 bytes of room are left, so a long line comes in pieces of about cap - 4 bytes. *len is the
// line's length, 0 at the end of the file; an error comes back with what was read before it.
fs_err_t fs_gets(fs_file_t *f, char *buf, size_t cap, size_t *len);

#endif
