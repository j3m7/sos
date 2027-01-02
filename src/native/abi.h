// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The calls of a native program (docs/design/native.md §5, §12): their numbers, flags, errors and
// structures. Programs on the card outlive a firmware update: a number is never used again for
// something else, and a structure only grows at its end. The calls on files, which scripts can use too,
// are in files/openfiles_abi.h, those on the full screen in edit/taskscreen_abi.h. No other SOS header is needed,
// since the programs' own library has a copy of the three.

#ifndef SOS_ABI_H
#define SOS_ABI_H

#include "edit/taskscreen_abi.h"
#include "files/openfiles_abi.h"

#define SOS_ABI_VERSION 1

// A program starts with argc, argv and the environment in r0 to r2, and in r3 what the chip has that it may use, one bit
// each. The others are 0: a program doesn't rely on what it doesn't know. Firmware from before this gives 0.
// In the third word of a program file's note (docs/design/program-file.md §3): this program's code is to be its own, never shared
// with other copies of it. Kept for that: no loader takes such a file yet.
#define SOS_NOTE_OWN_CODE 0x80000000u
// In the same word, also of a library's note: no copy of this file's code is ever written to the board's flash, where anybody who has
// the board could read it (docs/design/program-file.md §3). Each file's mark is for its own code only.
#define SOS_NOTE_PRIVATE 0x40000000u

// In the same word, of a program's note alone: it may run command lines (SOS_CALL_RUN). For a program whose work that is; never for one
// that reads files or the network as its work, which hostile bytes could take over.
#define SOS_NOTE_RUNS_LINES 0x20000000u

#define SOS_HAS_DOUBLES 1u              // the double-precision coprocessor, number 4

// `svc 0` with the number in r12 and the words in r0 to r3; the answer in r0, below 0 an error's
// number negated. "path" is an address and a length without a zero byte's.
enum {
    // 0 to 29: the calls on files and directories (files/openfiles_abi.h).
    // The program itself.
    SOS_CALL_EXIT = 30,                 // status: its low 8 bits. Doesn't return
    SOS_CALL_ISATTY = 31,               // file: 1 for 0, 1 or 2 when a person is at the other end, else 0
    SOS_CALL_GETCWD = 32,               // to, bytes: the path's bytes with its zero, or -SOS_ERANGE
    // Time, in microseconds.
    SOS_CALL_TIME = 33,                 // to (int64_t): since 1970, UTC; -SOS_EAGAIN: the clock isn't set
    SOS_CALL_CLOCK = 34,                // to (int64_t): since the board's start; it never goes back
    SOS_CALL_SLEEP = 35,                // how long: its low word, its high word
    // The memory that is free for the program, above its data and below its stack.
    SOS_CALL_HEAP = 36,                 // to (uint32_t[2]): its first byte, the byte after its last; where a sos_use_t is that
                                        // the program keeps up to date, and SOS_USE_BYTES, or 0, 0;
                                        // SOS_HEAP_ASKS: it will ask before it goes further than the answer, an address
                                        // (0, by an older SOS: it may use all). Without that all of it is cleared now
    // 37 to 40: the full screen (edit/taskscreen_abi.h). -SOS_ENOTTY: it has no terminal of its own (a pipe, a
    // file, a shell script, the background, cron, `ssh <board> <command>`); `ssh -T` has one here, though SOS_CALL_ISATTY says no.
    // -SOS_EBUSY: one is open. -SOS_EINVAL: none is, or a draw that is too long, cut short or has unknown
    // flags, or no room for the answer. -SOS_ENOMEM: none for it, or for a row.
    // After the last two of a draw the rows before the bad one are in, but not shown.
    // While it is open, what the program prints isn't shown, and a read of file 0 gives -SOS_EBUSY.
    // 41 to 46: connections (net/progconn_abi.h).
    // A progress line, drawn in place at most twice a second and gone before anything else is shown.
    SOS_CALL_PROGRESS = 47,             // text, its bytes, where its second part begins (that is cut from its start to fit); no
                                        // bytes: the line goes. In how many ms the next would be drawn; -SOS_ENOTTY: nobody
                                        // watches as it begins (who stops watching later may come back: a
                                        // number, and nothing is drawn); -SOS_EBUSY: a full screen is open
    // For a program that said SOS_HEAP_ASKS. What lies between the last answer and its stack may hold what another one left: it can't
    // be touched, and a call with an address there gives -SOS_EFAULT.
    SOS_CALL_HEAP_TO = 48,              // the address up to which it wants to go. How far it may, which can be further; -SOS_ENOMEM
    // What the program printed isn't all there should have been: a file it unpacks is damaged, an archive isn't whole. If it then ends with a
    // status other than 0, the command behind it reads -SOS_EIO in place of an end, and a file of the line is said to be incomplete.
    // Without this such a status says only that it failed (`grep` that finds nothing). One that is stopped or crashes counts as
    // cut by itself. No words; 0. An older SOS: -SOS_ENOSYS, and nobody is told.
    SOS_CALL_OUTPUT_CUT = 49,
    // A command line, run by the shell that the program's screen is on, with its output kept for the program.
    // from, bytes (sos_run_t): SOS_RUN_HANDLE, at once; the line goes on, or was refused (SOS_CALL_RUN_INFO says why).
    // -SOS_EACCES: the program's file isn't marked (SOS_NOTE_RUNS_LINES). -SOS_ENOTTY: its full screen isn't open, or its shell
    // has gone on without it (below).
    // -SOS_EBUSY: the last line's handle isn't closed, or a pipe comes into the program. -SOS_EINVAL: a structure, flag or text
    // that isn't one. -SOS_ENOMEM.
    // It runs with the rights of who started the program, never the serial console's. `sudo`, a question and a full screen end
    // it or are refused. SOS_CALL_READ of the handle gives -SOS_EAGAIN while it runs, then its output, then 0;
    // SOS_CALL_POLL waits for that; SOS_CALL_CLOSE ends it if it still runs. So does the end of the screen or the program.
    // With SOS_RUN_THROUGH the line's output goes where the program's goes instead, and its errors where its errors go. That needs no
    // screen, and is for a program without one: also in a shell script, in a pipe, in the background and in cron. What the program
    // printed before is out first. The line starts in the directory the program was started in, and a `cd` holds for it alone. It can't be in
    // such a line itself: -SOS_EPERM, before anything is said of the line: an empty one, otherwise -SOS_EINVAL, asks for that. Once a program has run one, Ctrl-C and the end of the session end its line (SOS_RUN_STOPPED) and not
    // at once the program: it has 5 seconds to clean up, without a terminal and another line, and is ended then. `kill` ends both.
    // While one runs, a read of the input and SCREEN_OPEN are -SOS_EBUSY.
    SOS_CALL_RUN = 50,
    SOS_CALL_RUN_INFO = 51,             // handle, to, bytes (sos_run_info_t): how many
    // As SOS_CALL_RANDOM (net/progconn_abi.h), for a key or a secret that is to last: first SOS looks at its own checks of random numbers
    // and ciphers and takes fresh bits from the chip. -SOS_EIO: one of them failed (`health` says which). Then make no key, and don't
    // take SOS_CALL_RANDOM's in its place, which doesn't look.
    SOS_CALL_RANDOM_KEY = 52,           // to, bytes: how many, SOS_RANDOM_MAX at most
    // An entry in the system's log: "<program>: <text>, by <user>". Of root's programs in the log of changes, as what root's commands say
    // there; of others' among the messages of users. A control character is shown as '?'.
    SOS_CALL_LOG = 53,                  // text, its bytes: 1 to SOS_LOG_TEXT. 0; -SOS_EAGAIN: too many, left out (they are counted there)
};
#define SOS_HEAP_ASKS 0xc1ea20adu       // no address in any memory, so that nobody says it by chance
#define SOS_PROGRESS_MAX 160u

