// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The file or directory a script is reading, held open on core 0 between its requests (#517).
// sos.copy, require and Python's import read a file in SCRIPT_REQ_DATA chunks, lfs.dir a directory in
// pages, one request each. Opening the file (a directory lookup, O(entries) in FatFs then) and
// seeking to the offset for every chunk, or reading a directory past every entry already sent for
// every page, made big files slow and listings quadratic. And between two chunks another shell
// could replace the file, or the card could be swapped, splicing two versions into what the script
// got.
//
// Now one file (or directory) stays open while consecutive requests name the same path and continue
// where the last one stopped; a jump in the offset seeks (a file) or starts the directory again.
// The card it was opened on is kept: a request on another card fails (FILES_CARD_CHANGED in
// script_host.c). The end of the file or directory closes it, as does any other request, an error, and
// the job's end (script_held_release()). While a file is held, the layer's open-file table
// (fs/fs_table.h) refuses to remove or replace it (FS_BUSY), or revokes the handle (FS_REVOKED); renamed, it is
// read on, and a new reading (offset 0) opens the name again: never a spliced read. So that a script that reads a little and then waits (a timer, an HTTP reply) doesn't keep it locked, core 0 closes
// a handle unused for SCRIPT_HELD_IDLE_US (script_held_idle()); the place is kept, and the next request
// opens the file again and goes on from there. While open, the handle holds the files layer
// (files_hold(), #849), so `sd unmount` and `sd format` refuse instead of cutting it: for at most
// SCRIPT_HELD_IDLE_US after the script's last request.
//
// Files and directories are read through the file layer (src/fs, docs/design/ext4.md §8 phase 2)
// as the script (`who`, docs/design/permissions.md §8): its starter's credential, with root's
// turned into "nobody" (script_host.c, script_uid()). Results are the layer's (fs_strerror() words them), or one of script_held's own
// three below.
//
// No SDK, so the host tests run it over the layer's card in memory (src/fs/fs_mem.c) and over
// ext4 (tests/test_script_held.c).

#ifndef SOS_SCRIPT_HELD_H
#define SOS_SCRIPT_HELD_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "fs/fs.h"
#include "script/script_bridge.h"

typedef enum { SCRIPT_HELD_NONE, SCRIPT_HELD_FILE, SCRIPT_HELD_DIR } script_held_kind_t;

#define SCRIPT_HELD_IDLE_US 2000000u       // an open handle unused this long is closed

typedef struct {
    script_held_kind_t kind;   // what `path` is held as; NONE: nothing
    bool open;              // f or d is open
    bool ended;             // the end was reached (closed, `pos` is the end)
    uint64_t used_us;       // when a request last used it
    char path[SCRIPT_REQ_PATH_MAX];
    uint32_t card;          // the card it was opened on (files_card())
    uint64_t pos;           // FILE: the next byte; DIR: the place after the last entry handed
                            // out (script_held_list(): 0 at the start)
    uint32_t id;            // DIR: its identity when opened (fs_dir_id(), script_held_list()):
                            // its inode number
    script_file_mark_t mark;   // FILE: the file as it was when opened (script_held_read_id())
    uint8_t what_for;       // SCRIPT_READ_*, set by the caller for the next read. One to run is opened so (read and
                            // execute), and code for root is looked at below; a handle opened for something
                            // else is opened again for it
    uint8_t opened_for;     // FILE: what the handle was opened for
    bool alone;             // set by script_host.c at the start: the script's own file, too, must be one that
                            // only root can change (the boot script, root's schedule)
    const char *why;        // SCRIPT_HELD_UNTRUSTED: how others can change the file (files_untrusted_why())
    fs_file_t f;            // FILE
    fs_dir_t d;             // DIR
    fs_stat_t carry;        // DIR: an entry read that didn't fit in the last page
    bool has_carry;
    uint64_t carry_place;   // DIR: the place after carry (fs_dir_tell())
    uint32_t opens;         // fs_open/fs_opendir calls since boot (for the tests)
    uint32_t hold;          // the files hold while f or d is open (files/holds.h, #849)
    const fs_cred_t *who;   // whose the opens and stats are: the running script's, set by
                            // script_host.c at each start; NULL is "nobody" (FS_USER)
} script_held_t;

