// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// An SFTP client, protocol version 3 (docs/design/ssh-client.md §7): requests and answers over a
// stream of bytes, with one buffer each way and no heap use of its own. One operation at a time:
// start it, call sftpc_step() until it isn't SFTPC_BUSY. A file's blocks are asked for, or sent,
// several at once, so the round trip doesn't set the rate.
//
// Nothing a server sends is trusted: every length is checked against its packet, an answer must be
// to the oldest request not answered, and what doesn't fit ends the connection (SFTPC_DEAD).
//
// Pure C, host tested and fuzzed (tests/test_sftpc.c, tests/fuzz/fuzz_sftpc.c).

#ifndef SOS_SFTPC_H
#define SOS_SFTPC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define SFTPC_BLOCK     4096                    // a READ or WRITE
#define SFTPC_READS     4                       // on the way at once: the channel's 16 KB window
#define SFTPC_WRITES    8
#define SFTPC_PATH_MAX  1023
#define SFTPC_NAME_MAX  255
#define SFTPC_LINE_MAX  250                     // of a listing's line: the rest is cut
#define SFTPC_LIST_MAX  2000                    // entries of a listing: the rest is left out
#define SFTPC_NAMES     3                       // entries of a listing taken at a time
#define SFTPC_HANDLE_MAX 256                    // the protocol's
#define SFTPC_IN        (SFTPC_BLOCK + 512)
#define SFTPC_OUT       (SFTPC_BLOCK + SFTPC_HANDLE_MAX + 64)
_Static_assert(SFTPC_OUT >= 2 * SFTPC_PATH_MAX + 64, "a RENAME fits");

typedef struct {
    // As many bytes as there are now, 0 for none; and as many as it takes now.
    size_t (*read)(void *io, void *buf, size_t len);
    size_t (*write)(void *io, const void *buf, size_t len);
    void *io;
} sftpc_io_t;

typedef enum {
    SFTPC_BUSY,             // nothing more now: wait for the network
    SFTPC_DONE,             // it worked
    SFTPC_REFUSED,          // the server said no, or the caller's function did: sftpc_error(). The next operation may start
    SFTPC_DEAD,             // the server doesn't keep to the protocol: close the connection
} sftpc_result_t;

typedef struct {
    bool has_size, has_mode, has_time;
    uint64_t size;
    uint32_t mode, mtime;   // mode with its type bits
} sftpc_attrs_t;
#define SFTPC_IS_DIR(a) ((a)->has_mode && ((a)->mode & 0170000) == 0040000)

typedef struct sftpc sftpc_t;

// A listing's entry: the name, and the server's own line for it (`ls -l`'s), cut if longer; neither
// checked. False to leave out the rest. A name over SFTPC_NAME_MAX isn't given.
typedef bool (*sftpc_name_fn)(void *arg, const char *name, const char *line,
                              const sftpc_attrs_t *a);
// A download's next bytes. NULL, or why not (the operation ends with it).
typedef const char *(*sftpc_sink_fn)(void *arg, const uint8_t *data, size_t len);
// An upload's next bytes, up to `len`; *got 0 at its end. NULL, or why not.
typedef const char *(*sftpc_source_fn)(void *arg, uint8_t *data, size_t len, size_t *got);

struct sftpc {
    sftpc_io_t io;
    uint8_t op, stage;                          // sftpc.c's
    bool dead, eof, failed;
    uint32_t next_id, oldest;                   // the next request's id, the oldest not answered
    unsigned outstanding, drop;                 // of them, and how many answers to pass over
    // The file or directory.
    size_t handle_len;
    uint8_t handle[SFTPC_HANDLE_MAX];
    uint64_t ask, at;                           // offsets: the next request's, the next byte's
    uint32_t block;                             // what the server gives at once
    uint32_t asked[SFTPC_READS];                // the length of each READ on the way, by id
    uint64_t moved;                             // bytes of the file so far, for a progress line
    uint64_t received;                          // bytes from the server, ever
    bool waiting;                               // SFTPC_BUSY because nothing more came, not `packets`
    // Results.
    sftpc_attrs_t attrs;
    char path[SFTPC_PATH_MAX + 1];              // sftpc_realpath()'s
    char error[160];
    // The caller's.
    sftpc_name_fn name;
    sftpc_sink_fn sink;
    sftpc_source_fn source;
    void *arg;
    // The answer being read, and a listing's place in it.
    size_t have, left;                          // bytes in `in`; of the packet, still to come
    uint32_t names;
    unsigned entries;                           // of the listing so far
    bool cut;                                   // it had more than SFTPC_LIST_MAX
    bool in_packet, in_names;
    uint8_t in[SFTPC_IN];
    size_t out_len, out_at;
    uint8_t out[SFTPC_OUT];
};

// Everything zeroed; the first operation is sftpc_init()'s: the version.
void sftpc_init(sftpc_t *s, const sftpc_io_t *io);

// Start an operation, when none runs. Paths are the server's, sent as they are; false (nothing
// started, sftpc_error() says why) for one that is empty or too long.
bool sftpc_realpath(sftpc_t *s, const char *path);
bool sftpc_stat(sftpc_t *s, const char *path);          // follows links; s->attrs
bool sftpc_list(sftpc_t *s, const char *path, sftpc_name_fn fn, void *arg);
bool sftpc_mkdir(sftpc_t *s, const char *path);
bool sftpc_rmdir(sftpc_t *s, const char *path);
bool sftpc_remove(sftpc_t *s, const char *path);
bool sftpc_rename(sftpc_t *s, const char *from, const char *to);
bool sftpc_get(sftpc_t *s, const char *path, sftpc_sink_fn fn, void *arg);
// Made or emptied, then written.
bool sftpc_put(sftpc_t *s, const char *path, sftpc_source_fn fn, void *arg);

// Go on with it, as far as it goes now, or up to `packets` answers; SFTPC_NAMES entries of a
// listing count as one.
sftpc_result_t sftpc_step(sftpc_t *s, unsigned packets);
const char *sftpc_error(const sftpc_t *s);

#endif