#define SOS_LOG_TEXT     200u

#define SOS_RUN_HANDLE   96             // the one there is; never a file's number or a connection's
#define SOS_RUN_KEEP_MAX 16384u
#define SOS_RUN_LINE     260u
typedef struct {
    uint32_t bytes;                     // of this structure. More than the firmware knows must be zero
    uint32_t flags;                     // SOS_RUN_THROUGH, or 0: others are for later
    uint32_t keep;                      // bytes of output: 1 to SOS_RUN_KEEP_MAX. A line that gives more is ended there, without an error.
                                        // 0 with SOS_RUN_THROUGH
    char line[SOS_RUN_LINE];            // with its zero, 256 bytes before it at most; no control characters
} sos_run_t;
#define SOS_RUN_THROUGH 1u              // sos_run_t.flags

enum {                                  // sos_run_info_t.state
    SOS_RUN_GOES_ON = 1,
    SOS_RUN_OVER,
    SOS_RUN_REFUSED,                    // it didn't start, or was ended because it asked something or wanted the screen: `why`. In a part of
                                        // `a; b` or a script only that part is: the line is over and failed, and its output says why
    SOS_RUN_NO_MEMORY,                  // none for its output now: another try may have some
    SOS_RUN_STOPPED,                    // by Ctrl-C or the end of the session (SOS_RUN_THROUGH): the program is to end soon
};
#define SOS_RUN_FAILED 1u               // sos_run_info_t.flags: the command failed
#define SOS_RUN_FULL   2u               // all of `keep` is used: there may have been more
#define SOS_RUN_UNBEGUN 4u              // SOS_RUN_REFUSED, of one that goes through: before any of it ran

typedef struct {
    uint32_t bytes;                     // of this structure that the firmware filled
    uint16_t state, flags;
    uint32_t len;                       // of its output, once it is over
    char why[128];                      // with its zero
} sos_run_info_t;

// What the program uses of that memory, for `ps` and `time` to show. SOS looks at it during a call and at the end, and believes
// it only so far. Without one, or with one that isn't all in memory the program may write, they show what it was given.
typedef struct {
    uint32_t now, most;                 // bytes that are in use, and the most there have been
    uint32_t to;                        // the byte after the last one it has taken for a use, an address
} sos_use_t;
#define SOS_USE_BYTES 12u

// Reading file 0: a pipe's bytes, or a line the person typed, its end included, which a program may take
// in parts. 0 is the end: Ctrl-D, the pipe's, or nothing to read from. -SOS_EIO: what was piped in failed. While the
// program's full screen is open only a pipe can be read, else -SOS_EBUSY (SOS_POLL_INPUT waits for it, and for keys).

enum {                                  // errors of these calls; the others are the files'
    SOS_EPERM = 1,
    SOS_EAGAIN = 11,
    SOS_ENOTTY = 25,
    SOS_ERANGE = 34,
};

#endif
