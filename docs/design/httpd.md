# A web server for users' files: design note (#1441)

Status (2026-12-25): **all five steps of §13 are built**: the server, its command, starting at
boot, the rules file (#1548) and directory listings (#1618). The decisions in §2 are the user's, from
#1441 and the discussion of 2026-12-22, 8 to 10 and 12 to 14 as recommended. Decision 11 is this note's
own. One independent review of step 1 and of this text
against the code is folded in. A figure marked *estimate* hasn't been measured. It builds on
[permissions.md](permissions.md) (owners and modes) and [groups.md](groups.md), both built.

## 1. The problem

Programs on the board write results a browser could show: the solvers in sos-apps (vlm, foil)
write Plotly figures as JSON, which a static page draws. Today the files must be copied off by
SFTP first. A small read-only HTTP server lets a browser on the local network load them from the
card: `http://sos/~alice/?f=vlm.json`.

**Out of scope:** uploads, POST, scripts, ranges, conditional requests, logins. Directory listings
were too, until #1618 (§6.1). HTTPS isn't built, but the design keeps its place (§10).

## 2. Decisions

| # | Question | Answer |
|---|---|---|
| 1 | What is served | **Taken:** `/~<user>/<path>` from `<home>/public_html/<path>`; every other path from one system directory. `GET` and `HEAD` only |
| 2 | Whose rights | **Taken:** a user's files are read with that user's credential |
| 3 | Ownership | **Taken:** `public_html` and everything on the path below it is that user's, and **not writable by group or others**; otherwise 404. Since groups exist, a group's write bit refuses as others' does, as sshd's StrictModes |
| 4 | Who controls it | **Taken:** root starts and stops it; off by default; a setting starts it at boot. Users publish by making `public_html` |
| 5 | Who may read | **Taken:** anyone who can reach the board. No limit on clients |
| 6 | HTTPS | **Taken:** not now; the HTTP code sits on a transport interface so that it can be added (§10) |
| 7 | Build option | **Taken:** `SOS_FEATURE_HTTPD`, wired as `MAIL` and `LUA` are (§11) |
| 8 | Where the paths are set | **Taken (changed #1441):** fixed, `/var/www` and `/var/conf/httpd.conf`, not settings in flash. The sealed record is nearly full (§8) |
| 9 | Rights for `/var/www` | **Taken (changed #1441):** read as "nobody" (`FS_USER`), not as its owner. Its owner is root, whose credential passes every test, so `chmod 0600` there would hide nothing |
| 10 | Unpublishing one file | **Taken:** a user's file is served only if it also has the read bit for others, so `chmod 600 file` takes it off the web. New files are 0644, so they are served as made |
| 11 | Open files | **This note's:** the file being sent stays open but gives way to anyone (§6) |
| 12 | Names starting with `.` | **Taken:** never served |
| 13 | A home that group or others can write | **Taken:** its `public_html` isn't served. Otherwise a member of a group alice opens her home to could rename her `private` to `public_html`, and all of it, being hers, would pass §5 |
| 14 | The `Host` header | **Taken:** a request is answered only when `Host` is an IPv4 address, the hostname, `<hostname>.local`, or a name the rules file adds (step 4); otherwise 421. Otherwise a website anywhere could point its own name at the board (DNS rebinding) and read what is published through a visitor's browser |
| 15 | Directory listings (#1618) | **Taken (2026-12-25):** a directory without an `index.html` can show a page of what is in it. **Off by default:** only `listings on` in the rules file turns it on. Without that line, or without the file, the answer is the 404 there always was. The page has no script and its names come in the card's order, unsorted |

## 3. Shape

New directory `src/httpd/`:

| File | What it does | Tested by |
|---|---|---|
| `http_req.c` | the request head: an incremental parser. Pure C, no heap | host tests, a fuzzer |
| `httpd_path.c` | the request's path to a user and a path below their directory. Pure C | host tests, a fuzzer |
| `httpd_host.c` | the names it answers to (decision 14). Pure C | host tests |
| `httpd_list.c`, `httpd_page.c` | a directory being listed, and its page (§6.1). The page is pure C | host tests, a fuzzer |
| `httpd_file.c` | the ownership check, opening, reading a chunk | host tests over the in-memory and ext4 backends |
| `httpd_conn.c` | one connection's states and time limits, over `httpd_io_t` | host tests with a fake transport and clock |
| `httpd_tcp.c` | `httpd_io_t` over lwIP: the listener, accept, windows | the board |
| `httpd.c` | the server: its connections, their memory, start and stop, `httpd_poll()` | the board |
| `httpd_conf.c` | the rules file's text, and what it says about a file. Pure C | host tests, a fuzzer |
| `httpd_rules.c` | reading it from the card, and whose it must be | host tests |
| `httpd_cmd.c` | the `httpd` command | host tests |

`httpd_poll()` joins the main loop beside `sshd_poll()`. Everything runs on core 0; lwIP's
callbacks, which run in interrupt context, only record what happened, copy received bytes into a
buffer that is there already, and wake the loop (§6). They never allocate, log or touch the card.

`src/net/http_msg.c` is the client's: it parses responses. The server's request parser is a new
file, not a mode of that one.

### 3.1 The transport

The HTTP code calls only this, and includes neither lwIP nor wolfSSL:

```c
typedef enum { HTTPD_IO_OPENING, HTTPD_IO_READY, HTTPD_IO_CLOSED, HTTPD_IO_FAILED } httpd_io_state_t;

typedef struct {
    httpd_io_state_t (*poll)(void *io);                        // advances it; OPENING: a handshake
    int    (*read)(void *io, uint8_t *buf, size_t n);          // bytes; 0: none yet; -1: no more
    void   (*discard)(void *io);                               // from now on what comes is dropped
    size_t (*room)(void *io, size_t n);                        // of n bytes, how many now; 0: wait
    bool   (*write)(void *io, const uint8_t *buf, size_t n);   // all of n, or nothing
    bool   (*drained)(void *io);                               // everything written is acknowledged
    uint32_t (*acked)(void *io);                               // bytes acknowledged so far
    bool   (*finish)(void *io);                                // our side ends (§7, Closing)
    void   (*abort)(void *io);                                 // at once, and its memory back
} httpd_io_t;
```

- **`OPENING`** lasts no time over plain TCP. TLS needs it for the handshake.
- **`read()` tells the end of the input** apart from a closed connection: a client may close its
  side once it has sent its request, and still gets its answer.
- **`write()` takes all or nothing** and keeps what it took. wolfSSL wants an interrupted write
  repeated with the same bytes; the TLS transport can do that inside, and the HTTP code never
  has to know.

The client side has the same split: `tls_open_plain()` gives `fetch` plain TCP behind the TLS
interface ([src/tls/tls.h](../../src/tls/tls.h)).

## 4. Requests

- **Limits:** the request line and headers together are at most 2 KB (else 431), and the decoded
  path at most 255 bytes (else 414) and 32 directories (else 404, and `httpd check` says why).
  Bytes past the head are read and dropped until the connection ends (§7, closing).
- **Methods:** `GET` and `HEAD`; any other gets 405 with `Allow: GET, HEAD`. A request with a
  body (`Content-Length` above 0, or `Transfer-Encoding`) gets 400. So does a whole URL as the
  target (`GET http://sos/ ...`): RFC 9112 has servers take it, but only proxies are sent it.
- **Versions:** HTTP/1.0 and 1.1; any other gets 505.
- **`Host`** (decision 14): any case, a port after it ignored. Two of them, or none in an HTTP/1.1
  request, get 400 (RFC 9112 §3.2); none in an HTTP/1.0 request is let through, as no browser sends
  that. The 421 page says which names work.
- **The path**, in this order: cut at the first `?`; percent-decode once; refuse a NUL, a
  decoded `/`, a control character or a bad escape (400); split at `/`; refuse an empty
  segment, `.`, `..` and any segment starting with `.` (404). Decoding comes before the checks,
  so `%2e%2e` is `..`, and happens once, so `%252e` stays the name `%2e`.
- **A directory** passes §5's walk first, so that a 301 never tells of one that is refused. Then it
  gets its `index.html` if the path ends in `/`; without the `/`, a 301 to the
  same path with it, so that relative links in the page work. The path in `Location` is built from
  the checked segments and encoded again; the query, printable ASCII, is kept, so
  `/~alice?f=vlm.json` works. With empty segments refused it can't start with `//`, which a
  browser would take for another host. The response's head is built in the chunk buffer (§6);
  a `Location` that doesn't fit there gets 414.
  With `listings on` (decision 15), a directory that has no `index.html` gets a page of its contents
  (§6.1) instead of the 404.
- **Responses** carry `Content-Type` (by extension; `application/octet-stream` if unknown),
  `Content-Length`, `Connection: close` and `X-Content-Type-Options: nosniff`. `.json` files also
  get `Cache-Control: no-cache`, built in, so that a solver run again shows its new results.
- **One request per connection** now, but the connection's states form a loop (read a head, send
  a response, then close *or* read the next head), so keep-alive is a change of one condition.
  §10 says why that matters.

| Status | When |
|---|---|
| 200, 301 | above |
| 400, 405, 414, 431, 505 | a request it can't or won't read |
| 421 | a `Host` that isn't the board's |
| 404 | no such file; no such user; no `public_html`; refused by §5; not readable |
| 408 | the head didn't arrive in time (§7) |
| 503 | no card; no memory; too many files open; the file is being written (`Retry-After: 1`) |

**A 404 has one form**, whatever the cause: the same bytes, so the answer doesn't tell which
users exist. The time it takes may, since a real user costs lookups on the card. That is
accepted: the names aren't secret from someone already on the network who is that patient, and
SSH doesn't depend on them.

## 5. From a path to a file

For `/~<user>/<path>`:

1. `files_user_uid(user)`. No such user, root or `nobody`: 404.
2. `files_cred_own(uid)`. NULL (no record left for this user): 404. Never `files_cred_of()`,
   which falls back to "nobody".
3. The home is `/home/<user>`, built here. **Not `files_home_dir()`**: without a usable home that
   returns `/`, and the server would look for `/public_html`.
4. `fs_stat()` with the user's credential on the home, on `public_html`, on each directory below
   it and on the file. Each must be the user's (`st.uid == uid`), and none may have a write bit for group or others (`mode & 022`), sticky or not. A file must be
   a regular one with the read bit for others (decision 10). A target that is a directory
   passes the walk as one, then its `index.html` as a file, or gets the 301.
5. `fs_open()` with the user's credential, in the same step of the main loop as the file's own
   check. Nothing on core 0 runs between the two, so the file that was checked is the one that is
   opened; `fs_file_id()` is compared with the stat's all the same. The directories above it were
   checked in earlier passes (§6) and aren't checked again: only their owner or root could have
   changed one since, as nobody else may write in them.

Any failure of the file layer is a 404, but no card, no memory, a busy file and a full open-file
table (503): `FS_INVAL` too, which a name with a `:` gets. The full path can be about 300 bytes
(`/home/<16>/public_html/<255>/index.html`), more than the 256 the file commands' buffers hold.

`files_untrusted_why()` ([src/files/untrusted.c](../../src/files/untrusted.c)) is close but not
this test: it looks at the file and one directory only, accepts root's files and allows a sticky
directory. #1441 wants the user's own files only, so that a stray copy isn't published.

**The home is tested for its owner and for writers** (decision 13), not for who may read it: homes
are 0700, and the user's credential enters them.

**For every other path**, the same walk from `/var/www`: each part must be root's, with no
write bit for group or others, and `FS_USER` does the reading (decision 9).

**Links need no code.** The file layer follows no symbolic link, in the middle of a path or at its
end, and makes none ([ext4.md](ext4.md) §4.7). Host tests hold that for the server.

**A card that isn't adopted** refuses every ordinary credential, so everything is 404. **An
encrypted card** needs nothing: the board unlocks its own card at boot with nobody logged in. Its
published files are readable on the network from then on, which is what publishing means; the
manual page says so.

## 6. Sending a file

**The file stays open while it is sent, and gives way.** A replace or a remove is refused
(`FS_BUSY`) while an ordinary handle has the file open, and so is an open to write: one slow browser
would make a solver's `sos.rename(tmp, "vlm.json", true)` fail. So the server opens it with
`FS_O_YIELD` ([src/fs/fs.h](../../src/fs/fs.h)): such a handle refuses nobody, and is revoked when
someone takes the file. For each chunk:

1. wait until the transport has room for a chunk;
2. read, from the handle the look-up opened (§5). If it was revoked: open the name again, and compare the card
   (`fs_card_id()`), identity, size and time with what was found (§5);
3. write the chunk to the transport.

- **If the file changed**, the connection is aborted. The browser then reports a failed load,
  not a file made of two halves. Reloading gets the new one.
- **What this misses:** a file rewritten in place, to the same size, with the same time (two
  writes by SFTP that both set the same date). Apps should write a new file and rename it over the old one, as #1441
  says; then the identity differs. And §5 isn't run again for each chunk, so a `chmod 600`
  counts from the next request.
- **If a writer has it** at the first open, it is tried again for up to 1 s, then 503. In the
  middle of a transfer, the same wait, then an abort.
- **Why not open it for each chunk**, as this note first had it: on the Pico 2 W, whose ext4 cache
  is 8 blocks, the lookup cost 85 ms a chunk, so a download crawled at 18 KB/s. Counted on the host
  with that cache, a chunk took 21 reads of the card, and 3.4 from an open file. A larger chunk would
  have shared the 21 among more bytes, for memory a connection.
- **What an open file costs others:** a place in the open-file table, 4 at most of the 12 ordinary
  users have. A client that stops reading gives it back after 15 s; one that keeps taking a little
  holds it until the whole response's limit (§7), about 21 minutes for 10 MB. And while any file is
  open, everyone's opens, removes and renames look their path up once more, to ask the table (not
  measured).
- **The file, or a directory above it,** renamed or closed off doesn't stop a transfer that is running: like
  the `chmod`, it counts from the next request, or from when the file is opened again. This holds
  from the look-up on, also before the first chunk is read.

**One buffer serves every connection.** lwIP copies what it sends (`LWIP_NETIF_TX_SINGLE_PBUF`),
so once a chunk is written the buffer is free. It is 2 segments (2,920 bytes), of class
`FS_HEAP_FILES`.

**One chunk per pass of the main loop**, connections in turn, so SSH and the console wait for at
most one card read: about 4 ms at the 719 KB/s measured on the Pico 2 W, plus the lookup
(*estimate*).

**One name of the path per pass** while a file is looked up (§5): each is a walk from the card's root,
so a path of many directories checked in one pass would hold the loop for seconds. `httpd check` takes
the same steps, as a job.

**The loop has to be woken.** It sleeps up to 100 ms, so without a wake a download would crawl at
one chunk per sleep, about 29 KB/s. The accept, receive and sent callbacks wake it with a class of
their own, `WAKE_HTTPD` ([src/core/loopwake.h](../../src/core/loopwake.h)), whose passes are at least
`LOOP_GAP_US` apart, as `WAKE_SSH_PRE`'s are: strangers cause them. `loop_sleep()` names
`WAKE_SSH_PRE` alone for that, so its mask changes too, and `WAKE_CLASSES`.

### 6.1 Listing a directory

With `listings on`, for a path that ends in `/`:

**When.** The directory passed §5's walk, and passes it again as it is opened, the look at its `index.html` said that there is no such name,
and others may read the directory (`mode & 004`). In every other case it is the 404. So:

- an `index.html` that is there and isn't served (`chmod 600`, not the user's, a directory) still gives
  the 404. Taking a page off the web must not put a list in its place;
- `chmod 711 <directory>` keeps one directory from being listed and goes on serving its files, as
  decision 10 does for a file. An `index.html` does it too.

**What is listed.** What a request for it would be given, by the same tests as §5, on the owner, mode
and kind that `fs_readdir()` gives with each name, so no entry needs a second look: files that are the
user's (root's under `/var/www`), that no group or other can write and that others can read
(and their owner, with whose rights they are read);
directories likewise, but for the read bit, which serving what is in them doesn't need. Left out as
well: names that start with `.`, names with a control character, and those whose path would be past §4's
limits, or, directly in `/var/www`, that start with `~`, since a request for them is refused or means
something else. A directory whose own list or page would be a 404 is still
shown, as its files may be served and a request for it without the `/` gets the 301. A `.gz` copy is a
file with a name of its own, and is shown.

