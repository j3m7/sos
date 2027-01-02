# Compressed answers in the HTTPS client: design note

> **Since 2027-01-01** `man install`, `tools/man-install.sh` and `src/man/man.c` are gone, and the
> firmware has no `man`. Where this note speaks of them it describes the time before.

Status (2026-12-25): **both steps built and merged** (`http_opts_t.gzip`, `take_decoder()` and
`read_decoded()` in `src/net/http.c`, the `gzip` option and `decoded` in `sos.http`,
`tests/test_http_gzip.c`; the browser of sos-apps asks for it). Run on a Pico Plus 2 W: it
works, and the answer is the same byte for byte. At first **a download to the card was not
faster** with it: the decoder's pieces came to the card in sizes that made each write several
times as costly. §7 has the measurements and the repair (a body's pieces are whole), with which
the 1.4 MB page of the test takes 3.6 to 3.8 s where it took 7.1 to 8.2 s. The user gave the go for the
work ("lets start with compression"); the decisions in §2 are recommendations until the user
has read them.

## 1. The problem

`net/http.c` never asked for a compressed answer, so a page came at its full size. HTML
compresses well, and on the board the download looked like most of what a person waits for
(§7 says what the download's time really is):

| Page | Plain | gzip | |
|---|---|---|---|
| Wikipedia, "Raspberry Pi" | 1385 KB | 189 KB | 7.3 times smaller |
| Wikipedia's front page | 266 KB | 53 KB | 5.0 |
| the Lua manual | 365 KB | 90 KB | 4.0 |
| Hacker News' front page | 34 KB | 6 KB | 6.0 |

(`gzip -6` of the pages as saved on 2026-12-24.) The text browser of sos-apps showed the first
screen of the first of these 8 s after Enter on a Pico Plus 2 W, nearly all of it the download.
Some servers also compress whatever the request says, and such an answer could not be read
at all (it still can't by a caller that doesn't set the option).

The decoder is there: `files/gz.c` (zlib's inflate, used by `gunzip`, `tar z` and `unzip`,
fuzzed), streaming, with its memory taken at the start.

## 2. Decisions

| | Decision | Why |
|---|---|---|
| G1 | **Asked for per request**: `http_opts_t.gzip`. Off for every caller the firmware has today. | `fetch` saves what the server sent and prints its hash; `man install`, the time zones and `tls roots add` have their own formats. Nothing changes for them. |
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
  the same text out, the two times, the heap before and after. (What was run instead is in
  §7: the download alone, by a script. The browser's own time to a first screen with and
  without the option was not compared.)

## 6. Steps

1. `http.c` and its test; the option in `sos.http`; docs/lua.md. One PR. (MicroPython's
   `sos.http`, in test builds only, doesn't have the option yet.)
2. sos-apps: `web` asks for gzip (and curl on a workstation, `--compressed`); its README's
   figures after the board run.

## 7. Measured on a board

dev-3 (Pico Plus 2 W), main e2349c92, 2026-12-25, as an ordinary user, `sos.http.download` to
the card with and without `gzip = true` (the script is `gz2.lua`, outside the repository):

| | Without | With |
|---|---|---|
| Wikipedia, "Raspberry Pi", 1,384,696 bytes | 6.5, 6.8, 9.2 s | 7.1, 7.3, 7.7, 8.4 s |
| A Wikipedia page of 400,275 bytes | 2.8 s | 2.5 s |

- The two files are the same (SHA-256), and `decoded` is true with the option.
- The decoder's peak was 39,900 bytes under `zlib`, its window in PSRAM; free heap before each
  request was 244 KB either way, and `zlib` was back at 0 afterwards. The handshake took 294 to 449 ms, the headers came after
  about 540 ms.
- **Not measured:** a request that keeps the answer in memory (`sos.http.get`), where nothing
  is written; more than one run of the smaller page; a Pico 2 W.
- What compression does give today: about 80% fewer bytes over Wi-Fi, and answers from
  servers that compress whatever the request says can be read by a caller that asks, when
  the memory for a decoder is free (without it the request says `identity`, and such a
  server's bytes come as they are).

### Why it was no faster: the pieces' sizes

A first guess, from a file copied in Lua, was that the download's open, write and close for
every 4 KB was the cost. Measured, it is not. The same page again on dev-3, on images of main
(444eed10, d07e2ac1) with counters added in the client, the script's file service, the ext4
layer's commits and the card's driver. Seconds; the counts are what the card was asked inside
the write calls:

| | Whole | In write calls | Card writes | Card reads | Waiting for the card |
|---|---|---|---|---|---|
| `fetch` to the card | 3.0 to 3.6 | 1.5 to 1.6 | 372 | 1 | 0.16 |
| `sos.http.download`, plain | 6.3 to 7.0 | 1.6 to 1.9 | 402 | 31 | 0.5 |
| `sos.http.download`, gzip | 7.1 to 8.2 | 5.6 to 5.9 | 1250, 1323 | 676, 677 | 2.8 to 3.4 |
| ... its file kept open (a test switch) | 6.9, 7.0 | 4.9, 5.0 | 1221, 1291 | 655 | 2.7, 2.8 |
| ... and its pieces gathered to 16 KB | 3.9 | 2.2 | 466 | 169 | 0.85 |
| 338 whole 4 KB pieces, `sos.append`, no network | 2.2 | 1.4 | 389 | 0 | 0.14 |
| the same through one `io.open` file | 1.95 | 1.5 | 389 | 0 | 0.14 |

- In the gzip download the network, TLS and the decoder together take under 0.5 s of core 0's
  time (TLS 0.1 s, the decoder 0.3 s): compression does what it should. Opening and closing
  the file for each piece is 0.4 s.
- The card's writes are the rest, and the reason is the pieces' sizes. Core 0 answered each
  request for body data with what it had, up to 4 KB. A plain body nearly always fills the
  answer. The decoder's output doesn't: some answers were short, and from the first short one
  on, every 4 KB the script wrote began and ended inside a block of the file system. The ext4
  layer then reads a sector at each end and writes the piece as three or four card commands,
  none of which goes on with the driver's open write, so each waits for the card.
- Whole 4 KB pieces written back to back are fast whether the file stays open or not (the last
  two rows), so neither the open and close nor the pace of the writes is the cause, and
  keeping the file open doesn't repair it (the fourth row).
- The ext4 commits are 5 to 8 a download and 0.2 to 0.5 s in every row. A write request waits
  1 to 2 ms before core 0 takes it up, 0.3 to 0.7 s a download, in fast and slow rows alike.

**The repair** is in the answer, not in the write: `serve_http_read()` holds a partly filled
piece until it is full or the body ends (`script_http_piece()` in
`src/script/script_http_ask.c`, with its tests in `tests/test_script_http_ask.c`). Every
piece but the last is then a whole 4 KB, for `sos.http.download` and `sos.http.get` alike and
for Python's. What a script sees, and when:

- A body comes to a script only when all of it has come, as before. The timeouts are
  `http_read()`'s, which is still called in every pass, and a stop is looked for first in
  every pass.
- A body over `max_body` is still refused as soon as it is over: each request for a piece
  says how much more the script takes, and a held piece that is already more than that is
  given at once. Without that, a server that sent too much and then nothing would have kept
  the script waiting for its timeout.
- A download that is stopped (Ctrl-C) leaves its `.part` as before, now without the last
  bytes that had not made a whole piece: up to 4095 fewer, and no `.part` at all when less
  than one piece had come.

It takes 4 bytes of SRAM (the count held) on both boards. How the file is made and put in
place, and what a failure removes, is as it was.

**With it** (dev-3, d10902c9, the same page, three runs of each `sos.http.download` and one
`fetch`, every file's SHA-256 the same, no card errors; "before" is the images with counters
above):

| | Before | With whole pieces |
|---|---|---|
| `sos.http.download`, gzip | 7.1 to 8.2 s | 3.6, 3.6, 3.8 s |
| `sos.http.download`, plain | 6.3 to 7.0 s | 6.7, 6.7, 6.8 s |
| `fetch` to the card | 3.0 to 3.6 s | 3.1 s |

A compressed download now takes about half of what it did, and about half of a plain one by
a script. The plain download is where it was, as expected: its pieces were nearly all whole
already.

Left as they are:

- A write that isn't a whole block is as costly as before in the ext4 layer, for whatever
  else makes one (`sos.append` with pieces of odd sizes).
- A plain download by a script takes about 6 s where `fetch` takes 3 for the same page. That
  time is spent waiting for body data, not on the card; these counters don't say why.
- Keeping the download's file open and writing 16 KB at a time would save about 0.5 s more,
  for a buffer of that size and new cases at a cancel and on a full card.
