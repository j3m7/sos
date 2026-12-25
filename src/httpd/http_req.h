// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The head of one HTTP request, as the web server reads it (docs/design/httpd.md §4): the request
// line and the headers, taken in whatever pieces they arrive. Pure C (no SDK, no heap), so it's
// unit tested and fuzzed on the host. The bytes are a stranger's: everything is bounded, and
// anything unclear is refused rather than guessed at.

#ifndef SOS_HTTP_REQ_H
#define SOS_HTTP_REQ_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define HTTP_REQ_HEAD_MAX 2048          // the request line and headers, line ends included
#define HTTP_REQ_BLANKS_MAX 4           // bytes of empty lines passed over before the request line

typedef enum {
    HTTP_REQ_MORE,                      // the head isn't complete
    HTTP_REQ_DONE,                      // a GET or HEAD to answer: target and head are set
    HTTP_REQ_REFUSED,                   // status says how to answer
} http_req_state_t;

typedef struct {
    http_req_state_t state;
    uint16_t status;                    // HTTP_REQ_REFUSED: 400, 405, 414, 431 or 505
    bool head;                          // the line starts "HEAD ": the answer has no body, a
                                        //   refusal's neither, whatever is wrong with the rest
    const char *target;                 // the request target, in buf: printable ASCII, no spaces
    const char *host;                   // the Host header's value, in buf ("": an HTTP/1.0 request without)
    bool gzip;                          // Accept-Encoding takes gzip, by name
    uint16_t len;                       // bytes of buf used
    uint16_t line;                      // where the line being read starts
    uint8_t blanks;                     // bytes of empty lines before the request line
    bool in_headers;                    // the request line is complete
    bool http11;                        // HTTP/1.1: a Host header is required
    char buf[HTTP_REQ_HEAD_MAX + 1];
} http_req_t;

void http_req_init(http_req_t *r);

// Take up to n bytes. Returns how many were used: all of them, or fewer once the state is no
// longer HTTP_REQ_MORE (the rest isn't this head's). Nothing is used after that.
size_t http_req_feed(http_req_t *r, const uint8_t *data, size_t n);

#endif