**The page** is HTML in UTF-8: a title with the path, a link to the parent (not at the top of a
`public_html` or of `/var/www`), and a table row for each name with its size and the date in the
board's time zone. A `/` follows a directory's name.

- **A name is somebody else's text.** Shown, `&`, `<`, `>`, `"` and `'` are escaped, and bytes that
  aren't UTF-8 become U+FFFD. In the link, every byte but letters, digits and `-._` is
  percent-encoded, and the link starts with `./`, so that a name such as `javascript:x` can't be read
  as a scheme.
- **Headers:** `Content-Type: text/html; charset=utf-8`, `Cache-Control: no-cache`,
  `Connection: close`, `nosniff`. The rules file's `header` lines go with files, so not with this page.
- **`HEAD`** opens the directory, so that its status is `GET`'s, and sends the same head.

**Order.** As the card gives them: ext4's hash order (ext4.md §4), which looks random. Sorting them on
the board would take memory for a stranger's request that grows with the directory. The first version's
page had a script that sorted the rows in the browser; the user had it taken out (2026-12-25), so there
is no script in the page and nothing sorts it.

**How it is made.** The directory is opened once and stays open. Each pass of the main loop reads at
most 4 entries into a buffer, and none once 5 ms have gone by, and writes when the buffer has a full
segment or the list is at its end. Measured on the boards with 1,000 files of 45-character names
(2026-12-25); a name whose inode isn't in the cache takes a read of the card, or several, so one name
alone can be over the 5 ms:

| | a pass, mean | longest | over 10 ms | the page |
|---|---|---|---|---|
| Pico 2 W, 4 entries a pass | 9.0 ms | 25 ms | 58 % | 3.6 s |
| **Pico 2 W, and 5 ms at most** | 5.9 ms | 15 ms | 4 % | 4.2 s |
| Plus 2 W, 4 entries a pass | 3.1 ms | 22 ms | 3 % | 1.5 to 1.9 s |

A directory of 100 took 0.3 s on the Pico 2 W. With two such lists of 1,000 running all the time, the
median echo of typing over SSH went from 19.5 to 24.2 ms there.

**Memory.** The buffer is a segment and the longest line (a 255-byte name, 3 bytes for each in the link
and up to 6 shown): 4.2 KB, with the directory's handle and the entry last read (296 bytes) about
4.5 KB, for a listing only and of the same class as the head's buffers. The receive buffer (2.9 KB) is
gone by then. No memory, or less than the 64 KB reserve left: 503. Four listings at once take about
31 KB with their connections, against §7's 24 KB at most.

**Length.** It isn't known at the start, so there is no `Content-Length`: the page ends when the
connection does (RFC 9112 §6.3), for HTTP/1.0 and 1.1 alike. A listing that fails on the way is
aborted, a reset and not an end, so a browser can tell that it is cut. Chunked coding would say the same
thing in more code.

**Limits.** 1,000 entries are read, the ones left out counted, so that a directory of hidden files costs
no more than another. The page then ends with a line that says that there are more. The time limits are
§7's; the whole response gets its 30 s, and 1 s more for each 8 KB as they are made.

**What an open directory costs others:** one of the 24 handles that ordinary users have between them.
It isn't in the open-file table, as a file is: the backend keeps a cursor, so nobody's remove, rename
or create waits for it or is refused. With no handle free: 503.

**When the directory changes** meanwhile, each name that was there all the time is listed once, and one
made or removed on the way may or may not be. If the directory itself is removed, or the card goes, the
connection is aborted. As with a file, a `chmod` counts from the next request.

**`httpd check <path>/`** says that a directory would be listed, or why not: listings are off, there is
an `index.html` that isn't served (and why), or others can't read the directory. `httpd` says whether
listings are on.

## 7. Memory, connections and time limits

**Connections:** 4 are served at once, enough for a page and its data. lwIP's backlog counts only
half-open connections: a fifth is handed to the accept callback as soon as it is open. So the
callback holds up to 2 with `tcp_backlog_delayed()`, which keeps them counted in the listener's
backlog of 2, and the loop takes the oldest when a slot is free. One that finds a slot free isn't
held, so it doesn't stand in the way of a browser's next connection. While others wait, an open
connection that has asked nothing for 1 s gives up its slot: browsers open some ahead of need. While one waits its bytes are
refused and lwIP keeps them; its 10 s for the head start when it gets a slot, and it is reset if it
has waited 30 s. With 2 waiting or half-open, lwIP drops further SYNs and the client tries again,
about 1 s later. That also holds while slots are free, for connections half-open at the same moment: step 2 looks at
that.

**Receiving.** The accept callback holds the window to 2 segments (`tcpwnd_hold()`,
[src/net/tcpwnd.h](../../src/net/tcpwnd.h)); lwIP would open it to 16. The head's buffer is heap, so
the loop allocates it. Until then the receive callback refuses the data (`ERR_MEM`) and lwIP keeps
it. With the buffer there the loop has lwIP offer it again at once: its own next tick may be 50 ms
away, and 77 of 80 requests came before their buffer (measured on a Pico 2 W, one connection each).

A segment refused that way may hold **one** packet buffer; a waiting connection that offers more is
reset.

**Segment size.** A client whose segments would be under 536 bytes, IPv4's least, is reset, and the
send budget counts whole segments, as lwIP allocates them even for a few bytes
(`LWIP_NETIF_TX_SINGLE_PBUF`). So the head isn't sent on its own: the start of the file fills its
segment.

**Closing.** lwIP answers `tcp_close()` with a reset if the application hasn't taken all the data, and
again if bytes come after it; the browser would then lose the 405 or 414 it was sent. So:

1. After the last byte, `tcp_shutdown()` of the sending side only. Go on reading and dropping.
2. When everything sent is acknowledged, the client has 5 s to close its side. Until then the 15 s
   stall limit holds.
3. **The client closes.** The receive callback is called with no data. If our side is shut and
   everything sent is acknowledged (`tcp_sndbuf(pcb) == TCP_SND_BUF`), it takes its callbacks off
   the pcb and forgets it there and then: lwIP finishes it, and may free it at any moment without
   telling us (TIME_WAIT), so the loop must not touch it later. If data is still unacknowledged, the
   pcb stays in its slot with its callbacks, under the 15 s stall limit, or it would hold send
   memory outside the server's budget; the sent callback forgets it once the last data is
   acknowledged. If the client had closed first, the pcb ends through the error callback instead. As
   everywhere in lwIP, that callback means the pcb is gone already.
4. **The 5 s run out:** `tcp_abort()`, never `tcp_close()`. Nothing is lost, as all was acknowledged.
   A `tcp_close()` would leave the pcb in FIN_WAIT_2 for up to 20 s with its slot free again, and
   lwIP doesn't reclaim that state for a new SSH connection: clients that never close could then
   fill the pool and keep SSH logins out.

So a pcb of the server's is in a slot, waiting, half-open, or in a state lwIP reclaims.

**Packet buffers.** The pool has 12. Connections that others open and haven't logged in on, the
web server's among them, keep at most 3 of them together for segments out of order, 2 each
([src/net/README.md](../../src/net/README.md)). A waiting connection adds the one above.

**TCP connections in lwIP.** `MEMP_NUM_TCP_PCB` is 12 for the whole board, and SSH, its refused and
half-open connections and the board's own already account for 11
([config/lwipopts.h](../../config/lwipopts.h)). With the server built it becomes 18: 4 open and 2
half-open more, about 200 bytes each. The server closes first, so its connections pass through
TIME_WAIT; lwIP reuses those when the pool runs out. The listener gets `TCP_PRIO_MIN`, which its
connections inherit and, unlike sshd's, keep, so if the pool does fill, an outgoing connection
(mail, fetch, time) takes one of the server's, never the reverse.

**lwIP's send memory.** `MEM_SIZE` is 32,000 bytes and its comment accounts for 26,180. All of the
server's connections together may have 4 segments queued (4 x 1,540 = 6,160 bytes), and
`MEM_SIZE` grows by that much. The budget is shared, so four downloads take no more than one.
A connection gets one or two of its own full segments at a time, since a client may take its time to
acknowledge a short one, and at most half the budget, also when it is alone: a client that goes away holds its
share for up to 15 s, and would otherwise stop all who come after it. The turn at the card goes round,
so whoever waits for room comes before the one that had it last.

| Memory | Pico 2 W and Plus 2 W |
|---|---|
| Static, when built | 7.7 KB (measured, Debug): `MEM_SIZE` 6.2 KB, pcbs 1.2 KB, the slots. Flash: 12 KB |
| Heap, started and idle | the rules, 0.8 KB; none without a rules file |
| Heap, per connection | 2.5 KB while the request is looked up: the head's buffer (2 KB), the path and the file's handle; and 2.9 KB more to receive with, until the head is in. 0.5 KB once the response head is written, when the head's buffer is given back |
| Heap, while any is open | the chunk buffer, 2.9 KB |
| **Heap, 4 connections** | **5 KB sending, 24 KB at most** (all 4 heads still coming in) |

So it fits both boards. A connection is taken only while the heap's 64 KB reserve stays free;
otherwise it gets a 503 from static text.

**Time limits**, each of them total and not only idle, since #532 was the clients' version of
this mistake:

| Limit | First figure |
|---|---|
| the head, from getting a slot to its last byte | 10 s, then 408 |
| no byte acknowledged while sending, or lwIP takes none | 15 s, then abort |
| the whole response | 30 s plus 1 s for each 8 KB, then abort |
| all acknowledged, until the client closes | 5 s, then abort |

**What this doesn't stop:** someone on the network can keep all 4 connections busy and shut
others out of the web server. Decision 5 accepts that. They must not be able to slow SSH, mail or
the console noticeably, and step 2 measures that.

## 8. Settings

**One byte: start at boot** (`httpd_on`), with the system's settings
([settings-store.md](settings-store.md) §4). When they can't be read, the server stays off and
the log says why; `httpd` then says it doesn't know. `config reset` erases it. #1441 also wanted the system directory and the rules file's path
in flash.

They are constants in `core/cardpaths.h` instead:

- `/var/www`, `root:root` 0755, made and put right at mount like the rest of the layout;
- `/var/conf/httpd.conf`. `/var/conf` is root's alone.

Nothing is lost in safety: only root can change either place, as only root can change the
settings. Builds without the server keep the field, so a board keeps its setting across
images.

**The rules file** is read at start and by `httpd reload`. A file with an error is
refused whole: the old rules stay, and the message names the line. A file that isn't root's, or that
group or others can write, is refused too. Every setting has a default, so no file is needed.
At a start there are no old rules, so with a file it refuses the server doesn't start. At boot the card
may not be mounted yet: the server listens, and reads the file as soon as there is a card (one that
is wrong stops it, with a line in the log; one that can't be read just then is tried again each second,
with the defaults until then).

```
# /var/conf/httpd.conf
type    .csv   text/csv
header  *.html Cache-Control: max-age=60
userdir public_html
connections 4
gzip    on
```

- `header` refuses a name or value with a control character, and the names the server sets
  itself (`Content-Length`, `Connection`, `Transfer-Encoding`, `Location`, `Content-Type`,
  `Content-Encoding`, `X-Content-Type-Options`). The pattern is for a file's last name, `*` standing
  for any characters. The headers go with files, not with refusals or redirects. Of two rules that give a
  file the same header, the later counts, and a `Cache-Control` takes the place of the built-in one.
- `userdir` is one name: no `/`, not starting with `.`, at most 32 bytes.
- `host sos.lan` (repeated) adds a name to those the server answers to.
- `connections` is 2 to 4. A reload cuts nobody off: with fewer, the next one waits longer.
- `listings on` (decision 15, §6.1): a directory without an `index.html` shows what is in it.
  Off without the line.
- `gzip on`: when the client accepts gzip and `<file>.gz` passes §5 as well, it is sent with
  `Content-Encoding: gzip` and the plain file's type. This is how `plotly.min.js` (3.5 MB, about
  1 MB compressed) can live on the card. A copy that is refused, or being written, gives the file
  itself. The two aren't compared, so whoever changes the file makes the copy again, and whoever takes it off the
  web does so to the copy, which is a file with a name of its own. With `gzip on`
  every file carries `Vary: Accept-Encoding`.
- **Limits:** 4 KB of file, 16 types, 8 headers, 4 hosts, and 640 bytes of text for them all, so that a
  response's head always fits in the chunk buffer.

**The rules of §4 and §5 can't be changed by the file.**

## 9. The command

| Command | Who | What |
|---|---|---|
| `httpd` | everyone | running or not, whether it starts at boot, the port, connections now, and counts since the start: requests, by status, bytes, refused |
| `httpd start`, `httpd stop` | root | now, until the next boot |
| `httpd on`, `httpd off` | root | at boot too: saves the setting, and starts or stops it now |
| `httpd reload` | root | reads the rules file again |
| `httpd check <path>` | everyone, for their own files | why a URL's file would or wouldn't be served |

`httpd check` is there because every refusal looks the same from outside: it names the first part
of the path that fails §5 and why ("public_html/data: group can write it"). A user may ask only
about their own `/~<user>/`, root about any.

**The log** gets starts, stops and changes of the setting (`daemon`). Requests aren't logged one by
one: anyone could fill the log and wear the card. `httpd` shows the counts instead.

## 10. Adding HTTPS later

The HTTP code wouldn't change. What it would take:

- **A second transport** beside `httpd_tcp.c`, over wolfSSL's server side. That side is compiled
  out today (`NO_WOLFSSL_SERVER`, [config/user_settings.h](../../config/user_settings.h)), and
  `tls.c` is a client only. It would be new code reading a stranger's bytes before any login: it
  needs its own fuzzer, as sshd's has.
- **A second listener.** The listener's state is a record (port, transport), not globals, so there
  can be two.
- **Memory.** A client handshake is admitted only with 64 KB of heap free. A server's has to be
  measured, and a browser may start four at once. Probably one handshake at a time, and perhaps
  the Plus 2 W only.
- **Keep-alive.** Session resumption is off in our wolfSSL build, so each new connection would
  cost a full handshake. §4's loop is ready for it.
- **A certificate, the hard part.** Public authorities don't issue for private addresses or
  `.local` names. That leaves a self-signed certificate, with the browser's warning, or an
  authority of one's own installed on every device. Either way a key to keep and dates to renew.

**When it becomes necessary:** what is served now is public, so TLS would only stop someone on the
network from altering it. Logins or private files would change that, and must not come before
HTTPS. They would also need the users' pages kept apart from any page with rights: every
`/~<user>/` shares one origin, so one user's script can act as another's page.

## 11. The build option

`SOS_FEATURE_HTTPD`, seen in C as `SOS_HAVE_HTTPD` ([cmake/features.cmake](../../cmake/features.cmake)):

- **As `MAIL`:** it needs the card, so it is ON by default with one, OFF without, and asking for it
  on a build with no carrier is a configure error (the `foreach(f MAIL)` check becomes
  `foreach(f MAIL HTTPD)`).
- **Off, nothing of it is in the image:** no `src/httpd/`, no command, no main loop call, and
  `MEM_SIZE` and `MEMP_NUM_TCP_PCB` at today's values. Only the setting's tag stays (§8).
- **The features line** (`version`, `health`, `sos.features()`) names it.
- **`tools/features.sh`** gains `no-httpd`, also in the fast set.
- **It doesn't meet rule 1 of [build-targets.md](build-targets.md) §4** ("about 100 KB of flash or
  more"): it will be far smaller. The user's decision is the exception, with a reason that rule
  doesn't cover: a port open to strangers is something a product may want left out altogether.
  build-targets.md §4 gets a line saying so in step 2.

## 12. Tests

- **Host:** the parser fed whole and one byte at a time; every row of §4's status table; §5's
  refusals one by one (owner, group's and others' write bit on each part of the path, the read
  bit, a link in the middle and at the end, `user del` and `user add` with the same name); a file
  replaced, cut and removed between chunks; a replace that succeeds during a transfer; every time
  limit with a fake clock; no memory at each allocation; and the whole server over the SDK's own lwIP
  with a simulated client (`test_httpd_tcp`): waiting, closing, the send budget and the packet buffers.
- **Listings (§6.1), host:** with the setting off, every answer byte for byte what it was; each entry
  against §5, one refusal at a time, and that each name shown is then served or redirected when it is
  asked for; an `index.html` that isn't served; the escaping, with the characters above, bytes that
  aren't UTF-8 and names of 255 bytes; the entry limit; entries made and removed between passes, and the
  directory removed; no memory and no handle; every time limit. A fuzzer for the page's lines (any name
  in; no `<`, `"` or bare `&` of its own out, and the link decodes to the name), by hand.
