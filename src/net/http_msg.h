// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// HTTP/1.1 messages for the HTTP client (net/http.c): URL parsing, request building and an
// incremental response parser. Pure C (no SDK, no heap), so it's unit tested on the host.
//
// The parser takes the response bytes in whatever pieces they arrive and hands back the body
// as slices of that input, without copying: plain (Content-Length), chunked, or up to the end
// of the connection. It stores the headers (lower-case names, trimmed values) for lookup: those
// that fit, see HTTP_HEADERS_MAX. Everything a server sends is bounded: the headers kept, the
// headers read, chunk-size lines, trailers.

#ifndef SOS_HTTP_MSG_H
#define SOS_HTTP_MSG_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define HTTP_HOST_MAX     63        // as tls_open() takes
#define HTTP_PATH_MAX     511       // path and query
// The response headers kept, together (the status line must fit in it too). A header line that
// doesn't fit, alone or after the ones before it, is read and left out, and the response goes
// on (#1146: sites send single lines of 4 KB and more, a Content-Security-Policy say, that no
// client here uses). http_resp_t.left_out counts them. Never left out unnoticed: a
// Content-Length or Transfer-Encoding line (the parser acts on them: one that can't be read
// whole fails the response), Content-Encoding (http_resp_t.encoding, noted from the line as it
// is read, kept or not) and Location (location_left_out, for the client that follows it).
#define HTTP_HEADERS_MAX  4096
// Room past the kept headers for the line being read, so that a short line (a Content-Length
// or Transfer-Encoding line is under 32 bytes unless a server pads it) is read whole even when
// the store is full. One that still doesn't fit fails the response.
#define HTTP_LINE_SLACK   64
// The status line and headers read, kept or not, 1xx responses before the real one included:
// past this the response fails ("response headers too long").
#define HTTP_HEADERS_READ_MAX (32 * 1024)
#define HTTP_REASON_MAX   63
// The longest URL http_url_parse() can take apart, fragment aside: "https://", the host, a
// port, the path and query. A redirect's target longer than this is refused.
#define HTTP_URL_MAX      (8 + HTTP_HOST_MAX + 6 + HTTP_PATH_MAX)
#define HTTP_REDIRECTS_MAX 5        // hops a client follows at most (http_opts_t)

// --- URLs ----------------------------------------------------------------------------------------

typedef struct {
    bool plain;                     // http:// (only from http_url_parse_any()); else https://
    char host[HTTP_HOST_MAX + 1];
    uint16_t port;                  // 443 (80 for http://) unless given
    char path[HTTP_PATH_MAX + 1];   // starts with '/', includes the query; no fragment
} http_url_t;

// Parse "https://host[:port][/path][?query][#fragment]". Only https; no user:password@, no IPv6
// literals. The path must already be percent-encoded: printable ASCII without spaces.
// Returns NULL, or what's wrong.
const char *http_url_parse(const char *url, http_url_t *out);

// http_url_parse(), and with allow_plain also "http://..." (port 80 unless given; out->plain
// set). Plain http is for callers that check what they get some other way (fetch: the hash);
// without allow_plain an http:// URL is refused as by http_url_parse().
const char *http_url_parse_any(const char *url, http_url_t *out, bool allow_plain);

// Write a parsed URL back as text: "https://host[:port]/path?query", or "http://..." (the port
// only when it isn't the scheme's default). size HTTP_URL_MAX + 1 always holds it. Returns the
// length, or 0 if it didn't fit.
size_t http_url_format(const http_url_t *u, char *out, size_t size);

// --- redirects -----------------------------------------------------------------------------------

// The statuses a client follows: 301, 302, 303, 307, 308 (with a Location header).
bool http_status_redirects(int status);

// A response that is the whole representation, to save as the download: 200 or 203 (#514). Any
// other 2xx (206 Partial Content to a request that asked for no range, 204 No Content, ...) is
// not; it's shown as a status, as a non-2xx is.
bool http_status_complete(int status);

