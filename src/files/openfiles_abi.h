// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The calls on files (openfiles.h): their numbers, flags, errors and structures. They are a promise to
// native programs (native/abi.h), which outlive a firmware update: a number is never used again for
// something else, and a structure only grows at its end. No SOS header is needed, since the programs' own
// library has a copy of this file. Flags and errors have the values Linux gives them.

#ifndef SOS_FILES_OPENFILES_ABI_H
#define SOS_FILES_OPENFILES_ABI_H

#include <stddef.h>
#include <stdint.h>

enum {
    SOS_CALL_NONE = 0,                  // never a call
    // Files: a file's number is from SOS_FD_FIRST; 0, 1 and 2 are the terminal's.
    SOS_CALL_OPEN = 1,                  // path, flags, mode: the file's number
    SOS_CALL_CLOSE = 2,                 // file
    SOS_CALL_READ = 3,                  // file, to, bytes: how many, 0 at the end
    SOS_CALL_WRITE = 4,                 // file, from, bytes: how many
    SOS_CALL_LSEEK = 5,                 // file, address of the offset (int64_t, in and out), whence
    SOS_CALL_FSTAT = 6,                 // file, to, bytes (sos_stat_t): how many
    SOS_CALL_STAT = 7,                  // path, to; bytes in r3
    SOS_CALL_ACCESS = 8,                // path, SOS_R_OK...
    SOS_CALL_UNLINK = 9,                // path of a file
    SOS_CALL_RENAME = 10,               // path, path: a file there is replaced
    SOS_CALL_MKDIR = 11,                // path, mode
    SOS_CALL_RMDIR = 12,                // path of an empty directory
    SOS_CALL_CHMOD = 13,                // path, mode
    SOS_CALL_FSYNC = 14,                // file: what was written to it is on the card at the answer
    SOS_CALL_UTIMENS = 15,              // path, seconds, nanoseconds (not SOS_UTIME_OMIT): its date; the owner's or root's. One that
                                        // another program has open to write is dated anew as it is closed
    SOS_CALL_FSETATTR = 16,             // file open to write, mode or SOS_MODE_KEEP, seconds, nanoseconds or
                                        // SOS_UTIME_OMIT: both at once. What is written later dates it anew
    // For a program that looks at a name and then changes what is there: another's command may come between two calls, never
    // into one. docs/design/native.md §12.3.
    SOS_CALL_KEEP = 17,                 // path, 0: this unfinished file (SOS_O_UNFINISHED) is done; 1: it goes, now. -SOS_ESTALE:
                                        // none of this program's is there
    SOS_CALL_RENAME_AS = 18,            // as RENAME, with SOS_RENAME_* over the second path's bytes
    SOS_CALL_SETATTR_IF = 19,           // path, sos_attr_if_t; its bytes in r3
    // Directories: numbers of their own, from 0.
    SOS_CALL_OPENDIR = 20,              // path: the directory's number
    SOS_CALL_READDIR = 21,              // directory, to, bytes: how many, 0 at the end
    SOS_CALL_CLOSEDIR = 22,             // directory
    SOS_CALL_MKDIR_STAT = 23,           // path, mode | bytes << 16, to: as MKDIR, and the new directory's sos_stat_t; how many bytes
    SOS_CALL_UNLINK_IF = 24,            // path of a file, sos_file_is_t or sos_file_same_t; its bytes in r3: as UNLINK, if the name still leads to that file
    SOS_CALL_TAKE_PERM = 25,            // path of an unfinished file of this program's, closed; a file it has open; 0 or SOS_PERM_SAME:
                                        // the first takes the second's mode without write permission for group and others, and a group that isn't the
                                        // user's own gets no more than others; for root's program its owner and group too. SOS_PERM_SAME: the mode as
                                        // it is. Private until then. Then give it its name by RENAME_AS with SOS_RENAME_MINE, and with SOS_RENAME_NEW
                                        // if it mustn't replace any: between the two calls somebody may have put another file at either name.
                                        // -SOS_ESTALE: the first isn't this program's, or is on a card that was in before. -SOS_EBUSY: it has it open.
                                        // -SOS_EBADF: the second is no open file (a directory never is one). -SOS_EIO: it was opened on another card.
                                        // There is one file system at a time, so the two can't lie on different ones
    // From 30 on: native/abi.h.
};

#define SOS_FD_FIRST 3
#define SOS_IO_MAX   4096u              // the most one read, write or readdir moves: more is cut to it
#define SOS_PATH_MAX 255u               // a path's bytes, in the C library
#define SOS_PATH_LONG 511u              // ... and in a call, before and after it is made absolute

// open(). Any other bit is refused: a library drops those it adds itself (O_LARGEFILE, O_CLOEXEC).
#define SOS_O_RDONLY 00000u
#define SOS_O_WRONLY 00001u
#define SOS_O_RDWR   00002u
#define SOS_O_CREAT  00100u
#define SOS_O_EXCL   00200u
#define SOS_O_TRUNC  01000u
#define SOS_O_APPEND 02000u             // every write goes to the end
// Only with CREAT and EXCL: SOS removes the file when the program ends, however that is, unless a rename of it or SOS_CALL_KEEP
// came before. One that isn't where it was made any more (a directory above it was renamed) stays. A close doesn't count. Not after a reset or a power cut. 4 at once, then -SOS_ENFILE.
#define SOS_O_UNFINISHED 0x10000000u