- **Listings, board:** 100 and 1,000 entries on both boards: the time for the page and the longest
  pass, with an SSH session's echo beside it. A few minutes.
- **Fuzzers:** `fuzz_http_req`, `fuzz_httpd_path` (whatever comes out has no `..`, no empty
  segment and no NUL) and `fuzz_httpd_conf`, by hand only: the file is root's own.
- **Board (step 2),** since timing and the network are the risk: the solver's page in a real
  browser; the speed of an 88 KB and a 1 MB file; four slow clients, and clients
  that never close, while new SSH logins, `fetch` and `mail
  sync` run; heap before and after 1,000 requests.
- **No soak** by [testing.md](../testing.md), unless the board run shows a leak or a stall.

## 13. Build plan

| Step | What | Shows |
|---|---|---|
| 1 | `http_req.c`, `httpd_path.c`, their tests and fuzzers. Nothing in the image | the part strangers reach first is solid |
| 2 | the option, `httpd_file.c`, `httpd_conn.c`, `httpd_tcp.c`, `/var/www`, `httpd`, `start`, `stop`, `check`; the measurements; the manual page | **the solver's plots in a browser** |
| 3 | `httpd on` and `off`, the setting | it survives a reboot |
| 4 | the rules file, `reload`, `.gz` copies | plotly.js served from the card |
| 5 | listings (§6.1, #1618) | a directory of results without a page of its own |

Step 4 can wait until step 2 has been used for a while: its defaults may turn out to be enough.

## 14. What this changes in other notes

- **config-format.md:** tag 38 is retired (step 3).
- **permissions.md §5, fs-layout.md §2:** `/var/www` (step 2), `/var/conf/httpd.conf` (step 4).
- **build-targets.md §4, building.md:** the option (step 2).
- **#1441:** has decisions 3, 7 to 10 and 12 (2026-12-22).