// Resolve a Location header's value against the URL of the request that got it (RFC 3986 §5.2):
// absolute ("https://h/p"), without the scheme ("//h/p", the base's scheme), an absolute path ("/p"), a query ("?q")
// or a relative path ("../p", "p"), with "." and ".." segments removed. A fragment is dropped.
// The result goes to out as text. Returns NULL, or what's wrong: an empty Location, characters
// that must be percent-encoded (spaces, controls, non-ASCII), or a result over HTTP_URL_MAX or
// not fitting in out. The scheme isn't checked here: see http_redirect_target().
const char *http_url_resolve(const http_url_t *base, const char *location, char *out, size_t size);

// http_redirect_target()'s room for the next hop while it is checked: the caller's, as it is too
// large for a frame and needed only for the call.
typedef struct {
    char text[HTTP_URL_MAX + 1];
    http_url_t url;
} http_redirect_t;

// The next hop of a redirect: `url` holds the request's URL and gets the target's. Resolves
// `location` (http_url_resolve(), text in `text`), checks the target's scheme, then parses it
// (http_url_parse_any(): no user:password@, no IPv6, the limits). https is always allowed (from
// http too). Plain http only with allow_plain, and from an https URL also only with
// allow_downgrade (fetch -k), each refusal with its own message. Any other scheme is refused.
// Returns NULL, or what's wrong; on failure *url and text are left as they were (#514: the
// request's URL, still to be logged, isn't half overwritten by a refused target).
const char *http_redirect_target(http_url_t *url, const char *location, bool allow_plain,
                                 bool allow_downgrade, char *text, size_t size,
                                 http_redirect_t *work);

// The file name a URL's path suggests: its last segment (before any query), percent-decoded,
// into out. Returns NULL, or what's wrong: no segment ("https://h/" or ".../dir/"), bad
// percent-encoding, an encoded NUL, or a name that doesn't fit. The name isn't checked as a
// file name here (files/path.h: path_remote_name_check()).
const char *http_url_name(const char *path, char *out, size_t size);

// --- requests ------------------------------------------------------------------------------------

typedef struct {
    const char *method;             // upper-case token: "GET", "POST", ...
    const http_url_t *url;
    const char *content_type;       // NULL: no Content-Type header
    const char *const *headers;     // extra "Name: value" lines, NULL-terminated; may be NULL
    size_t body_len;                // sent as Content-Length when non-zero, or for POST/PUT/PATCH
    bool gzip;                      // Accept-Encoding: gzip, not identity (the caller can decode it)
} http_request_t;

// Write the request line and headers (ending with the blank line) into buf. The client always
// sends Host, User-Agent, Accept-Encoding (identity: no compression, or gzip with
// http_request_t.gzip) and Connection: close.
// Extra headers can't set those, Content-Length or Transfer-Encoding, and can't contain CR, LF
// or other control characters (no header injection). Returns the length, or 0 with *err set.
size_t http_request_build(const http_request_t *req, char *buf, size_t size, const char **err);

// --- responses -----------------------------------------------------------------------------------

typedef enum {
    HTTP_P_STATUS,          // reading the status line
    HTTP_P_HEADERS,         // reading header lines
    HTTP_P_BODY,            // Content-Length body
    HTTP_P_BODY_TO_CLOSE,   // body runs to the end of the connection
    HTTP_P_CHUNK_SIZE,      // chunked: a chunk-size line
    HTTP_P_CHUNK_DATA,
    HTTP_P_CHUNK_END,       // the CRLF after a chunk's data
    HTTP_P_TRAILERS,        // after the last chunk: trailer lines up to a blank line
    HTTP_P_DONE,            // the whole response is in; later bytes are ignored
    HTTP_P_ERROR,           // see http_resp_t.error
} http_parse_state_t;

// How the body is encoded, by the response's Content-Encoding lines, whether or not they were
// kept among the headers.
typedef enum {
    HTTP_ENC_NONE,          // no such line, or `identity`
    HTTP_ENC_GZIP,          // one line: gzip (or x-gzip)
    HTTP_ENC_OTHER,         // anything else: another coding, several of them, a line cut short
} http_encoding_t;

