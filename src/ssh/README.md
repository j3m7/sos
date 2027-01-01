# ssh: SSH server, shell sessions and SFTP

```
lwIP (interrupt context)        main loop (thread context)
  TCP callbacks ──► ring buffers ──► ssh_server_service(): wolfSSH ──► session channel
                                       sshd_poll(): one shell_t per session, or SFTP
```

The other way, from the board to another machine, is the SSH client: `sshc.c` (a connection,
wolfSSH's client over `tls/tls.h`'s plain TCP, no shell in it), `sshc_run.c` (host key, login and
their questions, for every command), `sshc_cmd.c` (`ssh <host>`, `ssh-keygen`), `sshc_known.c`
(known hosts), `sshc_key.c` and `sshc_keybase.c` (a user's sealed key), `sshc_files.c` (where both
are on the card), `sftpc.c` (SFTP's protocol, plain C) and `sftpc_cmd.c` (`scp`, `sftp`),
`sshc_shell.c` (a shell there) and `sshc_term.c` (what it may send to the terminal, plain C).
Design: [ssh-client.md](../../docs/design/ssh-client.md).

## `pico-sshd/`: the SSH server

This is adapted from [pico-sshd](https://github.com/tjko/pico-sshd). [`THIRD_PARTY.md`](../../THIRD_PARTY.md)
lists every change. It runs wolfSSH over lwIP's raw TCP API.

- **lwIP callbacks only buffer.** TCP callbacks run in interrupt context, so they just copy
  input into per-session ring buffers (`ringbuffer.c`) and flag work. If a buffer is full they
  return `ERR_MEM`, so lwIP delivers the data again later.
- **All wolfSSH work is in thread context.** `ssh_server_service()` runs the key exchange,
  authentication and channel I/O there, and so does connection teardown.
- **Sessions:** up to `SOS_SSH_MAX_SESSIONS` (`ssh_limits.h`: 3, on a Pico Plus 2 W 6) run at once, each an `ssh_session_t`. Ordinary users hold at most
  `SOS_SSH_MAX_SESSIONS - 1` of them and the last is kept for root (permissions.md §11):
  `verified_cb()` decides it where the login is verified, so a refusal is a failed login (it
  stays in `CS_ACCEPT` and the address penalty counts it), and `session_login_ok()` asks again at
  the session's start. On a Plus 2 W the six are 4 places for shells and 2 for SFTP
  (`admit_kind()`, `ssh_login_admit_kind()`), asked once the session says which it is: SFTP at its
  request (`sftp_admit_cb()`, so the client is told), a shell where it starts. `admit()` counts the other slots whose login is recorded as an ordinary
  user's (shell or SFTP; a detached shell has no slot) and asks `ssh_login_admit_slots()`. Root, by the `FS_CRED_ROOT` flag of its
  credential and never by uid 0, is always admitted and does not count against the users. The
  same check refuses a user who has no credential record of their own (`files_cred_own()`: the
  16-entry table is full). A refusal is logged to the auth log; the second check also tells a
  shell session that the board needs a restart. SFTP serves only a slot `session_login_ok()` has
  admitted (`slot_admitted[]`) whose user has such a record. A connection that
  hasn't logged in can't keep the last slot either: a new one takes its place (below). A session's
  buffers are allocated when a connection is set up and freed when it closes, so an idle slot
  costs no heap. When every slot is busy, the client gets an SSH disconnect message saying so
  (no bare reset). That message is built once when the server starts, and the refusal is
  logged from the main loop, counted, at most one line every 10 s: the accept callback runs in
  interrupt context and anyone who can reach the port can cause it, so it only queues the
  message. A client that hasn't hung up 2 s later is reset: a graceful close would leave
  lwIP's pcb in FIN_WAIT, uncounted, and enough of those fill its pcb table (#1123).
- **Connections that don't log in:** the login grace time is 30 s, or 5 s once a connection has
  been refused for want of a slot (`SSH_LOGIN_GRACE_BUSY_US`). When every slot is in use, a new
  connection takes the place of one that has had its time to log in (#1448, `swap_victim()`): 2 s
  (`SSH_LOGIN_KEEP_US`; a login is about 0.1 s of work), or 5 s once it has offered a listed key,
  since its user may be typing a passphrase. One whose login is verified is never given up. The
  oldest goes, and one that offered no listed key before one that did. The accept callback can't
  end a session thread context may be working on, so it parks the new connection
  (`st->waiting`, one at a time) and `ssh_wait_service()` makes the swap at the start of the next
  pass; the old connection is reset, so that it leaves no pcb in FIN_WAIT. With no such session
  the new connection is refused as above.
- **Segment size:** a connection whose segments would be under 536 bytes (`SSH_SEG_MIN`: the
  least of the client's MSS and half the largest window it has offered) is reset at accept, and
  so is one that lowers its MSS later, when the server next sends.
- **Before the login** wolfSSH is given more input only once what it has sent is acknowledged
  (`prelogin_may_go_on()`), so each reply is sent whole and only one waits at a time. Those
  connections together, the ones below included, are held to `max_sessions` times three full
  segments of lwIP's heap (13,860 of 32,000 bytes): one that would pass it waits, and a refused
  one gets no message. The version line is read a byte at a time, so wolfSSH takes nothing
  behind it in with it.
- **Input ahead of its session** (a connection waiting for a slot, or one whose session isn't
  set up yet): once two packet buffers of it are held (`SSH_HELD_PBUFS`), lwIP keeps the rest.
- **Ending without a login:** our side is shut down and the connection is kept like a refused
  one: closed once the client has closed too and taken everything, reset after 2 s. When both
  such entries are taken (`SSH_BUSY_MAX_PENDING`) it is reset at once; a client to be refused
  takes the place of one.
- **Penalty:** each connection that ends without a login counts against its address
  (`ssh_penalty_t`, 16 addresses tracked), and twice (`SSH_PENALTY_FULL`) if every slot was in use
  then: at `SSH_PENALTY_FAILS` (30) within `SSH_PENALTY_WINDOW_US` (60 s), new connections from it
  are reset until it has been quiet for a whole window. The limits are per address, so they make
  the last slot available, not guaranteed; the console is always a way in. The table is only changed under the lwIP lock.
- **Disconnect:** queued output is sent, then the exit status and channel close, then the
  server waits briefly for the client to close the TCP connection. A client that closes its
  session channel ends the session at once, whether or not it keeps TCP open (#1103).
- **Authentication:** public key only (password support was removed).
- **Log facility:** messages about connections and logins (accepted, refused, timed out,
  disconnected, address penalized) carry syslog's `LOG_AUTH`; accepted and failed keys name the
  client's address. `sshd.c`'s `log_cb` puts those in the auth log and the rest in daemon.
  Those about a connection with no verified key carry `LOG_NOLOGIN` too: `no_login_line()` lets 100
  through at once, then one each four minutes, and says where it leaves some out and how many. A
  login and its end are always logged.

## `sshd.c`: SOS's side

- **`sshd_start()`** creates the server once Wi-Fi is up and at least one key is trusted. Login
  needs one of the trusted keys from the settings. The login name selects the user: it must be
  root or a user in the settings, and the key must be listed for that user
  (`config_key_listed()`). `ssh_login.c`'s `ssh_login_check()` decides (pure C, host tested): the
  name is compared by its length, since wolfSSH hands it over unterminated; an unknown name and an
  unlisted key are told apart only in the auth log, never to the client. pico-sshd asks again, once
  the signature has been verified (`auth_verified_cb`, `verified_cb()` here) and can refuse (when
  it isn't for the name or the key, `auth_refused_why` gives the log line its reason); the
  user it names is recorded with the key (`ssh_session_t.auth_user`). A key too long for the
  session's record fails the login. `session_start()` and the SFTP start check the recorded
  login once more (`session_login_ok()`).
- **`sshd_poll()`** calls `ssh_server_service()` and serves each session. A new login gets a
  fresh shell (an `ssh_shell_t` from `detach.h`, allocated under `HEAP_SHELL` at login and freed
  when the session ends) whose `shell_io_t` reads and writes the session channel (`console` is
  false). The shell is bound with the session's user (`shell_set_user()`) and greets with
  "logged in as <user> (key <label>)", the label being the key's comment (`key <n>` if it has
  none).
  The shell is registered with `chat/` under the user's name (`chat` adds the slot: "alice/2");
  `ssh_shell_t.who` holds that same "alice/2" for the log, and the user alone ("alice") while the
  shell is detached and has no slot, for `ssh`'s and `who`'s lists.
  After each `shell_poll()`, `chat_deliver()` prints messages from the others.
  A session ends, shell or SFTP, once its key is no longer listed for its user (`key del`,
  `key del <n> <user>`, `user del`, `config reset`): `sshd_poll()` asks `ssh_login_valid()`
  each pass, and the shell is freed, not detached. Taking one user off a key leaves the
  sessions of the key's other users alone.
  An SFTP session gets no shell: wolfSSH serves it directly. A shell session and an SFTP one
  start in the user's home (`files_home_dir()`: `/home/<name>`, `/root` for root, `/` with no card;
  for SFTP `wolfSSH_SFTP_SetDefaultPath()` once a session, in `sftp_step_cb()`), so
  `scp f alice@sos:` lands there. `user add` makes the home on a mounted adopted card, and
  `user del` says the files stay (docs/design/permissions.md §5).
- **Output** is batched into few packets (`ssh_session_send_output()`). `write_space()` lets
  long jobs such as `cat` slow down for a slow client instead of losing output.
- **A command's messages go apart** (`ssh board <command>` without a terminal): `shell_io_t.write_err` and
  `ssh_session_write_err()` send them as SSH's stderr data. Both kinds wait in `rb_out` in the order they were written, and
  `out_err` has a bit for each byte that is a message's (1 KB, for such a session only). The channel has one window for both, so
  a second buffer wouldn't let one pass the other.
- **A client that stops reading loses output** (by design, #471). Messages and the prompt
  aren't paced by `write_space()`. If one of them finds `rb_out` full, `ssh_session_write()`
  waits up to `SSH_WRITE_WAIT_US` (0.5 s) for the client to make room, and all of a session's
  writes in one pass of the main loop up to `SSH_PASS_WAIT_US` (1 s) together. Then it sets
  `output_stalled` and drops the rest, and later writes drop without waiting until `rb_out`
  has drained. The session isn't held up for a client that doesn't read. The cost: a line
  that ends while its output is stalled, such as `zcat <file> | tee <file>` stopped by a card
  swap, loses its last message and its prompt. When the client reads again, only output
  already sent arrives, and the session looks hung. It isn't: Enter or Ctrl-C gives a fresh
  prompt. The log says `SSH session N: client not reading, dropping output`
  (`waited 1000 ms for the client already` where the pass's second was used up). A mark such as
  `[output dropped]`, printed with a prompt once the client reads again, is an unscheduled
  idea on #471.
- **How deep a write may wait.** The wait handles the client's messages (`wolfSSH_worker()`)
  and sends (`ssh_session_flush()`), and both run below the write, under whatever called it:
  a shell line, its filters and the script levels around it. So `ssh_session_write()` checks
  the stack left (`stackmon_room()`) first. It takes input in only with room for
  `SSH_STACK_INPUT` plus `SSH_STACK_IRQ_RESERVE` for interrupts; otherwise that input waits
  for the main loop, and so does a window adjust in it: if the wait then ends without room, the
  log says `output dropped (no room made while the client's input waited)`, not "client not
  reading". It sends only with room for `SSH_STACK_SEND` plus the reserve. With less
  than that it doesn't wait: the output is dropped at once, as for a client that isn't
  reading, and the log says `SSH session N: output dropped (written too deep to wait for
  room)` once per stall. The figures are the deepest paths below the write, from the
  `-fstack-usage` frames of a Release build.
- **The foreground job waits for its output to go out.** `shell_io_t.out_backlog`
  (`ssh_session_output_backlog()`) is true while `rb_out` holds more than the input side's
  reserve and the client is taking it. The shell doesn't step the foreground job then. Input
  is held back under the same condition, so a job that keeps printing, such as a script, can't
  fill `rb_out` and leave a write to wait under it. A client that stops reading entirely
  pauses the job until it reads again.
- **`ssh` command:** `sshd_status()` prints the host key fingerprint, statistics (including the
  longest single wolfSSH step, the guide to watchdog margin) and the active sessions.

## Detached shells (`detach.c`)

When a connection drops while its shell has something worth keeping, the shell goes on running
instead of ending (docs/design/ssh-detach.md). `detach.c` holds the table and the ring; it has
no pico-sdk or wolfSSH in it and is host tested (`tests/test_ssh_detach.c`). `sshd.c` does the
session side.

- **Worth keeping** (`detach_wanted()`, `shell_worth_keeping()`): a job runs (a full-screen
  program included), input typed ahead waits, or a question is open. An idle shell just ends.
- **Detaching:** `session_dropped()` calls `detach_shell()`. Up to `SOS_SSH_MAX_DETACHED` (2)
  shells are kept; when all are taken, the one idle the longest makes room, but running work is
  never ended for it ("no room": the new one ends instead, and the log says why). The shell is
  rebound (`shell_rebind()`) to `detach_io`, which keeps the newest `SSH_DETACH_RING` (4 KB) of
  output in a ring allocated at that moment. It gets the same output budget per pass as a
  session (`SSH_DETACH_BUDGET`), so a detached job can't hold up the main loop. A full-screen
  program draws nothing while detached.
- **Freed by `detach_poll()`,** once a pass: a shell that ran `exit` or `logout`, one whose key
  is no longer listed for its user, and one idle (no job, nothing typed ahead) for `SSH_DETACH_KEEP_US`
  (30 minutes). `sshd_stop()` frees them all. Each is logged with the reason.
- **Only the same user with the same key attaches.** The shell keeps the user and the public key
  its login was signed with (`ssh_shell_t.uid`, `.key`); `detach_login_matches()` compares both,
  at every place that lists, names or takes a shell: the login greeting, `attach`'s lists,
  `attach d<n>`, `attach <n>`, the words Tab offers after it, the check when a request runs,
  and what `ssh` shows of a command. A key listed for two users shows neither the other's shells.
  A new login is told which detached shells it has (`d1`, `d2`: the last command, how long ago,
  its state).
- **`attach`** (`ssh_cmd.c`'s `attach_command()`, then `sshd_attach()`): with no argument it
  lists the caller's detached shells, and its other sessions that have something worth keeping.
  `attach d<n>` takes detached shell n; `attach <n>` takes over session n's shell (a session whose
  client may be gone), and that session is told and disconnected. The command runs
  inside the shell that attaching frees, so `sshd_poll()` carries it out after that shell's pass
  (`session_attach()`), checking again that the target is still there.
- **What attaching shows** (`detach_attach()`): the job, open question, typed-ahead input and
  history stay. The ring is replayed from its first whole line, after a `[... N bytes not shown
  ...]` note when its start was overwritten, then the input line is drawn again. A full-screen
  program gets `KEY_ATTACHED` instead and redraws itself; its ring is dropped unread.
- **Listings:** `ssh` lists detached shells, naming their last command only to the console
  and to the same user with the same key; `who` lists them too (`sshd_who_detached()`).

## Key exchange, and what the post-quantum part costs

The server offers `mlkem768x25519-sha256` as well as plain Curve25519. It is a hybrid: the
session key comes from both an X25519 exchange and an ML-KEM-768 one, so it stays secret
unless both are broken. The point is traffic recorded today: someone who keeps a capture of an
SSH session and later has a machine that breaks elliptic curves still can't read it. Which
exchange a login uses is the client's choice: SSH takes the first one on the client's list
that the server also has. OpenSSH 10.0 and later put this one first (9.9 added it), so
logins from them use it; older clients use `curve25519-sha256` here. OpenSSH 10.1 and later
also warn at every login to a server that has no post-quantum key exchange, so a board
without it would show that warning to anyone with a current client. The login itself (the
host key and the client's key) is Ed25519 either way.

It costs about 30 KB of flash (ML-KEM and the SHA-3 it needs; measured by building without
them, issue #120), 5 KB more heap at a login's peak (32.7 KB, against 27.6 KB with plain
Curve25519) and about 7 ms (33 ms for the exchange's longest step, against 26 ms), measured on a
Pico Plus 2 W at 218 MHz. The heap figure is with `WOLFSSL_MLKEM_ENCAPSULATE_SMALL_MEM`
(`config/user_settings.h`), which works on one polynomial at a time: without it the peak is 8 KB
higher and the time is the same (issue #1459). To build without ML-KEM, turn off
the `WOLFSSL_HAVE_MLKEM` block and `WOLFSSL_SHA3` in `config/user_settings.h`; clients then
fall back to `curve25519-sha256`. That is a decision about what the board protects against,
not a tuning knob, which is why it is on.

## Host key (`hostkey.c`)

The Ed25519 host key is part of the settings' identity record (`core/settings.c`), beside the owner
secret: sealed, in two copies. It's generated on the device when the board is set up
(`hostkey_get()`) and survives reflashing; the private key never leaves the device. `config reset`
and provisioning end the identity, so the next owner gets a new key, and clients see another
fingerprint.

- **When:** `hostkey_get()` runs at boot. A board that isn't set up has no owner and so
  no host key; `main.c` asks again when SSH is about to start, so a board set up on its
  console gets its host key then, without a reboot.
- **A key that can't be stored is never used:** clients would see another fingerprint after each
  restart. Without a usable root secret, or while a health check forbids new keys, there is no host
  key and so no SSH, and the log says why.
- **On trial** (`core/updrun.h`) none is made; `hostkey_after_trial()` lets the next call do it.

## SFTP (`sftp_wolf.c`, `sftp_fs.c`)

wolfSSH's SFTP server (`wolfsftp.c`) is compiled through `sftp_wolf.c`, with wolfSSH's user file
system (`WOLFSSH_USER_FILESYSTEM`): `sftp_wolf.c` defines every file macro `wolfsftp.c` uses. Its
FatFs port, used until #1196, ignored the request's file offset, couldn't overwrite a file, and
reported failed removes and renames as successes.

- **Large buffers** (requests and replies with their file data, the grown channel window) are in PSRAM
  on a Pico Plus 2 W, through `WOLFSSH_SFTP_BUFFER_MALLOC` (`config/user_settings.h`,
  `core/cryptoheap.h`).
- **Directories and attributes** go through the file layer (`fs/`), as the credential of the session being served (below): listings
  (`fs_opendir()`, `fs_readdir()`; an open directory is a heap block, since wolfSSH copies its
  handles and a layer handle must stay where it was opened) and STAT, LSTAT, FSTAT
  (`fs_stat()`). What a client sees is what the FatFs port showed, but for sizes, which are
  whole, and names, which are only what they are: every directory `drwxr-xr-x`. Two things changed on the user's decision of
  2026-12-12: every file is `-rwxr-xr-x` (the port said `----------` or `-r--r--r--` for one
  without FAT's archive bit), and a date of 0 lists as 1979-11-30 00:00, whatever the time.

- **Paths of up to 511 bytes** (#1427), the file layer's longest. wolfSSH's limit,
  `WOLFSSH_MAX_FILENAME` (256), sizes the path arrays in `wolfsftp.c`'s request handlers and, in
  `wolfssh/internal.h`, the two names of an `SFTP_OFST`, three of which are in every session's
  `WOLFSSH`. `sftp_wolf.c` sets it to 512 after wolfSSH's headers and before `wolfsftp.c`: the
  handlers' arrays grow (on the stack, while a request is served) and a session keeps its size.
  `patches/wolfsftp-long-paths.patch` makes the one place that fills an `SFTP_OFST` check
  against the field. Every request answers a path that is too long with a FAILURE status, and a
  malformed one (its string longer than the request) with BAD_MESSAGE: wolfSSH's own since 1.7.0.
  A path is too long at 512 bytes as sent, or when a
  relative name, joined to the start directory, passes 511 bytes at any step
  (`wolfSSH_RealPath()` takes the names one by one, so a detour through `..` counts:
  `e/f/../../f` is refused where `e/../f` is taken). `files/samepath.c`'s buffers, which
  RENAME's check uses, hold 511 bytes too. Host tests: `tests/test_sftp_long_wolfssh.c` (every
  request through `wolfsftp.c`), `tests/test_sftp_fs.c`, `tests/test_samepath.c`.

  The stack this costs (Pico 2 W, Release): `RecvRealPath`'s frame goes from 1,152 to 1,664
  bytes, `RecvRename`'s from 632 to 1,144, `CanonicalizePath`'s from 536 to 1,048 (it runs when a
  session's start directory is set), `RecvOpen`'s from 552 to 808, the other path handlers' by
  256. Measured on a Pico 2 W on 2026-12-25 (one request between `mem stack reset` and `mem`,
  the lowest of five runs), with 976 added for the interrupt chain measured the same day
  ([development.md](../../docs/development.md), "Measuring core 0's stack"), against the line
  of 6,144:

  | Request, paths of 511 bytes | Peak | With 976 | Highest single reading |
  |---|---|---|---|
  | RENAME, both names | 3,928 | 4,904 | 4,232 |
  | `put` of a new file (STAT, OPEN, WRITE, CLOSE) | 2,996 | 3,972 | 3,480 |
  | `cd` (REALPATH, STAT) | 2,412 | 3,388 | 3,000 |
  | REMOVE | 3,048 | 4,024 | 3,304 |
  | MKDIR | 2,776 | 3,752 | 3,100 |

  With wolfSSH 1.7.0 RENAME's frame is 1,184 bytes, 40 more. Measured on a Pico 2 W on 2027-01-01
  with short names (the lowest of five runs): 3,380 with 1.6.0, 3,420 with 1.7.0.

  A sum over the call graph, computed and never reached on a board, is higher: every frame from
  `main()` through lwext4 and the card driver, taking the branch where a card write fails and is
  logged at the deepest point. For RENAME, the deepest request, on 2027-01-01 it is 5,156, and 6,132
  with the 976 (measured on 2026-12-25, not again): 12 bytes under the line. With wolfSSH 1.6.0 on the same
  tree it is 6,092. `log_flush()` is left out: the main loop prints the log later
  (`log_set_deferred()`), never inside a request. A few calls through pointers (allocators,
  the ext4 group's hooks) aren't followed.

  1.7.0 also brings `SFTP_StartPath()`, called while a path is cleaned: 536 bytes of stack for a copy of
  the start directory (512) that only a server with a confined root needs. SOS sets none, so the copy
  is never made, but the frame is there. It returns before the file is touched, so it isn't
  part of the sum.
- **`sftp_fs.c`** provides the file functions, through the file layer too:
  positioned reads and writes (so resumed transfers work), overwriting, and correct error codes.
  Uploads are synced about once a second while they run (`files_sync_if_due()`, as `tee` and
  `cp` do), so `ls -l` shows their size meanwhile. Each open file is a heap block holding the layer's
  `fs_file_t` (80 bytes on the board).
- **Write check:** every call passes the layer's test of owner and mode (docs/design/
  permissions.md §3, §4) with the session's credential, so SFTP can't write what the user's own
  rights don't allow, `/sys`, `/var` itself or `/var/conf` included: a root session over SFTP has
  the root flag, as root's shell over SSH (`shell_user_is_root()`). SFTP's `setstat` for the
  mode and owner is the layer's `fs_set_mode()` and `fs_set_owner()`: the owner's, or root's.
- **A refusal is "permission denied":** when the layer says `FS_ACCES` or `FS_NOEXEC`
  (`sftp_fs_refused()`), `open`, `opendir`, `stat`, `remove`, `rename`, `mkdir` and `rmdir` return
  `WS_PERMISSIONS`, which `wolfsftp.c` answers with SSH_FX_PERMISSION_DENIED (for OPEN, OPENDIR,
  STAT, LSTAT, REMOVE and RENAME through `told()` in `sftp_wolf.c` and
  `patches/wolfsftp-permission-denied.patch`; the others by themselves). Without it a directory the user may not read was "No such file" and a
  file they may not open or stat was a plain "Failure". Any other failure is answered as before.
  Host tests: `tests/test_sftp_fs.c`.
- **The session being served:** wolfSSH's file calls carry no session, so pico-sshd calls
  `sftp_step_cb` with the session before each SFTP step and with NULL after it (`sshd.c` sets it),
  and `sftp_fs_serving()` names the session's user to `sftp_fs.c`, whose every call is then made as
  that user's credential (`files_cred_of(uid, false)`). With none named, `FS_USER`. The login is
  checked (`ssh_login_valid()`) when the session is named, at the start of the step and before
  any file call: a session whose key is no longer listed for its user, or never was recorded
  (the pass in which the handshake finishes, before `sshd_poll()` has checked the login), gets
  every call refused, and `sshd_poll()` ends it.
- **Open files:** files a transfer has open count as in use (`files_hold()`/`files_release()`),
  like a running `cp`. A client that disconnects mid-transfer releases them.

How a session is driven is in `pico-sshd/server.c`'s `ssh_session_sftp()`: one request per call,
at most `WOLFSSH_MAX_SFTP_RW` bytes of file data. Its rules for when to come back, all from
#296's fuzzing (`THIRD_PARTY.md`, wolfSSH issues 7 and 8):

- **A request that fails without a reply ends the session.** wolfSSH 1.6.0 kept some of those for a
  retry when a stale `WS_CHAN_RXD` was left in `ssh->error`, so the session would spin forever (#311).
  Since 1.7.0 every failed request gets a reply; the stale value is still cleared before each
  `wolfSSH_SFTP_read()`.
- **Waiting isn't retried every pass.** A call waiting on the client's window, the rest of a
  request (`WS_WANT_READ`, `WS_WINDOW_FULL`) or TCP room (`WS_WANT_WRITE`) is `sftp_waiting()`:
  a reply it holds or input it has taken in doesn't flag the session for the next pass. The recv
  callback (input), the sent callback (the client ACKs) and the TCP poll (500 ms) wake it. Else
  a client that keeps its window shut would spin the main loop (#326).
- **Stuck sending waits even with input buffered.** `sftp_stuck_sending()` is `WS_WANT_WRITE`
  with output wolfSSH still holds (`wolfSSH_OutputPending()`) and no room in TCP. wolfSSH reads
  nothing more until that output has gone, so input in `rb_tcp_in` is no reason to come back;
  the sent callback is (#334). `WS_WANT_WRITE` alone isn't enough: wolfSSH can leave it behind
  with nothing queued, and treating that as stuck made 8 MB downloads about a quarter slower.

Shell and SFTP sessions alike take no more input while over 8 KB of output is held for want of
room in TCP (`output_held()`, `SSH_OUTPUT_HELD_MAX`). The client's ACKs make the room, and the sent
callback goes on with the input. Ordinary output leaves less than one 4 KB packet behind, so what is
typed, window adjusts and rekeys still get through while the client reads slowly.

## Commands

`ssh_cmd.c` holds the `user`, `key`, `ssh` and `attach` commands (`user_command()`,
`key_command()`, `ssh_command()`, `attach_command()`, and their Tab words; `attach` offers the
caller's `d<n>` and session numbers). `setup` adds a key for root with `key_add_line()`.
`group_cmd.c` holds `group` and `id` (`group_command()`, `id_command()`: docs/design/groups.md §7).
`shell/shell.c` lists them in its command table (docs/design/build-features.md §4.1).
