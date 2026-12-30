// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A tar archive read for a shell job, a piece of work a call: from the card or a pipe, plain or
// gzipped (known by its first two bytes, decoded in the same pass by files/unz.h), its entries and
// their data given out by files/tar_parse.h. What becomes of them is the caller's (files/tar.c
// lists them or gives them to files/extract.h).
//
// A run: the tarread_t zeroed in the caller's job; tarread_open() for an archive on the card, or
// tarread_pipe(); tarread_step() until TARREAD_END or TARREAD_FAILED; then, or at a stop,
// tarread_close().
//
// Memory: two 4 KB buffers and the parser's names, in the caller's job, and for a gzipped archive
// zlib's ~40 KB (gz.h), refused when what lands in SRAM would leave less than TARREAD_KEEP free.

#ifndef SOS_TARREAD_H
#define SOS_TARREAD_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "core/heaptag.h"
#include "files/tar_parse.h"
#include "files/unz.h"
#include "fs/fs.h"
#include "shell/shell.h"

#define TARREAD_BUF  4096           // the read buffer, and gzip's output buffer
// Heap left free while a job runs: heap_reserve(), 64 KB and 64 KB more for each TLS connection
// still opening, whose handshake tls_admit() promised that room (#914, the user's decision D5).
#define TARREAD_KEEP ((unsigned)heap_reserve())

typedef enum {
    TARREAD_MORE,                   // something was read or decoded: call again
    TARREAD_WAIT,                   // nothing is piped in yet: call again in a later pass
    TARREAD_DECODING,               // the decoder isn't that far yet: call again after WAKE_CORE1
    TARREAD_ENTRY,                  // an entry starts: tar.entry
    TARREAD_DATA,                   // a piece of its data: tar.data, tar.data_len
    TARREAD_END,                    // the archive ended as it should
    TARREAD_FAILED,                 // it didn't, or it can't be read: `error`
} tarread_event_t;

typedef struct {
    // The caller sets it before each step: the entry's data is being written to a file. Then the
    // data comes in whole TARREAD_BUF pieces from the file's start.
    bool writing;
    // The caller may read these.
    bool gz;                        // the archive is gzipped
    uint64_t arc_read, arc_size;    // archive bytes read, and its size (0 from a pipe)
    const char *error;              // TARREAD_FAILED: what is wrong
    tar_t tar;
    // --- tarread.c's own
    bool from_pipe;                 // the archive is what is piped in (shell_read_in())
    bool opened;                    // `in` is open
    bool sniffed;                   // from a pipe: whether it is gzipped is known (first bytes)
    bool eof;                       // the archive has been read to its end
    bool draining;                  // gzipped: past the tar end marker, decoding to the gzip
                                    // trailer, whose CRC and size must check (#557)
    fs_file_t in;                   // the archive (not from a pipe)
    const uint8_t *cur;             // tar bytes not yet given to the parser
    size_t cur_len;
    // So that a file's data is written in whole 4 KB pieces from its start (a write that
    // doesn't begin at a block's edge costs the card more): the parser's bytes are in a
    // window (gz_buf gzipped, else in_buf); while a file is written the window is filled before
    // the parser gets it (`gather`), and what it holds of a file when its data begins is
    // moved to its start first (`align`). With no file open the parser gets the bytes as
    // they come (a listing, a slow pipe).
    bool gather;                    // cur is the window's start and more goes behind cur_len
    bool align;                     // an entry was just given out
    size_t in_pos, in_len;          // gzipped: in_buf[in_pos..in_len) read, not yet decoded
    unz_t unz;
    uint8_t in_buf[TARREAD_BUF];
    uint8_t gz_buf[TARREAD_BUF];
    char bad[64];                   // `error`, when it says where
} tarread_t;

// The archive at `path` (absolute), read as `who`. False: said, as `cmd`, with the archive called
// `shown`, and nothing is left open; the caller fails its job.
bool tarread_open(shell_t *sh, tarread_t *r, const char *cmd, const fs_cred_t *who,
                  const char *path, const char *shown);

// The archive is what is piped into the command. Whether it is gzipped shows only when bytes
// arrive, so the caller checks before that the heap would hold the decoder (unz_heap_sram()).
void tarread_pipe(tarread_t *r);

// One piece of work: a read, a decode, or a piece for the caller.
tarread_event_t tarread_step(shell_t *sh, tarread_t *r);

void tarread_close(tarread_t *r);

#endif