// The results of a read or a list: an fs_err_t (FS_OK, or the layer's failure), or one of these
// three, below every fs_err_t, which no call of the layer gives.
// The card changed under a held path: neither read nor list touches it then.
#define SCRIPT_HELD_CARD_CHANGED (-1)
// The file isn't the one an earlier chunk came from (script_held_read_id()): replaced, cut below
// the place reached, or rewritten in place.
#define SCRIPT_HELD_FILE_CHANGED (-2)
// Code for a script of root's that someone else can change (`why`): a module, or with `alone` the script itself. Asked at
// each open, in the same pass: nothing else of core 0 runs between the two.
#define SCRIPT_HELD_UNTRUSTED (-3)

// Close whatever is held (no-op if nothing).
void script_held_release(script_held_t *h);

// Is `path` (resolved) an entry of the directory held? Never true for the held directory itself.
bool script_held_is_child(const script_held_t *h, const char *path);

// Close an open handle now, keeping the place: the next request opens it again there.
void script_held_suspend(script_held_t *h);

// Close an open handle that no request has used since `now_us` - SCRIPT_HELD_IDLE_US, keeping the
// place (core 0, every pass).
void script_held_idle(script_held_t *h, uint64_t now_us);

// Up to `cap` bytes of `path` from `offset` into buf; *got 0 at the end. `card` is the card
// mounted now (files_card()), `now_us` the time. Not FS_OK: nothing is held afterwards.
int script_held_read(script_held_t *h, const char *path, uint64_t offset, uint32_t card,
                  uint64_t now_us, void *buf, size_t cap, size_t *got);

// The same, for a read in several requests with script code between them (Python's import, #698),
// where the file may be closed (idle, or another request) and opened again by name: *mark is the
// file as the open this chunk came from found it (script_file_mark_t), set only on FS_OK, so
// `expect` may be `mark`. With `expect` not NULL nor all 0 (the *mark the previous chunk gave),
// the file gives SCRIPT_HELD_FILE_CHANGED and nothing when
//   - its identity differs, inode and generation: replaced;
//   - it is now shorter than `offset`, or than it was at the open the previous chunk came from:
//     cut, or rewritten shorter (no append shrinks a file);
//   - its size is what it was but its time moved (#1270): rewritten in place, which over ext4
//     keeps the identity (docs/design/ext4.md §4.1).
// One that grew is read on, as an append, and the next chunk compares with this one's mark.
// So, plainly:
//   - unnoticed: a rewrite in place to a longer size, and a same-size rewrite within the time's
//     step (a second);
//   - refused as a rewrite: a file re-dated without a change of size (an SFTP setstat, tar
//     setting times);
//   - refused past 4 GiB: the size is capped there (UINT32_MAX), so an append to a file
//     already over 4 GiB keeps the size and moves the time.
// Once a read has reached the end, the next one there is answered from the place kept, without
// opening the file: the last, empty read of a loop. Not a new
// reading, which sees what was appended, cut, replaced or deleted since: one at offset 0, where only an
// empty file ends.
int script_held_read_id(script_held_t *h, const char *path, uint64_t offset, uint32_t card,
                     uint64_t now_us, const script_file_mark_t *expect, void *buf, size_t cap,
                     size_t *got, script_file_mark_t *mark);

// One page of the names in `path`, each with its NUL, into buf: *used bytes, *count
// names; *count 0 at the end. Not FS_OK: nothing is held afterwards.
//
// The page starts after the place *resume (0: the start; else what the last page set it to),
// and *resume is set to the place after this page's last entry (fs_dir_tell() after it). A place
// is where an entry sits in the directory, not how many came before it (#990): a script that
// deletes entries between pages, the one just given or any other, gets every remaining entry
// once, whether the directory stays open or is opened again (idle, another request, another
// directory's loop) and goes back to the place (fs_dir_seek()). *id is the directory's identity
// (fs_dir_id(), its inode number): with
// *id not 0 (what an earlier page gave), a directory that isn't that one any more (removed and
// made again, renamed over) gives SCRIPT_HELD_FILE_CHANGED and nothing; *id is set to this one's.
//
// A place is fs_dir_tell()'s 64 bits (script_req.place): a hash key (listings in hash order). It is
// kept in the iterator's C state on core 1 (lua_lfs.c), never handed to the script.
int script_held_list(script_held_t *h, const char *path, uint64_t *resume, uint32_t *id,
                  uint32_t card, uint64_t now_us, uint8_t *buf, uint32_t cap,
                  uint32_t *used, int64_t *count);

#endif