typedef struct {
    http_parse_state_t state;
    bool head;                      // response to HEAD: no body whatever the headers say
    bool ended_by_close;            // the body had no length and ended at the close (eof)
    int status;                     // e.g. 200, once the headers are in
    int minor;                      // HTTP/1.<minor>
    char reason[HTTP_REASON_MAX + 1];
    bool chunked;
    bool has_length;
    uint64_t length;                // Content-Length, when has_length
    uint64_t remaining;             // body or chunk bytes still to come
    uint64_t body_received;
    const char *error;

    // Header store: entries "name:value\n" (name lower-case, value trimmed), HTTP_HEADERS_MAX
    // bytes at most. Also the line buffer while a line is being read.
    char hdr[HTTP_HEADERS_MAX + HTTP_LINE_SLACK];
    size_t hdr_len;                 // stored entries
    size_t line_len;                // the line being read, at hdr + hdr_len: the bytes kept
    bool line_over;                 // the line being read is longer than the room: its end is gone
    unsigned left_out;              // header lines of this response that weren't kept
    bool location_left_out;         // one of them was the first Location (http_resp_location())
    uint8_t encoding;               // http_encoding_t: what the Content-Encoding lines said
    size_t hdr_read;                // bytes of status lines and headers so far
    bool line_cr;                   // last byte of the line so far was CR
    unsigned chunk_line;            // length of the chunk-size or trailer line so far
    uint32_t chunk_size;
    bool chunk_digits, chunk_ext, chunk_ws;
    size_t trailer_bytes;
} http_resp_t;

// Start parsing a response. head: the request was HEAD.
void http_resp_init(http_resp_t *p, bool head);

// Feed len bytes of the response. Returns how many were consumed; the caller feeds the rest
// again. When body bytes are found, *body points at them (inside in) and *body_len says how
// many, at most max_body; the call returns right after them. Otherwise *body_len is 0. Stops
// consuming at HTTP_P_DONE or HTTP_P_ERROR.
size_t http_resp_feed(http_resp_t *p, const uint8_t *in, size_t len, size_t max_body,
                      const uint8_t **body, size_t *body_len);

// The connection ended (cleanly). True if that completes the response; otherwise the response
// was cut short and the parser moves to HTTP_P_ERROR.
bool http_resp_eof(http_resp_t *p);

// How a connection ended, as the transport saw it.
typedef enum {
    HTTP_END_CLOSE_NOTIFY,          // https: the server ended TLS cleanly
    HTTP_END_FIN,                   // the TCP connection was closed (https: without close_notify)
    HTTP_END_RESET,                 // reset, or another error
} http_end_t;

// The connection ended before the parser was done: does that complete the response? A body
// without a length (HTTP_P_BODY_TO_CLOSE) ends at close_notify on https, and at the FIN on plain
// http (where nothing protects it: the caller should say so, see ended_by_close); a FIN without
// close_notify on https, or a reset on either, cuts it short. A body with a length or chunks is
// complete only if it all arrived, as http_resp_eof() says. Returns NULL if the response is
// complete (HTTP_P_DONE), or why not (HTTP_P_ERROR).
const char *http_resp_end(http_resp_t *p, bool plain, http_end_t how);

// True once the status line and all headers are in (state past HTTP_P_HEADERS).
bool http_resp_headers_done(const http_resp_t *p);

// The value of header name (case-insensitive), or NULL. With repeated headers, the first.
// Writes into buf, which must hold the value. Only the headers kept: see http_resp_t.left_out.
const char *http_resp_header(const http_resp_t *p, const char *name, char *buf, size_t size);

// True if the response has header name (case-insensitive) among those kept, however long its
// value.
bool http_resp_has_header(const http_resp_t *p, const char *name);

// The Location a redirect follows: the first one the response had, written into buf. NULL if
// there is none to follow, with *why NULL if the response had no Location at all, and else
// what's wrong: the first one had no room among the headers kept (location_left_out; a later
// one that was kept doesn't stand in for it), or its value doesn't fit buf.
const char *http_resp_location(const http_resp_t *p, char *buf, size_t size, const char **why);

#endif
