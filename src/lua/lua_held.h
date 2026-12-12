// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The file or directory a script is reading, held open on core 0 between its requests (#517).
// sos.read, sos.copy and require read a file in LUA_REQ_DATA chunks, sos.list a directory in
// pages, one request each. Opening the file (a directory lookup, O(entries) in FatFs) and seeking
// to the offset for every chunk, or reading a directory past every entry already sent for every
// page, made big files slow and listings quadratic. And between two chunks another shell could
// replace the file, or the card could be swapped, splicing two versions into what the script got.
//
// Now one file (or DIR) stays open while consecutive requests name the same path and continue
// where the last one stopped; a jump in the offset seeks (a file) or starts the directory again.
// The card it was opened on is kept: a request on another card fails (FILES_CARD_CHANGED in
// lua_host.c). The end of the file or directory closes it, as does any other request, an error,
// and the job's end (lua_held_release()). While a file is held, FatFs's lock (FF_FS_LOCK)
// refuses to remove or rename it: FR_LOCKED, not a spliced read. So that a script that reads a
// little and then waits (a timer, an HTTP reply) doesn't keep it locked, core 0 closes a handle
// unused for LUA_HELD_IDLE_US (lua_held_idle()); the place is kept, and the next request opens
// the file again and goes on from there. While open, the handle holds the files layer
// (files_hold(), #849), so `sd unmount`, `sd format` and `sd check` refuse instead of cutting it:
// for at most LUA_HELD_IDLE_US after the script's last request.
//
// A file is read through the file layer (src/fs, docs/design/ext4.md §8 phase 2) as FS_USER: a
// script's reads are SFTP's, even when it was started on the console (lua_host.c,
// req_may_write()). A directory is still read through FatFs itself (DIR, f_readdir()): a page
// goes on from a place that is where an entry's set starts (blk_ofs), and a directory's identity
// is its first cluster, neither of which the layer gives (fs_dir_tell() is the place after a set;
// no call gives a directory's identity). Results stay FatFs's FRESULTs, the layer's mapped back
// (lua_held_fresult()), so the words scripts get don't change.
//
// No SDK, so the host tests run it on a FatFs image through the layer's FatFs backend
// (tests/test_lua_held.c).

#ifndef SOS_LUA_HELD_H
#define SOS_LUA_HELD_H

#include <stdbool.h>
#include <stdint.h>

#include "ff.h"

#include "fs/fs.h"
#include "fs/fs_fresult.h"
#include "lua/lua_bridge.h"

typedef enum { LUA_HELD_NONE, LUA_HELD_FILE, LUA_HELD_DIR } lua_held_kind_t;

#define LUA_HELD_IDLE_US 2000000u       // an open handle unused this long is closed

typedef struct {
    lua_held_kind_t kind;   // what `path` is held as; NONE: nothing
    bool open;              // f or d is open
    bool ended;             // the end was reached (closed, `pos` is the end)
    uint64_t used_us;       // when a request last used it
    char path[LUA_PATH_MAX];
    uint32_t card;          // the card it was opened on (files_card())
    uint64_t pos;           // FILE: the next byte; DIR: the place after the last entry handed
                            // out (lua_held_list(): 0 at the start)
    uint32_t id;            // its first cluster when opened (a file's from fs_file_id(),
                            // lua_held_read_id(); a directory's from the DIR, lua_held_list(),
                            // 0 for the root)
    fs_file_t f;            // FILE: through the layer, as FS_USER
    DIR d;                  // DIR: FatFs's own (see above)
    FILINFO carry;          // DIR: an entry read that didn't fit in the last page
    bool has_carry;
    uint32_t carry_place;   // DIR: carry's place in the directory
    uint32_t opens;         // fs_open/f_opendir calls since boot (for the tests)
    uint32_t seek_fallbacks; // reopens whose seek to the place failed and read up to it (tests)
    uint32_t hold;          // the files hold while f or d is open (files/holds.h, #849)
} lua_held_t;

// The card changed under a held path: neither read nor list touches it then. FatFs's own answer
// for a file or directory of an earlier mount, which a fresh open never gives.
#define LUA_HELD_CARD_CHANGED FR_INVALID_OBJECT

