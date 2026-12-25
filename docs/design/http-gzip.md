# Compressed answers in the HTTPS client: design note

Status (2026-12-24): **step 1 built** (`http_opts_t.gzip`, `take_decoder()` and
`read_decoded()` in `src/net/http.c`, the `gzip` option and `decoded` in `sos.http`,
`tests/test_http_gzip.c`); not yet run on a board. The user gave the go for the work ("lets
start with compression"); the decisions in §2 are recommendations until the user has read them.

## 1. The problem

`net/http.c` never asks for a compressed answer ("Compressed responses aren't requested",
[http.h](../../src/net/http.h)), so a page comes at its full size. HTML compresses well, and
on the board the download is most of what a person waits for:

| Page | Plain | gzip | |
|---|---|---|---|
| Wikipedia, "Raspberry Pi" | 1385 KB | 189 KB | 7.3 times smaller |
| Wikipedia's front page | 266 KB | 53 KB | 5.0 |
| the Lua manual | 365 KB | 90 KB | 4.0 |
| Hacker News' front page | 34 KB | 6 KB | 6.0 |

(`gzip -6` of the pages as saved on 2026-12-24.) The text browser of sos-apps showed the first
screen of the first of these 8 s after Enter on a Pico Plus 2 W, nearly all of it the download.
Some servers also compress whatever the request says, and such an answer can't be read at all
today.

The decoder is there: `files/gz.c` (zlib's inflate, used by `gunzip`, `tar z` and `unzip`,
fuzzed), streaming, with its memory taken at the start.

## 2. Decisions

| | Decision | Why |
|---|---|---|
| G1 | **Asked for per request**: `http_opts_t.gzip`. Off for every caller there is today. | `fetch` saves what the server sent and prints its hash; `man install`, the time zones and `tls roots add` have their own formats. Nothing changes for them. |
| G2 | **Scripts ask with an option**: `sos.http.get(url, {gzip = true})`, the same in `request`, `post` and `download`. Not the default. | A server that marks a `.tar.gz` as "gzip-encoded" would have it unpacked under a script that wanted the archive. A script that fetches pages asks. |
| G3 | **gzip only** (`gzip`, and `x-gzip` in an answer). No `deflate`, no `br`, no `zstd`. | Every server that compresses does gzip. `deflate` is sent in two incompatible forms; the others need decoders SOS doesn't have. |
| G4 | **The decoder's memory is taken before the request is sent**, and the request asks for gzip only if it got it. Otherwise the request goes as today and the answer comes plain. | Nothing can fail for memory halfway: an answer that is already compressed can't be un-asked. |
| G5 | **The caller gets the data, as with a plain answer**, through `http_read()`; its limits (`max_body`, the card) count the data. The headers stay as the server sent them; `http_decoded()` and the answer's `decoded = true` say that the body isn't what `Content-Length` counted. | One place decodes, and no caller can forget the limit. |
| G6 | **An answer that isn't valid gzip fails the request** ("the compressed answer is damaged: ..."), as a body cut short does. | The data before the damage may have been used already; the end must say so. |

Left out: connections kept open and TLS sessions reused (the other second of every click),
compressed request bodies, and `Accept-Encoding` for `fetch`.

## 3. How

- **The request.** `begin()`, if the caller asked, takes a decoder when
  `heap_admits(gz_heap_sram() + heap_reserve() + TLS_HEAP_NEEDED)`, that is when the heap then
  still has its reserve and the room this connection's handshake is about to need, and only
  then writes `Accept-Encoding: gzip` in place of `identity`. With the decoder taken, the
  largest free block must still be 80 KB (`GZIP_BLOCK_LEFT`): a connection's large blocks have
  to fit in one piece (`tls_admit()`: its window and wolfSSL's block; `tls_admit_setup()`: the
  card's roots file, 64 KB at most, and its margin), and the decoder mustn't be why a
  connection is refused that would have opened without it. If not, the decoder is given back and the request goes plain.
  A redirect's next request uses the same decoder again (`gz_reset()`), after the same checks.
- **The answer.** When the headers are in: `Content-Encoding: gzip` or `x-gzip` with a decoder
  in hand turns decoding on. The parser notes the encoding from the line as it reads it
  (`http_resp_t.encoding`), because the line may not be among the 4 KB of headers kept: a site
  with a long `Content-Security-Policy` before it would otherwise have its compressed body
  handed over as it came. Any other answer gives the decoder back at once (no encoding: the
  usual case for pictures and small answers; another coding, two of them, or a line too long
  to read whole), and is read as today; a caller that asked sees from `http_decoded()` that the
  body is as sent.
- **Reading.** `http_read()` passes each piece of the body (after chunking, as now) to
  `gz_feed()` with the caller's buffer as the output. Input the decoder hasn't taken yet stays
  where it is, in the request's 1 KB receive buffer, and is given again on the next call before
  anything more is read from the connection: the body is still read only as fast as the caller
  takes the data, so TCP's flow control holds as before.
- **The end.** When the body has ended and the decoder holds nothing more, `gz_finish()` says
  whether the data ended cleanly; only then is the request done. A HEAD, a 204/304 and an empty
  body need no gzip data at all.
- **Limits.** A small answer that inflates to a great deal ("zip bomb") makes only as much data
  as the caller reads: `max_body` stops it in a script (32 KB in memory by default), the card's
  free space in a download. The progress floor (4 KB a minute) counts the data handed to the
  caller, not the bytes off the connection: compressed bytes that make no data (gzip allows
  zeros after its end, and a server could send them for ever) end the request as a body that
  trickles does. The time allowed between pieces starts again with each piece of data handed
  over, as for a plain body, and doesn't run while data is in hand for the caller.
- **Time.** Inflate runs on core 0 inside `http_read()`, for at most the caller's buffer a call
  (4 KB for a script): the same work per step as `gunzip`'s.

- **Builds without the card.** zlib is built with the card's commands (`SOS_HAVE_FILES`). A
  build without them has no decoder: `take_decoder()` says no, and every request goes plain.

## 4. Memory

A decoder is 40 KB (`GZ_HEAP`): 7 KB of state and the 32 KB window. On a Pico Plus 2 W the
window goes to the PSRAM pool (`gz.h`), so a request holds 7 KB more of the heap than today. On
a Pico 2 W all 40 KB is heap, taken only when that leaves the reserve (64 KB, and 64 KB for each
handshake under way); with a script's 128 KB in use that will often not be so, and the answer
comes plain. One decoder a request, two user requests at most (`TLS_MAX_USER_CONNS`).

## 5. Tests

- `tests/test_http_gzip.c`, on `http.c` with a scripted connection as `test_http_floor.c` has:
  an answer in pieces of every size, chunked and with a length, read with buffers from 1 byte
  up; no encoding in the answer; no memory for a decoder (the request must not ask); a damaged
  body, a body cut short, data after the end; a redirect before the compressed answer; a small
  body that inflates to megabytes read to a limit; the encoding line after headers that filled
  the store; a body ended by the close; two gzip members; a HEAD and a 304; padding without
  end; a slow caller. All of it well under a second.
- `tests/test_http_msg.c`: what the parser notes of the Content-Encoding lines.
- `tests/test_script_http_ask.c`: the option crosses to core 0.
- One board run on a Pico Plus 2 W: the browser's Wikipedia page with and without the option,
  the same text out, the two times, the heap before and after.

## 6. Steps

1. `http.c` and its test; the option in `sos.http`; docs/lua.md. One PR. (MicroPython's
   `sos.http`, in test builds only, doesn't have the option yet.)
2. sos-apps: `web` asks for gzip (and curl on a workstation, `--compressed`); its README's
   figures after the board run.
