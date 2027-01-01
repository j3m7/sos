# Third-party code

SOS is licensed under the GNU General Public License v3.0 or later (see [`LICENSE`](LICENSE)).
This file lists code from other projects that is copied into this repository or linked into the
firmware, with its origin and license.

## Copied into this repository

### pico-sshd

- Upstream: <https://github.com/tjko/pico-sshd>
- Copied at commit `697e33c65a3a36231e91b0d2d121611110978454` (2026-03-09)
- Copyright (C) 2025 Timo Kokkonen
- License: GPL-3.0-or-later

| SOS path | Upstream path | SOS changes |
|---|---|---|
| `src/ssh/pico-sshd/server.c` | `src/server.c` | Restructured for multiple concurrent sessions (`ssh_session_t`), stdio driver replaced by a session API; password authentication removed, only public key advertised; the default authentication callback (a user name and key table) removed, so the application must set `auth_cb`; all wolfSSH work moved from lwIP callbacks to `ssh_server_service()` (thread context); graceful disconnect (exit status, channel close, `CS_CLOSING`); a session ends when the client closes its session channel; full-buffer input handled with `ERR_MEM` instead of being dropped; private key array bounds and buffer release fixed; refused connections get an SSH disconnect message ("too many connections") instead of a reset, and are reset if the client hasn't hung up 2 s later; when every slot is in use, a new connection takes the place of one that has not logged in within 2 s (5 s once it has offered an accepted key), and a connection that ends without a login then counts twice toward its address's penalty (#1448); connections with segments under 536 bytes are refused (or reset, if they lower their MSS later); before the login input is taken only once what was sent is acknowledged, within a shared share of lwIP's heap, the version line a byte at a time (through `<wolfssh/internal.h>`), and a connection that ends without a login is shut down and then closed once the client has closed and taken everything, or reset; a refused client that hangs up without having taken the message is reset; a logged-in connection's priority is raised, and once two packet buffers of input that arrives ahead of its session are held, lwIP keeps the rest; session buffers allocated per connection instead of at startup; timing statistics; output batched into few packets (`ssh_session_send_output()`, `ssh_session_write_space()`); a command's messages sent as stderr data (`ssh_session_write_err()`); Nagle disabled; SFTP subsystem served (`ssh_session_sftp()`), default path `/`; the public key a login was signed with is kept in the session (`auth_key`, recorded by a user-auth result callback after the signature is verified), together with the user the application names for it (`auth_user`): the callback asks the application once more (`auth_verified_cb`, given the login name with its length) and can refuse the login, and a key too long for `auth_key` fails the login instead of going unrecorded; the login name in the auth log lines is cut and made printable (wolfSSH gives it no terminator), and a key not listed for the name is logged as that; `tcp_poll()` intervals given in milliseconds (`SSH_POLL_TICKS`); connection and login messages marked with `LOG_AUTH`, and accepted and failed keys logged with the client's address; integer types made explicit (`size_t` where a length is held in an `int`, casts where a value is narrowed) so the file builds with SOS's warning set (`-Wconversion -Wsign-conversion`; no change in behaviour); a stale `WS_CHAN_RXD` is cleared before each `wolfSSH_SFTP_read()` (issue 7 below), through `<wolfssh/internal.h>`; an SFTP session waiting on the client's window, the rest of a request or TCP room waits for the recv or sent callback (or the poll, while a send is stalled) instead of being retried every pass; the 500 ms `tcp_poll()` callback flags a session for work only while its last send was refused with nothing of the session queued in TCP (`send_blocked`), not every session every time, so an idle session costs no wolfSSH call (#1225); a logged-in session takes no more input while over 8 KB of its output waits for room in TCP (`SSH_OUTPUT_HELD_MAX`); shell output is given to wolfSSH only once nothing waits there for room in TCP, as wolfSSH drops it behind a reply or a window adjust |
| `src/ssh/pico-sshd/ringbuffer.c` | `src/ringbuffer.c` | none |
| `src/ssh/pico-sshd/include/pico-sshd.h` | `include/pico-sshd.h` | `ssh_session_t` split out of `ssh_server_t`; session API; `ssh_server_service()`; `CS_CLOSING`; statistics; `ssh_session_send_output()`, `ssh_session_write_space()`, `ssh_session_write_err()`; `sftp` session flag; `auth_key`/`auth_key_len`; `auth_user` and `auth_verified_cb`; `send_blocked` (#1225); `ssh_user_auth_entry_t` removed |
| `src/ssh/pico-sshd/include/pico-sshd/ringbuffer.h` | `include/pico-sshd/ringbuffer.h` | none |
| `src/ssh/pico-sshd/include/pico-sshd/log.h` | `include/pico-sshd/log.h` | `LOG_PRIMASK` and `LOG_AUTH` (syslog's facility) added |
| `cmake/wolfssl_pico.cmake` | `cmake/wolfssl_pico.cmake` | SP assembly selection scoped to the `wolfssl` target |
| `cmake/wolfssh_pico.cmake` | `cmake/wolfssh_pico.cmake` | `src/wolfsftp.c` left out of the glob (SOS compiles it, patched, through `src/ssh/sftp_wolf.c`) |
| `config/user_settings.h` | `wolfssl/user_settings.h` (a wolfSSL example, Copyright wolfSSL Inc., GPL-2.0-or-later) | See the header comment in the file |

### musl, for programs in C

Not in the firmware: `sdk/libc/musl` (<https://musl.libc.org>; MIT and licences like it), of a C library for native
programs. `sdk/LICENCES.md` has the details, and the
compiler's licence. The compiler's runtime library, parts of which are in such programs, has a few sequences of the Pico SDK's (BSD-3-Clause), and so has `sdk/libc/sqrt.S`.

`libcompress.so.1` and `cc`'s `libz.a` have zlib, the one the firmware has (below), with more of its functions.

### XFOIL and AVL, for the apps

Not in the firmware: `apps/foil` is ported from XFOIL 6.99 and `apps/vlm` from AVL 3.52, both GPL-2.0-or-later:

- XFOIL: Copyright (C) 2000 Mark Drela; the program's own notice is Copyright (C) 2000 Mark Drela, Harold Youngren.
- AVL: Copyright (C) 2002 Mark Drela, Harold Youngren; `cdcl.f` (in `apps/vlm/aero.lua`) Copyright (C) 2020 Mark
  Drela, Harold Youngren; `userio.f` (in `apps/vlm/avlfile.lua`) Copyright (C) 2000 Mark Drela.

`apps/vlm/eispack.lua` is ported from EISPACK as AVL carries it (Argonne National Laboratory; public domain).
`apps/foil/tests/xfoil` and `apps/vlm/tests/avl` hold input files of XFOIL's and AVL's and results they gave
([xfoil](apps/foil/tests/xfoil/README.md), [avl](apps/vlm/tests/avl/README.md)).

### Raspberry Pi Pico SDK / pico-examples

- License: BSD-3-Clause, Copyright (c) 2020 Raspberry Pi (Trading) Ltd.

| SOS path | Upstream path | SOS changes |
|---|---|---|
| `config/flash/boot2_plus2w.S` | `pico-sdk` 2.3.1 `src/rp2350/boot_stage2/boot2_w25q080.S` | Arm only; the flash is deselected for longer between reads; status register 2 written only if its quad enable bit is clear |
| `config/ld/section_end.incl` | `pico-sdk` 2.3.1 `src/rp2_common/pico_standard_link/script_include/section_end.incl` | `__StackTop` points at the `STACK0` region (the scratch banks), and asserts keep the scratch banks to it (#787) |
| `config/ld/section_default_data.incl` | `section_default_data.incl`, same folder | The code that runs from RAM in one piece at the start of `.data`, with marks at its edges |
| `config/ld/plus2w/default_rodata_excludes.incl` | `default_rodata_excludes.incl`, same folder | AES's tables left out of flash too |
| `config/ld/section_ram_vector_table.incl` | `section_ram_vector_table.incl`, same folder | 32-byte edges and marks for the vector table |
| `config/lwipopts.h` | `pico-examples` `pico_w/wifi/lwipopts_examples_common.h` | Trimmed and tuned for SOS |
| lwIP's `src/core/init.c`, patched in the build directory | `pico-sdk/lib/lwip/src/core/init.c` (lwIP, BSD-3-Clause) | One compile-time sanity check removed, the one that wants `TCP_WND` to fit in the packet pool (#789); the change is `src/net/patches/lwip-init-pool-check.patch`, whose comment says why, and `cmake/lwip_patch.cmake` checks the upstream file it applies to is unchanged |
| lwIP's `src/core/tcp_in.c`, patched in the build directory | `pico-sdk/lib/lwip/src/core/tcp_in.c` (lwIP, BSD-3-Clause) | Four fixes from lwIP's master branch (upstream commits 3d896ba0, 6a3a9442, 3b94c1ab and 777e6d40, after the 2.2.1 release the SDK pins), carried unchanged, and two changes of SOS's own: the segment size is set by the handshake's first SYN only, and the persist timer stops when nothing is left to send; the change is `src/net/patches/lwip-tcp-in-window.patch`, and `cmake/lwip_patch.cmake` checks the upstream file it applies to is unchanged |
| lwIP's `src/core/tcp_out.c`, patched in the build directory | `pico-sdk/lib/lwip/src/core/tcp_out.c` (lwIP, BSD-3-Clause) | SOS's own change: data is added to the last segment waiting to be sent only as far as the current segment size allows; the change is `src/net/patches/lwip-tcp-out-space.patch`, and `cmake/lwip_patch.cmake` checks the upstream file it applies to is unchanged |
| lwIP's `src/core/ipv4/dhcp.c`, patched in the build directory | `pico-sdk/lib/lwip/src/core/ipv4/dhcp.c` (lwIP, BSD-3-Clause) | SOS's own change: a lease's DNS servers go to SOS (`src/net/dns_servers.c`), not into the resolver's list; the change is `src/net/patches/lwip-dhcp-dns.patch`, and `cmake/lwip_patch.cmake` checks the upstream file it applies to is unchanged |
| lwIP's `src/core/ipv4/etharp.c`, patched in the build directory | `pico-sdk/lib/lwip/src/core/ipv4/etharp.c` (lwIP, BSD-3-Clause) | A length check (upstream commit dc08cf7e) from lwIP's master branch (after the 2.2.1 release the SDK pins), carried unchanged; the change is `src/net/patches/lwip-etharp-length.patch`, and `cmake/lwip_patch.cmake` checks the upstream file it applies to is unchanged |
| lwIP's `src/core/ipv4/ip4.c`, patched in the build directory | `pico-sdk/lib/lwip/src/core/ipv4/ip4.c` (lwIP, BSD-3-Clause) | Two length checks (upstream commits d5523bbf and 102f8ffb) from lwIP's master branch (after the 2.2.1 release the SDK pins), carried unchanged; the change is `src/net/patches/lwip-ip4-length.patch`, and `cmake/lwip_patch.cmake` checks the upstream file it applies to is unchanged |

### Lua

- Upstream: <https://www.lua.org> (the `lib/lua` submodule, Lua 5.5.1)
- Copyright (C) 1994-2026 Lua.org, PUC-Rio
- License: MIT, the notice below (also at the end of `lua.h` in the submodule, and in the
  release's `licenses/lua.txt`)

| SOS path | Upstream path | SOS changes |
|---|---|---|
| `src/lua/lstrlib_sos.c` | `lstrlib.c` | A stop check in `match()` (#483); the change is `src/lua/patches/lstrlib-tick.patch`, and `cmake/lua-copies.cmake` checks the upstream file it applies to is unchanged |
| `src/lua/lua_package.c` | `loadlib.c` | `require`, `package.preload`'s searcher and the table `package`, rewritten in SOS's style; the loaders of files and C libraries, `searchpath` and the paths from the environment left out. `cmake/lua-copies.cmake` checks the upstream file is unchanged |

> Copyright (C) 1994-2026 Lua.org, PUC-Rio.
>
> Permission is hereby granted, free of charge, to any person obtaining
> a copy of this software and associated documentation files (the
> "Software"), to deal in the Software without restriction, including
> without limitation the rights to use, copy, modify, merge, publish,
> distribute, sublicense, and/or sell copies of the Software, and to
> permit persons to whom the Software is furnished to do so, subject to
> the following conditions:
>
> The above copyright notice and this permission notice shall be
> included in all copies or substantial portions of the Software.
>
> THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,
> EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
> MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.
> IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY
> CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,
> TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE
> SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.

### pico-sshd: not copied

Not copied: `src/sha512crypt.c` (password hashing; SOS does not support password login).

Each modified file carries a comment describing the SOS changes. To compare with upstream:

```sh
git clone https://github.com/tjko/pico-sshd.git /tmp/pico-sshd
git -C /tmp/pico-sshd diff dd23346 HEAD   # upstream changes since the last check (see below)
diff -u /tmp/pico-sshd/src/server.c src/ssh/pico-sshd/server.c                       # SOS changes
```

The copy was taken at upstream 697e33c. Upstream has made 11 commits since then, up to dd23346
(2026-12-07; checked 2026-12-27). SOS's copy needs nothing from them:

| Upstream commit | In SOS |
|---|---|
| 9c025dc: SOS's own fixes (below) | has them |
| 3d61b0e: new defaults in `user_settings.h` | the same settings in `config/user_settings.h` |
| bacc182: codes the I/O callbacks return | the same, except that any `tcp_write()` error reads as would-block |
| d891c8f: links `pico_aon_timer` | linked in `CMakeLists.txt` |
| 5c623c3: README | not copied |
| 8e84ae9: output sent in part isn't sent again | the same |
| 0245dc1: input that doesn't fit the buffer is kept | another way: after the SYN-ACK the window is held to the buffer's size, and data that doesn't fit is left for lwIP to deliver again |
| ca3aae8: channel data is read on every pass | the same |
| 77f85f8: the client's EOF doesn't end the session early | the same, with an exit status |
| 0bfa833: the login goes on when input arrives | another way: from the main loop (`ssh_server_service()`) |
| dd23346: the session ends when the client closes its channel | the same (#1103) |

### Fixes offered upstream

Generic bugs found while integrating pico-sshd that apply to upstream as well.

Reported 2026-11-23: items 1, 2, 3, 5, 8 and 9 as fixes in
[tjko/pico-sshd#2](https://github.com/tjko/pico-sshd/pull/2) (tested on a Pico 2 W), together
with two lwIP error-handling fixes added during its review (return `ERR_ABRT` from callbacks
that abort their connection; don't close the pcb again in `ssh_server_err()`). **Merged
upstream on 2026-11-25** as 9c025dc. Items 4, 6, 7 and 10, the ML-KEM stack finding and the
multi-session work were noted in
[tjko/pico-sshd#3](https://github.com/tjko/pico-sshd/issues/3). Since then upstream has changed
its defaults for items 4 and 10 and the ML-KEM finding (3d61b0e), and merged nine pull requests of
ours (#4 to #12, the commits above from bacc182 on), among them the login half of item 6 (0bfa833)
and the input stall also noted in #3 (ca3aae8). Open upstream: item 7, the rest of item 6 and
multiple sessions; #13 (a message to refused clients) is open, with a review comment to answer.
Item 11 hasn't been reported.

1. `CMakeLists.txt`: `target_sources(pico-telnetd-lib ...)` adds the library's sources to the
   wrong target, so `pico-sshd-lib` only builds in projects that also use pico-telnetd.
2. `src/server.c`, `ssh_server_default_auth_cb()`: the public key comparison is
   `memcmp(auth, u->auth, auth_len)` without checking `auth_len == u->auth_len`, so it can
   read past the stored key and compares only a prefix when the offered key is shorter.
3. `cmake/wolfssl_pico.cmake`: `add_compile_definitions(wolfssl WOLFSSL_SP_...)` defines a
   global `wolfssl` macro and applies the SP define to every target; should be
   `target_compile_definitions(wolfssl INTERFACE ...)`.
4. `wolfssl/user_settings.h`: defines `WOLFSSH_ALLOW_USERAUTH_NONE`, which (with
   `auth_enabled = false`) allows unauthenticated logins. Worth at least a warning in the README.
5. `src/server.c`, `ssh_server_recv()`: when the input ring buffer is full, the remaining
   pbufs are neither consumed nor refused (no `ERR_MEM`), so their data is lost and the pbufs
   leak.
6. `src/server.c`: during the handshake, `wolfSSH_accept()` only runs from the `tcp_poll`
   callback (every 500 ms), so a login takes ~5 s; and all wolfSSH work runs inside lwIP
   callbacks (interrupt context with `threadsafe_background`), blocking for up to ~110 ms.
7. `src/server.c`, `ssh_server_disconnect_client()`: closes TCP immediately without sending
   exit status or channel close; clients report exit 255, and data still in flight can turn
   the close into a reset that discards the session's last output.
8. `src/server.c`, `ssh_server_add_priv_key()`: loops `i <= MAX_SERVER_PKEYS`, writing one
   entry past `pkeys[]`; `ssh_server_open()` walks `pkeys[]` until a NULL key with no bound.
9. `src/server.c`, `ssh_server_destroy()`: calls `ssh_ringbuffer_free()` (which returns the
   free space) instead of `ssh_ringbuffer_destroy()`, so the buffers are never released.
10. Interactive `ssh` sessions hang after "PTY allocation request failed" unless wolfSSH is
   built with `WOLFSSH_TERM` (plus `NO_TERMIOS` on the Pico); the bundled settings omit it.
11. `src/server.c`: every write to the session (the stdio driver's `write`) flushes at once,
   so output written in small pieces (`printf` per line, a newline translated separately)
   becomes one encrypted SSH packet and one TCP segment per piece. On SOS, printing a text
   file ran at about 33 KB/s; queuing the output and sending once per pass gave about
   130 KB/s (aes128-gcm, debug build). Nagle is also left enabled, which delays sub-MSS
   segments behind delayed ACKs.

### wolfSSH: issues found adding SFTP (FatFs)

Found with wolfSSH 1.6.0 (`WOLFSSH_SFTP` + `WOLFSSH_FATFS`); SOS worked around them in
`src/ssh/sftp_wolf.c` / `src/ssh/sftp_fs.c`, and patched `wolfsftp.c` for item 10 only. Since
#1196 SOS builds wolfSSH's user file system instead of the FatFs port, so items 1 to 4 no longer
reach it. Not reported upstream unless an item says so.

1. `wolfssh/port.h`, FatFs port: `WPREAD`/`WPWRITE` drop the offset argument
   (`ff_pread(fd,b,s)`), so reads and writes happen wherever the file position is: resumed or
   out-of-order transfers read or write the wrong place.
2. Same port: `WOLFSSH_O_CREAT` includes `FA_CREATE_NEW`, so `f_open()` fails with `FR_EXIST`
   when an upload overwrites an existing file.
3. Same port: `WREMOVE`/`WRENAME` return FatFs codes (> 0 on failure), but `wolfsftp.c` tests
   them for `< 0`, so a failed remove or rename is reported to the client as success.
4. Same port: `fd_pool[WOLFSSH_FATFS_MAX_FILES]` (32 `FIL`s, ~19 KB) is static, and `ff_open()`
   traces with `PRINTF`.
5. `wolfSSH_SFTP_RecvRead()`: a READ for more than `WOLFSSH_MAX_SFTP_RW` is a fatal error
   (`WS_BUFFER_E` ends the session) instead of a shorter reply, so lowering the limit breaks
   OpenSSH's `sftp`, which asks for 32 KB.
6. `wolfSSH_accept()` returns `WS_SFTP_COMPLETE` after it has run the SFTP version exchange
   itself; calling `wolfSSH_SFTP_accept()` again then returns `WS_FATAL_ERROR` with a stale
   `ssh->error` (here `WS_CHAN_RXD`), which a caller retrying on notices loops on forever. Not a
   bug as such, but the API docs don't say which of the two to use.
7. `wolfSSH_SFTP_read()`: a request whose handler fails without a status reply (an unknown
   handle in FSTAT or READ: 16 `return WS_BAD_FILE_E` in `wolfsftp.c`) is kept for a retry when
   `ssh->error` still holds a `WS_CHAN_RXD`, and every retry fails the same way, so the session
   spins forever. The stale value comes from a channel-data packet with zero bytes of data in
   the middle of the request: `wolfSSH_stream_read()` then receives the next packet itself and
   leaves `WS_CHAN_RXD` behind. OpenSSH never sends such a packet, which is why the board never
   showed the hang. `server.c` clears the stale value before each call, so the request ends the
   session instead (found by `fuzz_sftp`, #296; workaround #311). **Fixed upstream** after
   1.6.0, by commit 8ae0df0d "sftp: answer every failed server request" (wolfSSH PR #1372):
   every failed handler now queues a status reply. Found by bisecting with an upstream-only
   reproducer; not reported, since master is fixed. The workaround in `server.c` can go when
   SOS moves to a wolfSSH release with that commit.
8. `wolfSSH_get_error()` can report `WS_WANT_WRITE` while `wolfSSH_OutputPending()` is 0, so
   it doesn't always mean output is waiting for the socket. Confirmed on wolfSSH 1.6.0 and on
   master (f0d0527c) with an upstream-only reproducer, by two paths:
   - uploads: the window adjust `wolfSSH_stream_read()` sends gets `WS_WANT_WRITE`; the reply's
     flush then sends it, but nothing clears `ssh->error`, and `wolfSSH_SFTP_read()` returns
     success with the stale value;
   - downloads: a reply stopped by the client's channel window is reported as `WS_WANT_WRITE`
     by `wolfSSH_SFTP_buffer_send_finish()`, though nothing is queued; `WS_WINDOW_FULL` would be
     the right status.

   When `server.c` treated `WS_WANT_WRITE` alone as "stuck sending", the download path made
   8 MB SFTP downloads on dev-1 about a quarter slower. Checking `wolfSSH_OutputPending()` and
   TCP room as well removed the slowdown (#334); keep those checks until wolfSSH is fixed.
   Reported upstream as wolfSSL/wolfssh#1401.
9. An SFTP request with an empty path (a zero-length string) makes the server call `memcpy()`
   with a NULL source: `GetStringRef()` returns NULL for an empty string, and both
   `GetAndCleanPath()` (RMDIR, MKDIR, REMOVE, OPEN, OPENDIR, RENAME...) and REALPATH copy from
   it. It's undefined behaviour, though nothing is copied. It still reproduces on master
   (f0d0527c). SOS's fuzz build turns off UBSan's nonnull check for `wolfsftp.c` alone
   (`tests/CMakeLists.txt`; found by `fuzz_sftp`, #296).

   Upstream on a POSIX filesystem also resolves the empty path to the session's start directory,
   so RMDIR `""` removes that directory when it is empty. On SOS the start path is `/`, and
   the root is no entry to remove. RMDIR `""` and REMOVE `""` change nothing on the card
   (`the_root_is_no_entry_to_change` in `tests/test_sftp_fs.c`; `test_wolfssh_host` checks that
   `""` resolves to `/`).
   Reported upstream as wolfSSL/wolfssh#1400.
10. `wolfsftp.c`: SETSTAT and FSETSTAT are compiled out under `WOLFSSH_FATFS` (the dispatch in
    `wolfSSH_SFTP_read()` and `SFTP_SetFileAttributes*()`), so the server answers every attribute change
    with a failure, and every `scp` upload prints `scp: remote fsetstat: Failure` (OpenSSH sets
    the permissions after an upload, and the time too with `-p`). The port has no truncate,
    chown or time macros to give them, and its `ff_chmod()` would turn a mode of exactly 0444
    into FAT's read-only flag. SOS patched them back in until #1196, when it moved from the FatFs
    port to wolfSSH's user file system (`WOLFSSH_USER_FILESYSTEM`), under which upstream compiles
    them; `src/ssh/sftp_wolf.c` supplies the functions (sizes and times through
    `src/ssh/sftp_fs.c`, owner and permissions accepted and ignored; #676). Not reported yet: it
    waits on the upstream-reports queue. What remains patched
    (`src/ssh/patches/wolfsftp-dirs-full.patch`, `cmake/wolfssh_patch.cmake`, checked against the
    file's SHA-256) adds `WOLFSSH_SFTP_DIRS_FULL(ssh)` (0 upstream) to OPENDIR's check of
    wolfSSH's handle cap: `src/ssh/sftp_wolf.c` adds SOS's own directory limits there
    (`sftp_fs_dirs_full()`), so a refusal gets the same FAILURE status as wolfSSH's cap.
11. Two upstream commits made after v1.6.0-stable, and changes of SOS's own, carried as patches until a wolfSSH release
    has them (`cmake/wolfssh_patch.cmake`; each patch's header names its commit and what it
    leaves out):
    - `src/ssh/patches/wolfsftp-readdir-bound.patch`, commit eba6020 ("sftp: bound READDIR
      replies and report errors"), applied to `wolfsftp.c` after the SETSTAT patch: at most
      `WOLFSSH_MAX_SFTP_READDIR` entries (upstream 100, SOS 32 in `config/user_settings.h`) in
      one READDIR reply, the handle keeping its place, and a failure answered with FAILURE
      (`tests/test_sftp_readdir_wolfssh.c`);
    - `src/ssh/patches/wolfsftp-permission-denied.patch`, SOS's own (not an upstream commit):
      OPEN, OPENDIR, STAT, LSTAT, REMOVE and RENAME answer a port's `WS_PERMISSIONS` with
      `SSH_FX_PERMISSION_DENIED` instead of FAILURE or NOFILE (permissions.md §4; the port's side
      is `sftp_fs_refused()` in `src/ssh/sftp_fs.c`);
    - `src/ssh/patches/wolfssh-kex-key-init.patch`, commit 505df91 ("Free only the KEX keys that
      were initialized"), applied to `internal.c`, which takes the place of upstream's in the
      build (`tests/test_wolfssh_host.c` fails each key allocation of an ECDH key exchange in
      turn).
    - `src/ssh/patches/wolfssh-client.patch`, SOS's own, for its SSH client
      (docs/design/ssh-client.md): the password callback may say that it has none yet
      (`WS_AUTH_PENDING`, and the request is made at a later call), and a client refuses a packet
      larger than `WOLFSSH_CLIENT_MAX_PACKET_SZ` (`tests/test_sshc.c`).
12. Changes of SOS's own to wolfSSL (`cmake/wolfssl_patch.cmake`, checked against the file's
    SHA-256; the patched copy takes the place of upstream's file in the firmware and the host
    tests): `src/tls/patches/wolfssl-internal-tls12-curve.patch`, applied to `internal.c`: a TLS
    1.2 client refuses a ServerKeyExchange on an ECDHE curve it didn't offer
    (`tests/test_tls_yield.c`); and `src/tls/patches/wolfssl-internal-key-update.patch`, also to
    `internal.c`: a TLS 1.3 KeyUpdate must be the last message of its record
    (`tests/test_tls_conn.c`). The two upstream commits SOS carried on 5.9.4 (ee392600, one
    response to several KeyUpdates; eee215bc, a carry in the Thumb-2 squaring) are in 5.9.6.

### SD card library (no-OS-FatFS-SD-SDIO-SPI-RPi-Pico)

- Upstream: <https://github.com/carlk3/no-OS-FatFS-SD-SDIO-SPI-RPi-Pico>
- Copied at v3.6.2, commit `6c644cfc3ab03c161fee2dd7be4877e5b832fa71` (`lib/sdcard/UPSTREAM`)
- Copyright 2021 Carl John Kugler III
- License: Apache-2.0 (`lib/sdcard/LICENSE`). `sd_driver/SPI/sd_card_spi.c` says it borrows
  from Mbed's `SDBlockDevice` (Apache-2.0), and `src/crc.c` that it is partially derived from Mark Adler's
  crcany (<https://github.com/madler/crcany>, zlib license). Files without a notice of their own
  are under the library's `LICENSE`.

`lib/sdcard` holds the SPI driver's files that SOS builds or includes, at upstream's paths below
its `src/` (docs/design/sd-vendor.md); not FatFs, which the library carries and SOS no longer
builds (docs/design/ext4.md §17, step 6), nor the glue between the two. SOS's changes, with why
and when to drop each, are in `lib/sdcard/SOS-CHANGES.md`:

| SOS path | Upstream path | SOS changes |
|---|---|---|
| `lib/sdcard/sd_driver/SPI/sd_card_spi.c` | `src/sd_driver/SPI/sd_card_spi.c` | A failed multi-block write resumes where the card stopped (upstream PR #118) |
| `lib/sdcard/sd_driver/sd_card.c`, `sd_card.h`, `sd_timeouts.c`, `include/sd_timeouts.h` | `src/sd_driver/...`, `src/include/sd_timeouts.h` | SPI only: the SDIO paths are cut, and the SDIO headers and `dma_interrupts.c` and `.h` deleted |
| `lib/sdcard/sd_driver/sd_card.c`, `sd_card.h`, `SPI/sd_card_spi.c`, `sd_card_constants.h`, `include/hw_config.h` | `src/sd_driver/...`, `src/include/hw_config.h` | No FatFs: the card's status bits come from `include/sd_status.h`, not `diskio.h`, and drive prefixes are numeric only (FatFs's `FF_STR_VOLUME_ID` 0) |
| `lib/sdcard/include/sd_status.h` | none: SOS's, under the library's `LICENSE` | `DSTATUS`, `STA_NOINIT` and `STA_NODISK`, as `diskio.h` had them |
| the rest of `lib/sdcard` | `src/...` | none |

### lwext4

- Upstream: <https://github.com/gkostka/lwext4>
- Copied at commit `b2d8fe025940cf4091fc40334aedd64d56034cdc` (2026-11-21; `lib/lwext4/UPSTREAM`)
- Copyright (c) 2012 Martin Sucha, Frantisek Princ; 2013-2017 Grzegorz Kostka; 2015-2017 Kaho
  Ng; and others named in each file
- License: BSD-3-Clause for every file but two, each under the notice in its header.
  `src/ext4_extent.c` and `src/ext4_xattr.c` are GPL-2.0-or-later. `include/misc/queue.h`
  (the University of California, BSD-3-Clause) and `tree.h` (Niels Provos, BSD-2-Clause) keep
  their own notices. `src/ext4_hash.c` has FreeBSD's (Zheng Liu, Vyacheslav Matyushin) and is
  derived from the RSA Data Security, Inc. MD4 Message-Digest Algorithm, under that notice.
  Upstream's `LICENSE` is the GPL-2.0 text, prefaced by
  "files with their own statement are under that"; it is in `lib/lwext4/LICENSE`.

`lib/lwext4` holds upstream's `src/` and `include/`, without the MBR and partition code SOS
doesn't use (`ext4_mbr.c`, `ext4_partition.c` and their headers). SOS's configuration is
`config/lwext4/generated/ext4_config.h`, SOS's own file; with it extended attributes are compiled
out and `ext4_xattr.c` isn't built. Every image with a card links it, the release images
included (docs/design/ext4.md §17, step 1): the release's licence bundle has the notice of
every file an image builds or includes, each under its path, and the GPL-2.0 text. SOS's
changes, with why and
when to drop each, are in `lib/lwext4/SOS-CHANGES.md`:

| SOS path | Upstream path | SOS changes |
|---|---|---|
| `lib/lwext4/include/ext4_debug.h` | `include/ext4_debug.h` | A failed assert calls the user's `ext4_assert_failed()` (SOS's fatal path) instead of looping |
| `lib/lwext4/src/ext4_fs.c` | `src/ext4_fs.c` | A hole where a block must be is `EIO`, not an assert or a read of block 0; a block group past the last is `EIO` (both found by fuzzing) |
| `lib/lwext4/src/ext4_blockdev.c`, `src/ext4_balloc.c`, `src/ext4_ialloc.c` | `src/...` | Block 0 through the cache, a free outside the data area or of a free block or a structure's, an allocation of a structure's block, and a free of a free inode, are `EIO` (found by fuzzing) |
| `lib/lwext4/src/ext4_extent.c` | `src/ext4_extent.c` | An extent outside the data area is `EIO` |
| `lib/lwext4/src/ext4.c`, `src/ext4_fs.c`, `src/ext4_extent.c` | `src/...` | A truncation's steps start at the last mapped block, not the size (found by fuzzing) |
| `lib/lwext4/src/ext4_dir.c` | `src/ext4_dir.c` | A hole in a directory is `EIO`, not skipped block by block; a linear walk past 64 blocks is `EIO` (both found by fuzzing) |
| `lib/lwext4/src/ext4.c`, `include/ext4.h` | `src/ext4.c`, `include/ext4.h` | `ext4_frename_replace()`: replace on rename in one transaction, the old file displaced; a long truncation's steps written one at a time; a failed commit's error returned; a directory removal that doesn't clear its entry is `EIO` (found by fuzzing) |
| the rest of `lib/lwext4` | `src/...`, `include/...` | none |

### MicroPython

- Upstream: <https://github.com/micropython/micropython>
- Copied at v1.29.0, commit `0fd6c573ea815774668bbb16b8e197c8822368b2` (`lib/micropython/UPSTREAM`)
- Copyright (c) 2013-2026 Damien P. George, and others named in each file
- License: MIT (`lib/micropython/LICENSE`). `lib/re1.5/` is Copyright (c) 2007-2009 Russ Cox,
  Google Inc., and 2014 Paul Sokolovsky, BSD-3-Clause; its `LICENSE` is from its own upstream,
  <https://github.com/pfalcon/re1.5>, since MicroPython's copy leaves the text out.
  The random number generator in `extmod/modrandom.c`, Yasmarang by Ilya Levin, is in the public
  domain.
- Some of SOS's changes use the code of pull requests open upstream, offered there under the same
  MIT license: Adam Hassan's #20141 to #20143, #20145, #20146, #20148, #20151, #20153, #20157 and #20158, and Angus Gratton's #20179.

`lib/micropython` holds what SOS builds of it, at upstream's paths. Only an image
built with `SOS_FEATURE_PYTHON` links it, which no preset sets (docs/design/micropython.md §10). SOS's changes, with why and when to drop each, are
in `lib/micropython/SOS-CHANGES.md`:

| SOS path | Upstream path | SOS changes |
|---|---|---|
| `lib/micropython/py/compile.c`, `emitcommon.c`, `obj.c`, `objset.c`, `objtuple.c`, `objtype.c`, `sequence.c`; `lib/re1.5/compilecode.c` | the same | A stack check where C code calls itself |
| `lib/micropython/py/gc.c`, `misc.h`, `modstruct.c`, `mpz.c`, `obj.h`, `objarray.c`, `objdeque.c`, `objlist.c`, `objrange.c`, `objstr.c`, `objstringio.c`, `objstrunicode.c`, `objtuple.c`, `runtime.c`, `sequence.c`, `vstr.c` | the same | Sizes are checked before use |
| `lib/micropython/py/map.c`, `obj.c`, `obj.h`, `objarray.c`, `objdict.c`, `objfloat.c`, `objlist.c`, `objtuple.c`, `runtime.c`, `sequence.c`; `extmod/modheapq.c` | the same | Lengths and containers are looked at again after a script's code ran |
| `lib/micropython/py/modbuiltins.c`, `modmicropython.c`, `obj.h`, `objcell.c`, `objint_mpz.c`, `objtype.c`, `parse.c`, `runtime.c`; `extmod/modre.c` | the same | Objects are what C takes them for |
| `lib/micropython/py/gc.c`, `runtime.c` | the same | For the sanitizers, and a look for a stop on each item of an iterator |
| `lib/micropython/py/makeversionhdr.py` | the same | The version and date come from `UPSTREAM`, not from git and today |
| the rest of `lib/micropython` | the same | none |

## Linked into the firmware (not copied)

| Component | Source | License |
|---|---|---|
| wolfSSL / wolfCrypt 5.9.6 | `lib/wolfssl` (submodule) | GPL-3.0 (commercial license also available) |
| wolfSSH 1.6.0 (`src/ssh/pico-sshd/server.c` and `src/ssh/sftp_wolf.c` use `<wolfssh/internal.h>`: check them on an update) | `lib/wolfssh` (submodule) | GPL-3.0 (commercial license also available) |
| Lua 5.5.1 (core and base/string/table/math/utf8/coroutine libraries) | `lib/lua` (submodule) | MIT |
| zlib 1.4 (inflate, deflate, crc32, adler32; no gz* file functions; `Z_SOLO`) | `lib/zlib` (submodule) | zlib |
| Raspberry Pi Pico SDK 2.3.1 | `PICO_SDK_PATH` | BSD-3-Clause |
| lwIP (via Pico SDK) | `pico-sdk/lib/lwip` | BSD-3-Clause |
| TinyUSB (via Pico SDK) | `pico-sdk/lib/tinyusb` | MIT |
| Pico SDK files under their own terms: `pico_printf/printf.c` (Marco Paland), `pico_stdio_usb/stdio_usb_descriptors.c` (Damien P. George, Raspberry Pi), `cmsis/.../system_RP2350.c` (Arm, Raspberry Pi) | `pico-sdk/src/rp2_common` | MIT; MIT; Apache-2.0 |
| newlib (the toolchain's C library, `arm-none-eabi-newlib`) | the compiler's | BSD-style, several (`COPYING.NEWLIB`) |
| cyw43-driver (via Pico SDK) | `pico-sdk/lib/cyw43-driver` | Restricted, see below |

A release ships these texts as `sos-<tag>-licenses.tar.gz` (`tools/release/licenses.sh`): this file, SOS's `LICENSE`, and the license of each component above, for anyone who builds an image from the tag and passes it on. The cyw43-driver's two licenses (`LICENSE`, `LICENSE.RP`) are among them since #1060: a license text is not the driver, and every target with networking links it. The list follows what the `release` preset's image links (its link map, checked 2026-12-06; the other presets link less): the rest of the SDK it links is BSD-3-Clause (the SDK's `LICENSE.TXT`), lwIP or TinyUSB.

### cyw43-driver: no images in releases

The CYW43439 Wi-Fi driver in Pico SDK 2.3.1, which SOS builds with, and the firmware blob it
loads are offered under two licenses, neither of them a free software license:

- `LICENSE.RP`: use and redistribution only with Raspberry Pi semiconductor devices.
- `LICENSE`: redistribution and use only for personal, non-commercial purposes.

Both add restrictions beyond those GPLv3 permits, which may conflict with distributing SOS
firmware binaries under GPL-3.0-or-later; wolfSSL and wolfSSH, also in those images, are
GPL-3.0 from their own authors. Building and running SOS for yourself is not affected.

Upstream since then ([docs/design/build-targets.md](docs/design/build-targets.md) §6):

- **cyw43-driver v2.0.0 is MIT** (commit 1828b5ad, released 2026-09-09).
- **The Pico SDK doesn't carry it yet.** SDK 2.3.1 pins the driver before that change; pico-sdk
  PR #3211, which updates it, is merged into `develop` for 2.3.2, which has no release date.
  Pinning a `develop` commit was considered and not chosen: every board pass made on 2.3.1 would
  have to be repeated on an unreleased SDK.
- **The firmware blob is Infineon's**, and the driver's repository states no license of its own
  for it. Others ship the same blobs under a "Permissive Binary License" (redistribution in
  binary form without modification); whether a blob under such terms can go inside a GPL image
  is the question once the SDK carries v2.0.0. This is not a legal opinion.

Decision (the user, 2026-12-06, replacing the 2026-12-02 rule that published only `offline` and
`pico2`): **releases publish no firmware image until the Pico SDK carries cyw43-driver v2.0.0**;
then the user decides whether to publish images. A release is the tag, its source with the
submodules, the license texts, the man and time zone bundles, `provision.conf.example` and the
notes, which say how to build each target from the tag
([docs/building.md](docs/building.md#release-images-and-wi-fi)). `.github/workflows/release.yml`
builds every target as a check and uploads only the logs; `tools/release/no-image-check.py`
refuses an image (by name or content, inside archives too) in any file the workflow uploads, as
an artifact or to the release, and runs again on the published files right before publishing.
v0.1.0-rc.1 was published with Wi-Fi images before the first rule; they were removed from it.
v0.1.0 published the `offline` and `pico2` images, which hold no driver.

## Data

| Data | Where | Origin |
|---|---|---|
| Two TLS root certificates (DER), compiled into the firmware: SSL.com Root Certification Authority ECC and ISRG Root X1 | `src/tls/tls_roots.c` | The CAs' public root certificates, taken from the system CA store; the file's comments give each one's SHA-256 fingerprint |
| Terminal column widths of Unicode characters (East Asian Wide and Fullwidth, combining marks), compiled into the firmware | `src/shell/charwidth_table.h` | Generated by `tools/gen_charwidth.py` from the Unicode Character Database (the version is in the file's header), as Python's `unicodedata` carries it. Unicode License v3 (Unicode-3.0): `src/shell/UNICODE-LICENSE.txt`, and the release's `licenses/unicode.txt` |
| Time zone rules, one line per IANA zone, installed on the card (not compiled into the firmware) | `tz/zones.bundle` | The IANA time zone database (tzdata), built by `tools/tz-bundle.sh` from IANA's signed release; the release is named in `tz/VERSION` |