#define SOS_PERM_SAME 1u                // the whole mode, write permission and all: for a copy that is to replace the open file

#define SOS_RENAME_NEW  0x10000u        // -SOS_EEXIST if the second name is there
#define SOS_RENAME_MINE 0x20000u        // -SOS_ESTALE unless the first is one of this program's unfinished files
// The first, a regular file, takes the mode of a third before the rename, and for root's program its owner and group too. The third
// is given by its name alone, whose bytes (1 to 255) come just behind the second path's: no '/', as it is looked for in the second
// path's directory. It may be the one that is replaced. Not there, or no regular file: an error, and nothing is changed. When the
// rename fails after that, the first may have its new mode and owner already, or be private. Root's program: a third that is root's
// own (owner and group 0) leaves the first its owner.
#define SOS_RENAME_PERM(bytes) ((uint32_t)(bytes) << 24)

enum { SOS_SEEK_SET, SOS_SEEK_CUR, SOS_SEEK_END };

// A date: seconds since 1970 (the card's end in 2038) and 0 to 999999999 nanoseconds, or in place of those one of:
#define SOS_UTIME_NOW  0x3FFFFFFFu      // SOS's clock, whatever the seconds are
#define SOS_UTIME_OMIT 0x3FFFFFFEu      // the date stays
#define SOS_MODE_KEEP  0xFFFFFFFFu

#define SOS_F_OK 0u
#define SOS_X_OK 1u
#define SOS_W_OK 2u
#define SOS_R_OK 4u

#define SOS_S_IFDIR 0040000u            // in sos_stat_t.mode, over the permission bits
#define SOS_S_IFREG 0100000u
#define SOS_S_IFLNK 0120000u

typedef struct {
    uint32_t bytes;                     // of this structure that the firmware filled
    uint32_t mode;
    uint64_t size;
    int64_t mtime;                      // seconds, UTC
    uint32_t ino, gen;
    uint32_t uid, gid;
    uint32_t mtime_nsec;                // the rest of mtime: 0 to 999999999
    uint32_t card;                      // which mounted card: another number after each mount. 0: older firmware
} sos_stat_t;

#define SOS_STAT_V1 40u                 // its first form: less room than this is refused
_Static_assert(offsetof(sos_stat_t, mtime_nsec) == SOS_STAT_V1 && sizeof(sos_stat_t) == 48, "a promise to programs");

// SOS_CALL_SETATTR_IF: what the name leads to gets a date, then a mode, if it is the one that a stat gave; else -SOS_ESTALE.
typedef struct {
    uint32_t ino, gen, card;            // the stat's. A card of 0 is refused
    uint32_t mode;                      // or SOS_MODE_KEEP
    uint32_t sec, nsec;                 // as for SOS_CALL_UTIMENS, or SOS_UTIME_OMIT
    uint32_t flags;                     // SOS_ATTR_*
} sos_attr_if_t;

#define SOS_ATTR_NARROW 1u              // the mode only loses bits: what it is now and `mode`; -SOS_EACCES, also for root, if
                                        // it isn't the caller's own

// SOS_CALL_UNLINK_IF: which file a stat, or an fstat of it while it was open, gave; any other at that name stays, and -SOS_ESTALE.
typedef struct {
    uint32_t ino, gen, card;            // a card of 0 is refused
} sos_file_is_t;
// ... and it is as that stat found it: for a command that deletes what it has read, as it may be written to once it is closed.
typedef struct {
    uint32_t ino, gen, card;
    uint32_t mtime_nsec;
    int64_t mtime;
    uint64_t size;
} sos_file_same_t;
_Static_assert(offsetof(sos_file_same_t, mtime_nsec) == sizeof(sos_file_is_t) && sizeof(sos_file_same_t) == 32, "a promise to programs");

// What a readdir gives: entries one after another, each `bytes` long (a multiple of 4), its name
// with a zero byte `name_at` bytes from its start (new fields come before the name). There is no
// inode number: stat has it. A buffer under SOS_DIRENT_MAX is refused.
typedef struct {
    uint16_t bytes;
    uint8_t name_at;
    uint8_t kind;                       // SOS_DT_*
} sos_dirent_t;

#define SOS_DIRENT_MAX 320u             // room for the longest name, and for fields to come
enum { SOS_DT_OTHER = 0, SOS_DT_DIR = 4, SOS_DT_REG = 8, SOS_DT_LNK = 10 };

enum {
    SOS_ENOENT = 2,
    SOS_EIO = 5,                        // the card's error too, and a card taken out
    SOS_EBADF = 9,
    SOS_ENOMEM = 12,
    SOS_EACCES = 13,
    SOS_EFAULT = 14,                    // an address that isn't the program's
    SOS_EBUSY = 16,                     // the file is open elsewhere
    SOS_EEXIST = 17,
    SOS_ENOTDIR = 20,
    SOS_EISDIR = 21,
    SOS_EINVAL = 22,
    SOS_ENFILE = 23,                    // too many files open in the system
    SOS_EMFILE = 24,                    // or in this program
    SOS_EFBIG = 27,                     // a write too far past the end
    SOS_ENOSPC = 28,
    SOS_EROFS = 30,
    SOS_ENAMETOOLONG = 36,
    SOS_ENOSYS = 38,                    // no such call
    SOS_ENOTEMPTY = 39,
    SOS_ESTALE = 116,                   // another program was given the file
};

#endif
