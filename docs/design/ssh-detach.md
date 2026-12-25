# Detachable SSH sessions: design note

Decision: **an SSH shell outlives its connection when the connection drops while the shell
has something worth keeping. You get it back with `attach` from a new login with the same key.**
(Since users, docs/design/users.md §5.3: a new login of the same user with the same key, and
`who` below holds the user, not the key's comment. The rest of this note is as it was written.)
Shells are allocated from the heap at login, not kept in a static array per slot. A dropped
connection that leaves something worth keeping hands its shell to a small set of detached
shells instead of calling `shell_end()`. While detached, the shell writes into a ring of recent
output, and its job keeps running at the normal per-pass budget. `attach` points the shell at
the new connection, replays the ring and redraws. Full-screen programs (the editor, the pager)
stay alive while detached and redraw themselves when you attach (phase 3). The console shell
does not change.

There is no detach key and no `detach` command. Closing the terminal, losing Wi-Fi or typing
ssh's `~.` is how you detach.

Status (2026-11-29): built and merged: phase 1 (#301), phase 2, detached shells and `attach`
(#308), and phase 3, full-screen programs surviving a drop (#309). Nothing open. Where the code
differs from this note, the code and its header comments (src/ssh/detach.h, src/ssh/sshd.h)
are the reference, and §12 lists the differences.

## 1. What exists today

- [src/ssh/sshd.c](../../src/ssh/sshd.c) keeps `static shell_t session_shells[SOS_SSH_MAX_SESSIONS]`
  (3 × 2272 B), one per session slot, plus `session_shell_ids[]`, the `session_id` each one
  serves. `sshd_poll()` calls `shell_init()` on a new login. When a slot's connection is gone
  (`cstate != CS_CONNECT`), it calls `session_end()` = `shell_end()` + `chat_unregister()`.
  `shell_end()` cancels the job (the job's step runs with `cancel`, which closes its files),
  drops the pipe capture and any open question, and wipes the history.
- All shell I/O goes through `sh->io` / `sh->ctx` (`shell_io_t`). The session's
  `ssh_session_t *` is the `ctx`. Nothing outside sshd.c reaches the SSH session through a
  shell. `sh->io->console` and `sh->io->name` are read in many places, but only as values.
- Jobs are stepped by `shell_poll()` from the main loop, whatever the network is doing. A job
  that writes sizes its output by `shell_write_space()`. SSH's `session_write_space()` is the
  ring's room, capped by the 2 KB per-pass budget (`SESSION_POLL_OUTPUT_BUDGET`).
- Pointers to a `shell_t` held outside the shell:
  - `owner` in [script_host.c](../../src/script/script_host.c). Lua notices that its shell's session
    ended by reading `owner->job` and `owner->answer` on the next `script_host_poll()`. This only
    works because shells are never freed today.
  - the peer table in [chat.c](../../src/chat/chat.c). `chat_unregister()` clears it.
  - job arguments (sd check, fetch, the pager's `view_t`). These are freed by the job's cancel
    step.
  - `sshd_status()` marks your own session by comparing `sh == &session_shells[i]`.
- The pager steps a piped command (`cat big.log | more`) through `shell_pipe_feed()` on every
  pass, whether it can draw or not. A command under the pager therefore keeps running even
  when nothing is drawn.
- Full-screen jobs draw through [fsterm.c](../../src/edit/fsterm.c). It switches to the
  terminal's alternate screen, asks for the size with a cursor position report
  (`KEY_CURSOR_POS`), and sends frames only as far as `shell_write_space()` allows.
  `screen_invalidate()` and `editor_invalidate()` already exist for Ctrl-L.
- pico-sshd notices a client that vanished without closing (dropped off Wi-Fi) through TCP
  keepalive: 60 s idle, then 6 probes 10 s apart. That is about 2 minutes before the slot
  leaves `CS_CONNECT`. The login key is kept in `ss->auth_key` (up to 128 B, wire format).

## 2. What is worth keeping

When a connection drops, its shell is **detached** if any of these is true:

- a job runs (`sh->job.fn`): `fetch`, `cp`, `gzip`, `tar`, a Lua script in the foreground, `ping`,
  the editor, the pager;
- typed-ahead input waits (`sh->ahead.len > 0`): commands you typed while a job ran. They
  still run, in order, while detached;
- a question is open (`sh->ask.fn`): `cp`'s overwrite question, `key add`'s paste prompt, and
  the Lua prompt (`lua` alone) waiting for its next line. Keeping the Lua prompt keeps the
  script's variables.

Otherwise the shell is at an idle prompt and is ended as today. A half-typed line alone is not
worth keeping.

This is `shell_busy() || sh->ask.fn`. (Settled: open questions count.) A new helper, `shell_worth_keeping()`, says it in one
place.

## 3. Ownership: the login key

A detached shell belongs to the key that logged in to it. Only a login with **the same key**
sees it at login, lists it, or attaches to it. The key is stored as the SHA-256 of its wire
format (32 B), taken from `ss->auth_key` when the shell is created. It is not stored as an
index into the trusted keys, because indexes shift when a key is removed.

If that key is removed from the trusted list (`key del`), its detached shells are ended at the
next poll, with a log line. Nobody could attach to them any more. The check is not a hash per
poll: when the trusted keys change, `key del` hashes the keys that remain once and compares each
detached shell's stored hash against them.

## 4. Data

```c
// sshd.c (or ssh/detach.c, §8)
typedef struct {
    shell_t sh;                     // first: never moved while allocated (Lua and chat hold &sh)
    uint8_t key[32];                // SHA-256 of the login key's wire format
    char who[48];                   // the key's comment ("key <n>"), for listings
    char from[48];                  // "ssh 192.168.1.79" at the last attach
    int slot;                       // session slot serving it; -1 = detached
    uint32_t session_id;            // the login it serves (when slot >= 0)
    uint64_t detached_us;           // when it was detached
    uint64_t idle_us;               // when it last became idle while detached (0 = not idle)
    char *ring;                     // detached output, SSH_DETACH_RING bytes (NULL while attached)
    size_t ring_head, ring_len;
    size_t ring_dropped;            // bytes the ring has overwritten since detaching
} ssh_shell_t;

static ssh_shell_t *slot_shell[SOS_SSH_MAX_SESSIONS];     // NULL = no shell on that slot
static ssh_shell_t *detached[SOS_SSH_MAX_DETACHED];       // NULL = free
```

- `SOS_SSH_MAX_DETACHED` defaults to 2. `SSH_DETACH_RING` is 4096.
- A new heap tag, `HEAP_SHELL` ("shell"), counts shells and rings in `mem`.

### Memory

| | Today | After |
|---|---|---|
| No one logged in | 6.8 KB static | 0 |
| Each shell login | (static) | ~2.4 KB heap |
| Each detached shell | n/a | ~2.4 KB + 4 KB ring |
| Worst case (3 logins + 2 detached) | 6.8 KB static | ~20 KB heap |

The worst case needs everything at once: three live sessions and two detached ones. If
allocation fails at login, the session gets `out of memory: no shell` and is disconnected. If
the ring can't be allocated when detaching, the shell is ended as today, with a log line. A
detach never fails halfway. The ring is `HEAP_BULK` (#1164): in PSRAM on a Pico Plus 2 W while
the pool has room, else in SRAM, where it may use the 64 KB reserve as the shell did.

## 5. Behaviour

### 5.1 Detaching

In `sshd_poll()`, a slot whose connection is gone and whose shell is worth keeping (§2):

1. `chat_unregister()`: the room hears that the session left, as today.
2. A free `detached[]` entry is found. If there is none, the oldest **idle** detached shell
   (§5.4) is freed to make room. If none is idle, the dropping shell is ended as today and
   the log says `sshd: no room to detach session <n>`. Running work is never killed to make
   room for other work.
3. The ring is allocated. `sh.io` becomes `detached_io` and `sh.ctx` the `ssh_shell_t`.
   `slot = -1`.
4. Log: `sshd: session <n> detached (<who>, running <command>)`.

`detached_io`:

- `read`: always 0.
- `write`: append to the ring. The oldest bytes are overwritten and counted in `ring_dropped`.
- `write_space`: the per-pass budget left, the same as an attached session, so a detached job
  can't take over the main loop. In raw mode (`sh.key` set) it is 0: a full-screen program
  draws nothing into the ring (§6).
- `logout`: marks the shell for freeing (see below).
- `name`: `"ssh (detached)"`, so `lua ps` says where the script's shell is.
- `admin`: false. `crlf`: true. The ring holds what the terminal would have received.

Detached shells are polled in `sshd_poll()` after the slots. Each has its own per-pass output
counter in `ssh_shell_t`, reset every pass the way `session_poll_output[i]` is for slots. One
counter shared between them would let one detached job starve the other. They get no chat
delivery.

A detached shell that runs `exit` or `logout` (typed ahead before the drop) can't end a session:
`run_logout` does nothing when `io->logout` is NULL (shell_core.c:319). So `detached_io.logout`
is not NULL. It marks the shell, and the next poll frees it with the log reason `logged out`.
It doesn't sit idle for 30 minutes.

Root's `logout <n>` and `logout d<n>` mark the shell (`ended`) and the session's id; the next
`sshd_poll()` ends them, outside every shell's step. A marked shell is neither detached when its
connection drops nor attached to.

Once a slot's shell has moved (detached, or taken over in §5.5), sshd clears `ss->busy` for that
slot and stops setting it from the shell. Otherwise the old session's `CS_CLOSING` could wait
for a shell it no longer has, because a client's EOF waits on `ss->busy`.

### 5.2 At login

A new login creates its shell as today. Then, if detached shells exist for its key, the
greeting gets one line per shell:

```
detached: 1  fetch https://example.org/big.tar.gz   12m ago, running
detached: 2  lua                                    40m ago, idle (question open)
attach with 'attach <n>'
```

The command is the newest history entry. History is kept while detached and wiped when the
shell is freed.

### 5.3 `attach`

- `attach` alone lists the detached shells for your key, as above. With exactly one, it
  still only lists it: attaching swaps your terminal for another shell's, so you say so.
- `attach <n>`:
  1. Your current shell (which ran `attach`) is ended and freed. The number refers to the
     list, which only shows shells of your key.
  2. The detached shell gets this slot through a new `shell_rebind(sh, io, ctx)` in
     shell_core.c, next to `shell_bind()`, so detach.c doesn't touch `shell_t` fields. It sets
     `io` and `ctx` and resets only the state of the old connection's input: `keys =
     KEYS_INIT`, `last_was_cr`, `tab_pressed`. The old connection may have dropped in the
     middle of an escape sequence, and its decoder state would garble the first keys on the
     new terminal. It is **not** `shell_bind()`/`shell_init()`. Those clear the question, the
     job, the raw-mode key handler, typed-ahead input, the pipe and the history
     (shell_core.c:578). `slot`, `session_id` and `from` are updated too. Detaching uses the
     same helper with `detached_io`.
  3. `chat_register()` with the new slot.
  4. Line mode: if `ring_dropped` > 0, print `[... <n> bytes not shown ...]`. Then replay the
     ring from its first line boundary, free it, and redraw the input line
     (`shell_show_input()`), which shows a half-typed line or an open question's prompt again.
     Raw mode: see §6.
  5. Log: `sshd: session <n> attached to detached <m> (<who>)`.
- `attach <n>` for a shell that is still on a live slot (§5.5) takes it over.

`attach` is a `runv` command in sshd's table (ssh_cmd.c), not flagged admin, with Tab values
from the detached list. It is SSH only: on the console it says `attach: SSH sessions only`.

### 5.4 Cleanup

A detached shell is freed (`shell_end()`, which cancels a job if any, then
`script_host_forget()`, then the free) when:

- it has been **idle** (no job, no typed-ahead input) for `SSH_DETACH_KEEP` = 30 minutes. An
  open question counts as idle. So a finished `fetch` waits 30 minutes for you to read its
  result, and so does a forgotten Lua prompt;
- its login key is no longer trusted (§3);
- a new detach needs its entry and it is the oldest idle one (§5.1);
- `sshd_stop()` runs (the host key must stop working): every detached shell is freed with the
  live ones.

Each free is logged with the reason. Nothing survives a reboot.

### 5.5 A connection that is gone but not yet noticed

After a Wi-Fi drop the old slot stays in `CS_CONNECT` for up to about 2 minutes (§1). Its job
pauses once the session's ring is full, because `write_space` returns 0. That pause is
accepted. If you log in again within those 2 minutes, `attach` also lists shells of your key
that are on another live slot and worth keeping, marked `on session <k> from <ip>`.
`attach <n>` on one of them:

1. writes `[taken over by a new login from <ip>]` to the old session and disconnects it
   (`ssh_session_disconnect()`);
2. detaches its shell at once, as in §5.1. The slot is no longer polled for it: the shell
   moves even though the slot hasn't noticed yet;
3. attaches it as in §5.3.

The same key is the same person, so no confirmation is asked (`screen -d -r` behaves the same
way).

## 6. Full-screen programs (phase 3)

While detached, a raw-mode job keeps its state: the editor its unsaved text and the pager its
position. A command under the pager keeps running (§1). `write_space` is 0 in raw mode
(§5.1), so `fsterm_send()` sends nothing and the screen stays marked for a frame. The ring
stays empty.

On attach in raw mode, the ring is dropped unread and the job gets a new synthetic key,
**`KEY_ATTACHED`**, through its `shell_key_fn`. This is like `KEY_CURSOR_POS`: one more value
in [keys.h](../../src/shell/keys.h), never decoded from input. No new API between the shell
and jobs is needed. The editor and the pager handle it with one new fsterm call:

```c
// The job's terminal was replaced (attach): switch the new terminal to the alternate screen,
// ask its size and redraw everything once it answers.
void fsterm_reattach(shell_t *sh, fsterm_t *t, screen_t *scr);
```

This writes `ESC[?1049h ESC[?7l` again, calls `fsterm_ask_size()` (the new terminal may have
a different size; the answer comes back through `screen_resize()`) and `screen_invalidate()`.
The editor also calls `editor_invalidate()`.

Neither the editor nor the pager ends without a key, so neither finishes while detached. The
pager waits for `q` after its command ends. A future full-screen job that does end on its own
leaves through `fsterm_leave()`, and its escape sequences land in the ring. The shell is in
line mode by then, so they are replayed on attach and restore the normal screen, which is
harmless.

Before phase 3, a raw-mode job is not worth keeping: it is cancelled on disconnect as today.

## 7. Listings

- `ssh` lists detached shells under the sessions:
  `  d1 <who>   detached   12m  running fetch https://...`. Your own session is still marked
  `*` (compared against `slot_shell[i]`).
- `who` adds `(detached 12m)` entries. Other keys' detached shells are shown by name only,
  not by command.
- Lua's `sos.ssh.status()` gains `detached = <n>`. `sshd_session()` stays slot-based.

## 8. Code layout and tests

- The pool, the ring, `detached_io`, the "worth keeping" rule, key matching and cleanup go in
  **`src/ssh/detach.c`**, written without pico-sdk or wolfSSH calls. The SHA-256 is taken by
  the caller, and time is passed in. `tests/test_ssh_detach.c` drives it on the host with a
  fake `shell_io_t`: detach, ring wrap and `ring_dropped`, attach rebinding without touching
  history or an open question, key mismatch, the cleanup timer, a full pool, take-over.
- sshd.c keeps the session glue: allocation at login, slot polling, `attach`'s
  `ssh_session_t` side.
- `script_host_forget(shell_t *)` in script_host.c: clears `owner` and closes the prompt the way
  `script_host_poll()` would, before a shell is freed. It is needed from phase 1 on, because
  shells become freeable there.
- Docs: `man/attach` (and regenerate the man bundle and docs/commands.md: the pre-commit hook
  checks them), a section in [remote-access.md](../remote-access.md), an entry in
  [feature-review.md](../feature-review.md).

## 9. Phases

### Phase 1: heap shells, no behaviour change

`ssh_shell_t`, `slot_shell[]` allocated at login and freed at the end, `HEAP_SHELL`,
`script_host_forget()`, `sshd_status()`'s own-session mark. Board check: three logins, `mem` shows
the shell tag, log out of all three, the tag goes back to 0. Lua started from an SSH session
whose connection then drops is stopped as today. A question that is open when the connection
drops (`cp` onto an existing file) is ended as today, and no heap leaks: the `mem` shell tag is
back to 0. That covers `shell_end()` before the free with an answer pending.

### Phase 2: detach and attach (line mode)

detach.c and its tests, `detached_io` and the ring, §2's rule (raw-mode jobs excluded), §3,
§5 entirely (take-over included), `attach`, the login notice, §7, man page and docs. Board
tests:

- `fetch` of a large file, kill the client, log in again, `attach 1`, wait, `sha256sum`
  matches.
- The same with Wi-Fi pulled instead of the client killed: within 2 minutes take it over,
  after 2 minutes it is detached on its own.
- `lua` prompt with a variable set, drop, attach, the variable is still there.
- A different trusted key sees no notice, and `attach` lists nothing.
- `key del` of the owning key frees the shell, and the log says why.
- Idle for 30 minutes frees it.
- A third detach with two running frees nothing and ends the new one, and the log says so.

### Phase 3: full-screen programs

`KEY_ATTACHED`, `fsterm_reattach()`, the editor and the pager handle it, raw mode becomes
worth keeping. Board tests: unsaved edits in the editor survive a drop and attach with a
terminal of another size. `cat big.log | more` keeps reading while detached, and the pager
shows the new length on attach.

## 10. Settled

- Full-screen programs are kept and redrawn on attach: planned as phase 3.
- The ~2-minute keepalive delay after a Wi-Fi drop is accepted. Take-over (§5.5) covers
  logging in again sooner.
- Detached shells belong to the login key that started them (§3).
- No persistence across a reboot.
- Shells, attached or detached, are allocated as needed, not kept static.
- An open question makes a shell worth keeping (§2), so the Lua prompt's state survives a drop.
- Defaults: `SOS_SSH_MAX_DETACHED` = 2, `SSH_DETACH_KEEP` = 30 min, `SSH_DETACH_RING` = 4 KB.

## 12. As built (phase 2)

- **Labels.** Detached shells are `d1`, `d2` (their entry), and live sessions keep their slot
  number. So `attach d1` attaches a detached shell and `attach 2` takes over session 2. The
  greeting says `attach with 'attach d<n>'`.
- **The key is stored as is.** It is the wire-format blob, up to 128 B as pico-sshd records it,
  not its SHA-256. "Still trusted" is then a `config_key_find()` per pass over the few trusted
  keys, with no hashing.
- **Take-over moves the shell straight across.** The shell goes from the old slot to the new
  one with `shell_rebind()`, without passing through the detached table. A take-over therefore
  never fails for lack of room or of a ring. The old slot's `session_id` stays, so no new shell
  starts there before its connection closes.
- **`attach` is carried out after the pass.** The command runs inside the shell that attaching
  frees, so it only records the request. `sshd_poll()` carries it out once that shell's
  `shell_poll()` has returned, checking again what it names.
- **Chat.** `chat_unregister()` also drops the chat prompt when the shell is at it, so being in
  the room alone doesn't make a shell worth keeping.

## 13. As built (phase 3)

- The synthetic key is `KEY_ATTACHED`, given through a new `shell_raw_key()`. The fsterm call
  is `fsterm_attached(sh, t, scr, key)`, a key filter like `fsterm_size_key()`, rather than
  §6's `fsterm_reattach()`: the editor and the pager call it first in their key functions.
- `screen_new_terminal()` drops the rest of a row cut short (the new terminal never saw its
  start) and invalidates, so the first frame clears the screen. No frame is drawn before the new
  terminal answers the size query, or before half a second has passed.
- A take-over of a full-screen program first sends the old terminal back to its own screen
  (`ESC[?1049l`, cursor shown, autowrap on), then the "taken over" line.

