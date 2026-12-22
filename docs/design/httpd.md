# A web server for users' files: design note (#1441)

Status (2026-12-22): **a design; step 1 of §13 is built** (the request's head and its path, with
their tests and fuzzers; nothing in the image yet). The decisions in §2 are the user's, from
#1441 and the discussion of 2026-12-22, 8 to 10 and 12 as recommended. Decision 11 is this note's
own. Figures marked *estimate* are to be measured in step 2 (§13). It builds on
[permissions.md](permissions.md) (owners and modes) and [groups.md](groups.md), both built.

## 1. The problem

Programs on the board write results a browser could show: the solvers in sos-apps (vlm, foil)
write Plotly figures as JSON, which a static page draws. Today the files must be copied off by
SFTP first. A small read-only HTTP server lets a browser on the local network load them from the
card: `http://sos/~alice/?f=vlm.json`.

**Out of scope:** uploads, POST, scripts, directory listings, ranges, conditional requests,
logins. HTTPS isn't built, but the design keeps its place (§10).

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
| 8 | Where the paths are set | **Taken (changed #1441):** fixed, `/var/www` and `/var/conf/httpd.conf`, not settings in flash. The sealed record has 33 bytes left (§8) |
| 9 | Rights for `/var/www` | **Taken (changed #1441):** read as "nobody" (`FS_USER`), not as its owner. Its owner is root, whose credential passes every test, so `chmod 0600` there would hide nothing |
| 10 | Unpublishing one file | **Taken:** a user's file is served only if it also has the read bit for others, so `chmod 600 file` takes it off the web. New files are 0644, so they are served as made |
| 11 | Open files | **This note's:** no file stays open between chunks (§6) |
| 12 | Names starting with `.` | **Taken:** never served |

## 3. Shape

New directory `src/httpd/`:

| File | What it does | Tested by |
|---|---|---|
| `http_req.c` | the request head: an incremental parser. Pure C, no heap | host tests, a fuzzer |
| `httpd_path.c` | the request's path to a user and a path below their directory. Pure C | host tests, a fuzzer |
| `httpd_file.c` | the ownership check, opening, reading a chunk | host tests over the in-memory and ext4 backends |
| `httpd_conn.c` | one connection's states and time limits, over `httpd_io_t` | host tests with a fake transport and clock |
| `httpd_tcp.c` | `httpd_io_t` over lwIP: the listener, accept, windows | the board |
| `httpd_conf.c` | the rules file (step 4) | host tests, a fuzzer |
| `httpd_cmd.c` | the `httpd` command | host tests |

`httpd_poll()` joins the main loop beside `sshd_poll()`. Everything runs on core 0; lwIP's
callbacks, which run in interrupt context, only record what happened and copy received bytes.
They never allocate, log or touch the card.

`src/net/http_msg.c` is the client's: it parses responses. The server's request parser is a new
file, not a mode of that one.

### 3.1 The transport

The HTTP code calls only this, and includes neither lwIP nor wolfSSL:

```c
typedef enum { HTTPD_IO_OPENING, HTTPD_IO_READY, HTTPD_IO_CLOSED, HTTPD_IO_FAILED } httpd_io_state_t;

typedef struct {
    httpd_io_state_t (*poll)(void *io);                        // advances it; OPENING: a handshake
    int    (*read)(void *io, uint8_t *buf, size_t n);          // bytes, or 0: none yet
    size_t (*room)(void *io);                                  // what write() would take now
    bool   (*write)(void *io, const uint8_t *buf, size_t n);   // all of n (n <= room()), or nothing
    bool   (*drained)(void *io);                               // everything written is acknowledged
    void   (*close)(void *io);                                 // orderly
    void   (*abort)(void *io);                                 // at once: the client sees a reset
} httpd_io_t;
```

- **`OPENING`** lasts no time over plain TCP. TLS needs it for the handshake.
- **`write()` takes all or nothing** and keeps what it took. wolfSSL wants an interrupted write
  repeated with the same bytes; the TLS transport can do that inside, and the HTTP code never
  has to know.

The client side has the same split: `tls_open_plain()` gives `fetch` plain TCP behind the TLS
interface ([src/tls/tls.h](../../src/tls/tls.h)).

## 4. Requests

- **Limits:** the request line and headers together are at most 2 KB (else 431), and the decoded
  path at most 255 bytes (else 414). Bytes past the head are dropped.
- **Methods:** `GET` and `HEAD`; any other gets 405 with `Allow: GET, HEAD`. A request with a
  body (`Content-Length` above 0, or `Transfer-Encoding`) gets 400.
- **Versions:** HTTP/1.0 and 1.1; any other gets 505. `Host` is not used.
- **The path**, in this order: cut at the first `?`; percent-decode once; refuse a NUL, a
  decoded `/`, a control character or a bad escape (400); split at `/`; refuse an empty
  segment, `.`, `..` and any segment starting with `.` (404). Decoding comes before the checks,
  so `%2e%2e` is `..`, and happens once, so `%252e` stays the name `%2e`.
- **A directory** gets its `index.html` if the path ends in `/`; without the `/`, a 301 to the
  same path with it, so that relative links in the page work. The path in `Location` is built from
  the checked segments and encoded again; the query, printable ASCII, is kept, so
  `/~alice?f=vlm.json` works. With empty segments refused it can't start with `//`, which a
  browser would take for another host.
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
| 404 | no such file; no such user; no `public_html`; refused by §5; not readable |
| 408 | the head didn't arrive in time (§7) |
| 503 | no card; no memory; the file is being written (`Retry-After: 1`) |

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
   it and on the file. Each must be the user's (`st.uid == uid`). From `public_html` down, none
   may have a write bit for group or others (`mode & 022`), sticky or not. The last must be a
   regular file with the read bit for others (decision 10).
5. `fs_open()` with the user's credential, in the same step of the main loop. Nothing on core 0
   runs between the check and the open, so what was checked is what is opened;
   `fs_file_id()` is compared with the stat's all the same.

`files_untrusted_why()` ([src/files/untrusted.c](../../src/files/untrusted.c)) is close but not
this test: it looks at the file and one directory only, accepts root's files and allows a sticky
directory. #1441 wants the user's own files only, so that a stray copy isn't published.

**The home's own mode isn't tested.** Homes are 0700, and the user's credential enters them.

**For every other path**, the same walk from `/var/www`: each part must be root's, with no
write bit for group or others, and `FS_USER` does the reading (decision 9).

**Links need no code.** The file layer follows no symbolic link, in the middle of a path or at its
end, and makes none ([ext4.md](ext4.md) §4.7). Host tests hold that for the server.

**A card that isn't adopted** refuses every ordinary credential, so everything is 404. **An
encrypted card** needs nothing: the board unlocks its own card at boot with nobody logged in. Its
published files are readable on the network from then on, which is what publishing means; the
manual page says so.

## 6. Sending a file

**No file stays open between chunks.** A replace or a remove is refused (`FS_BUSY`) while any
handle has the file open (`fs_table_busy()`, [src/fs/fs_table.h](../../src/fs/fs_table.h)), and
so is an open to write. If the server held a file for a whole transfer, one slow browser would
make a solver's `sos.rename(tmp, "vlm.json", true)` fail, and strangers could take the board's
12 ordinary entries in the open-file table. So for each chunk:

1. wait until the transport has room for a chunk;
2. open, compare the identity, size and time with the first open's, seek, read, close;
3. write the chunk to the transport.

- **If the file changed**, the connection is aborted. The browser then reports a failed load,
  not a file made of two halves. Reloading gets the new one.
- **If a writer has it** at the first open, it is tried again for up to 1 s, then 503. In the
  middle of a transfer, the same wait, then an abort.
- **The cost** is one path lookup per chunk. If step 2 shows it to be too slow on the Pico 2 W
  (whose ext4 cache is 8 blocks), the first remedy is a larger chunk, before holding a handle.

**One buffer serves every connection.** lwIP copies what it sends (`LWIP_NETIF_TX_SINGLE_PBUF`),
so once a chunk is written the buffer is free. It is 2 segments (2,920 bytes), of class
`FS_HEAP_FILES`.

**One chunk per pass of the main loop**, connections in turn, so SSH and the console wait for at
most one card read: about 4 ms at the 719 KB/s measured on the Pico 2 W, plus the lookup
(*estimate*).

## 7. Memory, connections and time limits

**Connections:** 4 at once, which is what a browser opens for a page and its data. A fifth waits
in the listener's backlog (2).

**TCP connections in lwIP.** `MEMP_NUM_TCP_PCB` is 12 for the whole board, and SSH, its refused
and half-open connections and the board's own already account for 11
([config/lwipopts.h](../../config/lwipopts.h)). With the server built it becomes 18: 4 open and 2
half-open more, about 200 bytes each. The server closes first, so its connections pass through
TIME_WAIT; lwIP reuses those when the pool runs out. Accepted connections stay at
`TCP_PRIO_MIN`, so if the pool does fill, an outgoing connection (mail, fetch, time) takes one of
the server's, never the reverse.

**lwIP's send memory.** `MEM_SIZE` is 32,000 bytes and its comment accounts for 26,180. All of the
server's connections together may have 4 segments queued (4 x 1,540 = 6,160 bytes), and
`MEM_SIZE` grows by that much. The budget is shared, so four downloads take no more than one.

| Memory | Pico 2 W and Plus 2 W |
|---|---|
| Static, when built | about 7.5 KB: `MEM_SIZE` 6.2 KB, pcbs 1.2 KB, the slots |
| Heap, started and idle | the rules (step 4), under 1 KB |
| Heap, per connection | about 2.5 KB: the head's buffer, then the path and the file's identity (*estimate*) |
| Heap, while any is open | the chunk buffer, 2.9 KB |
| **Heap, 4 connections** | **about 13 KB** (*estimate*) |

So it fits both boards. A connection is taken only while the heap's 64 KB reserve stays free;
otherwise it gets a 503 from static text.

**Time limits**, each of them total and not only idle, since #532 was the clients' version of
this mistake:

| Limit | First figure |
|---|---|
| the head, from accept to its last byte | 10 s, then 408 |
| no byte acknowledged while sending | 15 s, then abort |
| the whole response | 30 s plus 1 s for each 8 KB, then abort |
| after the last byte, until the client closes | 5 s |

**What this doesn't stop:** someone on the network can keep all 4 connections busy and shut
others out of the web server. Decision 5 accepts that. They must not be able to slow SSH, mail or
the console noticeably, and step 2 measures that.

## 8. Settings

**In the sealed record, one byte: start at boot** (`httpd_on`, u8, the next free tag, 38; no
schema bump, as tags 24 to 33 and 37). It costs 5 bytes. The longest payload is 3,999 of 4,032
bytes since groups ([groups.md](groups.md) §4), so 28 are left after it. #1441 also wanted the
system directory and the rules file's path there; one path of 32 characters would take 36.

They are constants in `core/cardpaths.h` instead:

- `/var/www`, `root:root` 0755, made and put right at mount like the rest of the layout;
- `/var/conf/httpd.conf`. `/var/conf` is root's alone.

Nothing is lost in safety: only root can change either place, as only root can change the
settings. The tag exists in builds without the server too, so a board keeps its setting across
images.

**The rules file (step 4)** is read at start and by `httpd reload`. A file with an error is
refused whole: the old rules stay, and the message names the line. A file that isn't root's, or that
group or others can write, is refused too. Every setting has a default, so no file is needed.

```
# /var/conf/httpd.conf
type    .csv   text/csv
header  *.html Cache-Control: max-age=60
userdir public_html
connections 4
gzip    on
```

- `header` refuses a name or value with a control character, and the names the server sets
  itself (`Content-Length`, `Connection`, `Transfer-Encoding`, `Location`).
- `userdir` is one name: no `/`, not starting with `.`.
- `connections` is 2 to 4.
- `gzip on`: when the client accepts gzip and `<file>.gz` passes §5 as well, it is sent with
  `Content-Encoding: gzip` and the plain file's type. This is how `plotly.min.js` (3.5 MB, about
  1 MB compressed) can live on the card.

**The rules of §4 and §5 can't be changed by the file.**

## 9. The command

| Command | Who | What |
|---|---|---|
| `httpd` | everyone | running or not, the port, connections now, and counts since the start: requests, by status, bytes, refused |
| `httpd start`, `httpd stop` | root | now, until the next boot |
| `httpd on`, `httpd off` | root | at boot too: saves the setting, and starts or stops it |
| `httpd reload` | root | reads the rules file (step 4) |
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
  limit with a fake clock; no memory at each allocation.
- **Fuzzers:** `fuzz_http_req`, `fuzz_httpd_path` (whatever comes out has no `..`, no empty
  segment and no NUL) and, in step 4, `fuzz_httpd_conf`.
- **Board (step 2),** since timing and the network are the risk: the solver's page in a real
  browser; the speed of an 88 KB and a 1 MB file; four slow clients while SSH, `fetch` and `mail
  sync` run; heap before and after 1,000 requests.
- **No soak** by [testing.md](../testing.md), unless the board run shows a leak or a stall.

## 13. Build plan

| Step | What | Shows |
|---|---|---|
| 1 | `http_req.c`, `httpd_path.c`, their tests and fuzzers. Nothing in the image | the part strangers reach first is solid |
| 2 | the option, `httpd_file.c`, `httpd_conn.c`, `httpd_tcp.c`, `/var/www`, `httpd`, `start`, `stop`, `check`; the measurements; the manual page | **the solver's plots in a browser** |
| 3 | `httpd on` and `off`, the setting | it survives a reboot |
| 4 | the rules file, `reload`, `.gz` copies | plotly.js served from the card |

Step 4 can wait until step 2 has been used for a while: its defaults may turn out to be enough.

## 14. What this changes in other notes

- **config-format.md:** tag 38 and the new longest payload (step 3).
- **permissions.md §5, fs-layout.md §2:** `/var/www` (step 2), `/var/conf/httpd.conf` (step 4).
- **build-targets.md §4, building.md:** the option (step 2).
- **#1441:** has decisions 3, 7 to 10 and 12 (2026-12-22).