// The file isn't the one an earlier chunk came from (lua_held_read_id()): replaced, or cut
// below the place reached. FatFs's FR_INVALID_PARAMETER, which a read never gives otherwise.
#define LUA_HELD_FILE_CHANGED FR_INVALID_PARAMETER

// A layer result as the FRESULT FatFs gave for the same read (fs/fs_fresult.h), so that
// files_error() words it as before. One case more than fs_to_fresult(): FatFs takes a ':' in a
// path for a drive name before anything else (FR_INVALID_DRIVE, which files_error() words as
// FatFs's own text), where the layer refuses the path (FS_INVAL). FatFs ends the path at a control
// character, so a ':' counts only before one.
static inline FRESULT lua_held_fresult(fs_err_t err, const char *path) {
    if (err == FS_INVAL)
        for (const unsigned char *p = (const unsigned char *)path; *p >= 0x20; p++)
            if (*p == ':')
                return FR_INVALID_DRIVE;
    return fs_to_fresult(err);
}

// Close whatever is held (no-op if nothing).
void lua_held_release(lua_held_t *h);

// Is `path` (resolved) an entry of the directory held? Removing it then leaves the open
// directory valid (FatFs frees the entry's slots in place, as walk.h relies on), so a loop that
// deletes what it is given needn't open the directory again for every page (#990). Never true
// for the held directory itself.
bool lua_held_is_child(const lua_held_t *h, const char *path);

// `path`, an entry of the held directory, was removed. The entry read for the next page (the
// carry) is dropped if it was that one, or, when the names can't be compared here (not ASCII),
// the directory is closed to be reopened at its place.
void lua_held_removed(lua_held_t *h, const char *path);

// Close an open handle now, keeping the place: the next request opens it again there.
void lua_held_suspend(lua_held_t *h);

// Close an open handle that no request has used since `now_us` - LUA_HELD_IDLE_US, keeping the
// place (core 0, every pass).
void lua_held_idle(lua_held_t *h, uint64_t now_us);

// Up to `cap` bytes of `path` from `offset` into buf; *got 0 at the end. `card` is the card
// mounted now (files_card()), `now_us` the time. Not FR_OK: nothing is held afterwards.
FRESULT lua_held_read(lua_held_t *h, const char *path, uint64_t offset, uint32_t card,
                      uint64_t now_us, void *buf, UINT cap, UINT *got);

// The same, for a read in several requests with script code between them (sos.lines, #698),
// where the file may be closed (idle, or another request) and opened again by name: *id is the
// file's identity, its first cluster (0: empty). With `expect` not 0 (the *id an earlier chunk
// gave), a file whose first cluster differs (replaced) or that is now shorter than `offset`
// (cut) gives LUA_HELD_FILE_CHANGED and nothing; one appended to is read on.
FRESULT lua_held_read_id(lua_held_t *h, const char *path, uint64_t offset, uint32_t card,
                         uint64_t now_us, uint32_t expect, void *buf, UINT cap, UINT *got,
                         uint32_t *id);

// One page of `path`'s entries, packed as sos.list's answer (lua_bridge.h: for each, its size
// (4 bytes, capped), 1 if a directory, the name and a NUL) into buf: *used bytes, *count
// entries; *count 0 at the end. Not FR_OK: nothing is held afterwards.
//
// The page starts after the place *resume (0: the start; else what the last page set it to),
// and *resume is set to the place after this page's last entry. A place is where an entry sits in
// the directory, not how many came before it (#990): a script that deletes entries between pages,
// the one just given or any other, gets every remaining entry once, whether the directory stays
// open or is opened again (idle, another request, another directory's loop) and the place found
// again by skipping what lies before it. *id is the directory's identity, its first cluster: with
// *id not 0 (what an earlier page gave), a directory that isn't that one any more (removed and
// made again, renamed over) gives LUA_HELD_FILE_CHANGED and nothing; *id is set to this one's.
FRESULT lua_held_list(lua_held_t *h, const char *path, uint32_t *resume, uint32_t *id,
                      uint32_t card, uint64_t now_us, uint8_t *buf, uint32_t cap,
                      uint32_t *used, int64_t *count);

#endif
