// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// One connection to the web server: a request read, answered and let go of, with a limit on each
// part of it (docs/design/httpd.md §4, §6, §7). It knows no network: the transport is httpd_io_t
// (§3.1), so that TLS can take plain TCP's place, and so that the host tests can.

#ifndef SOS_HTTPD_CONN_H
#define SOS_HTTPD_CONN_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "httpd/http_req.h"
#include "httpd/httpd_file.h"

typedef enum {
    HTTPD_IO_OPENING,                   // a handshake (TLS); never over plain TCP
    HTTPD_IO_READY,
    HTTPD_IO_CLOSED,                    // after finish(): the client closed too, all acknowledged
    HTTPD_IO_FAILED,                    // reset, or gone
} httpd_io_state_t;

typedef struct {
    httpd_io_state_t (*poll)(void *io);
    int (*read)(void *io, uint8_t *buf, size_t n);          // bytes; 0: none yet; -1: no more
    void (*discard)(void *io);                              // from now on what comes is dropped
    size_t (*room)(void *io, size_t n);     // of n bytes, how many to write() now; 0: wait
    bool (*write)(void *io, const uint8_t *buf, size_t n);  // all of n, or nothing: no room now
    bool (*drained)(void *io);                              // all written is acknowledged
    uint32_t (*acked)(void *io);                            // bytes acknowledged so far
    bool (*finish)(void *io);                               // our side ends; false: try again
    void (*abort)(void *io);                                // at once
} httpd_io_t;

// The time limits (§7), in microseconds.
#define HTTPD_HEAD_US   10000000u       // the head, from the start to its last byte
#define HTTPD_IDLE_US  1000000u        // nothing asked yet, while others wait for a place
#define HTTPD_STALL_US  15000000u       // nothing acknowledged, or lwIP takes nothing
#define HTTPD_TOTAL_US  30000000u       // the whole response, and
#define HTTPD_RATE      8192u           //   a second more for each of these bytes
#define HTTPD_LINGER_US 5000000u        // all acknowledged, until the client closes
#define HTTPD_BUSY_US   1000000u        // a file someone writes, before giving up on it
#define HTTPD_AGAIN_US  20000u          // between two tries, of that or of a write without room

#define HTTPD_CHUNK_MIN 1460            // the least httpd_env_t.chunk_size may be

typedef struct {
    uint32_t requests;                  // answered, whatever the answer
    uint32_t ok, redirected, refused, unavailable;      // 2xx, 3xx, 4xx, 5xx
    uint32_t cut;                       // ended early: a limit, a changed file, a lost client
    uint64_t bytes;                     // of files and lists, written to the transport
} httpd_stats_t;

// What a step needs from the server, and says back.
typedef struct {
    const char *hostname;
    const httpd_conf_t *conf;           // the rules: they may be others in the next step
    uint8_t *chunk;                     // the server's one buffer: nothing lives in it between steps
    size_t chunk_size;
    httpd_stats_t *stats;
    uint64_t (*clock)(void);            // the time now, in microseconds
    bool crowded;                       // other connections wait for a place
    bool card;                          // the card may be used: taken by the first step that does
    bool again;                         // set: more could be done at once
    uint64_t due;                       // lowered to when this connection wants its next step
} httpd_env_t;

typedef struct {
    const httpd_io_t *io;               // NULL: unused
    void *arg;
    uint8_t state;
    bool head, trying;
    bool failing;                       // write() failed though room() was true
    uint16_t status;
    uint32_t acked;
    uint64_t since, total_at, busy_since, at;
    http_req_t *req;
    httpd_file_t *file;
} httpd_conn_t;

// A connection that `io` has just opened. req and file are the caller's memory, which it takes
// back when the step says the connection is over, and req already when c->req is NULL after a step:
// the response head is written then. With either NULL (no memory) the answer is 503.
void httpd_conn_start(httpd_conn_t *c, const httpd_io_t *io, void *arg, http_req_t *req,
                      httpd_file_t *file, uint64_t now);

// Do what can be done now, without waiting. False once the connection is over: the transport
// has been let go of, and c is unused again.
bool httpd_conn_step(httpd_conn_t *c, httpd_env_t *env, uint64_t now);

#endif
