# Waking the main loop on events: design note (#1222)

> **Since 2027-01-01** `man install`, `tools/man-install.sh` and `src/man/man.c` are gone, and the
> firmware has no `man`. Where this note speaks of them it describes the time before.

Status (2026-12-16): built and merged; #1222 is closed. Phase A is PR #1233, phase 1 #1236,
phase 1b #1242, phase 2 #1248 and phase 3 #1251, with phase 3's board figures in #1254 and #1257.
Where the code differs from this note, the code is the reference.

The note was reviewed twice by different agents on 2026-12-13, with their
findings folded in (§10). The user took the eight decisions in §8 the same day. The note
follows the measurements in #1222, made with `load polls` (PR #1219). §2.1 comes from a survey
of every poll in the loop, made on the same date. Phase A's board pass (the same day) timed the
jobs from start to end and corrected §1, §4, §6 and phase A's goal (§7). A ceiling test the same
day (§4.1) showed what any wake can gain; with it the user split the wake sources over phases 1,
1b and 3 (§8, the remark under decision 8). Phase 1b's build (the same day) settled what §3.5 left
open: the helper's home and arguments, what "during a step" means, and the stepping session's own
TCP input (§3.5, "As built"). Before phase 2 the user moved the room and network conversions to
phase 3, with the wakes they wait for (§8, the remark under decision 4). Phase 2's build settled
how a wake reaches a job that isn't polled in the pass that took it (§3.4, "As built"). Phase 3
(2026-12-14, PR #1251) added the other wakes, reported every poll's time, and put the cap at
100 ms (§3.7); its board pass is in §7.

Terms:

- **Pass:** one run of the loop in `src/main.c`, calling every poll once.
- **Step:** one call of a job's step function, `bool (*shell_job_fn)(shell_t *, void *, bool
  cancel)` (`src/shell/shell.h:138`).
- **Turn:** each shell steps one background job per pass, taking them in turn (`bg_poll()`).
- **Hurry:** `shell_hurry()` (#1079), a step's way of saying it has more work ready, so the loop
  skips its sleep. Phase 2 renamed it `shell_job_ready()` (decision 4).

## 1. The problem

Every pass ends with `sleep_ms(5)` unless a step hurried. #1222 measured what that costs on
dev-1. Reading the code behind each measurement:

- **Jobs that stop hurrying sleep the full 5 ms, even when their work is ready again at the next
  pass.** #1222 put busy jobs at 20–33% of their time asleep, but it took the time asleep over
  the whole `load polls` window, which also holds the idle passes before and after the job, each
  with its sleep. Timed from the job's start to its end instead (phase A's board pass,
  2026-12-13, dev-1, `/sys/man/*` three times over):
  - `sha256sum` over SSH, its lines to the client: no sleep in the job. Its room check never
    failed, as it writes about 135 bytes a step, far under the 2 KB budget. #1222's 23% came
    from 2.7 MB of mail no longer on the card, timed over the window.
  - The background `sha256sum … | wc`: no sleep in the job either. `wc` there is a filter stage
    of the hash's own line (`src/shell/pipe.c`), not a command after it with a ring, so its room
    is the background job's held output, which `wc` never fills.
  - `cat … | sha256sum`, a real chain: asleep 20% (1.03 s of 5.16 s). Neither command hurries.
  - `cat` in a detached shell: asleep 29% (1.72 s of 5.87 s).
  - `cat` over SSH: asleep 40–55% (4.1 s of 10.2 s, 7.6 s of 13.9 s).

  The causes, from the code and from what phase A changed (§3.1):
  - **The SSH output budget.** A session may write 2 KB per pass (`SESSION_POLL_OUTPUT_BUDGET`,
    `src/ssh/sshd.c:55`), and `session_write_space()` reports only what is left of it
    (`sshd.c:218-228`). A job that writes more than that a pass stops at the budget, and the loop
    sleeps 5 ms, although the room comes back at the very next pass. A detached shell has the
    same budget (`detach.c`, `SSH_DETACH_BUDGET`) and no client behind it, so the budget is all
    that holds it. No interrupt is involved.
  - **A pipeline's ring.** In a line of several commands, `chain_step()` steps each command in
    turn (`shell_core.c`). A writer that finds its ring short of room stops, and the reader
    after it empties the ring in the same step, but nothing says the writer has room again, so
    the pass ends asleep. No interrupt is involved here either.
  - **TCP room.** When the client is slow to acknowledge, the room comes back when lwIP's
    `sent` callback runs, which can be at any time in the 5 ms. `cat` over SSH is held here:
    phase A's budget hurry left its sleep as it was.
  - `cp` hurries on every step that has work (`src/files/files.c:1181,1184`), and #1222 had it
    asleep 22%, over the same window. Timed inside the job (§4.1), it doesn't sleep: one sleep
    in 12.2 s. The card's speed decides it.
- **Jobs that wait still take turns.** A `tail -f` that only waits is still a running background
  job, and takes its turn. A hash job beside two `tail -f` took **49% longer**.
- **Core 1 waits too.** A Lua request is answered at most once per pass. Core 1's `__sev()` wakes
  core 0's sleep without ending it. Measured (§4.1): 1000 `sos.time()` calls take 2.84 s, about
  350 a second (two requests per sleep, not one), and core 0 is asleep for 89% of it.
- **`shell_hurry()` is one flag for the whole board**, and only shell jobs can set it.

Goals:

1. Work that is ready inside the loop runs at the next pass, with no sleep in between.
2. A pass starts within microseconds of an outside event a job waits for, instead of after up to
   5 ms.
3. A job that waits isn't stepped until its wait ends, so it takes no turn and costs no pass.
4. An idle board sleeps at least as much as today; a later phase lets it sleep longer, for power
   (#39).
5. Polls and jobs that aren't converted keep their behaviour. They may be stepped more often
   under traffic, never less often.

Not in scope, though #1222 found them too:

- console output that blocks the loop (151 ms passes): the UART at 115200 baud, then USB
  (#1222's comments), fixed in the console code;
- card and log writes that make long single passes: after the ext4 switch.

No scheduler order fixes those. They get their own notes.

Waking on input alone helps typing little: it saves at most 5 ms per key, about 2.5 ms on
average, against a median echo of 30 ms that is mostly Wi-Fi. Typing during another session's
batch job loses more, 25 ms at the median; that is phase 1b (§3.5), after phase 1.

## 2. What exists

| Piece | Where | What the design uses it for |
|---|---|---|
| `sleep_ms(5)` → `sleep_until()`: sets an alarm, then loops on `__wfe()` until the time | pico-sdk 2.3.1, `src/common/pico_time/time.c:516`, `:462` | It already wakes on every interrupt; it just goes back to sleep. |
| `best_effort_wfe_or_timeout(t)`: one wait for an event or until `t` | same file, `:520` | The new sleep: loop on it until a flag is set or the deadline passes. |
| USB console: TinyUSB's interrupt (a shared `USBCTRL_IRQ` handler) pends the stdio worker, which runs `tud_task` | SDK `pico_stdio_usb/stdio_usb.c:96-98,225-233` | Input arrives in an interrupt, not on a timer. |
| `stdio_set_chars_available_callback()`: called when console input arrives (USB and UART) | SDK `pico/stdio.h:160`; `stdio_usb.c:62-71`; `stdio_uart.c:172-187` | Console input as a wake source. |
| SSH `accept`, `recv`, `sent` and `err` callbacks | `src/ssh/pico-sshd/server.c:735,314,300,384,800-803` | Connections, data in, output room freed, a dead connection. |
| TLS `connected`, `recv` and `err` callbacks; TLS has no `sent` callback | `src/tls/tls.c:236,246,268,630` | HTTPS, mail, `fetch` and NTS key exchange. |
| NTS's UDP receive (`q_udp_recv`), DNS answers, `ping`'s raw receive, the Wi-Fi scan result | `src/time/nts.c:304`, `src/net/resolve.c:51-55`, `src/net/ping.c:105,346`, `src/net/wifi.c:248` | Answers arriving. |
| Core 1's request: `script_req.pending = true; __sev();`, and its output ring | `src/lua/lua_core1.c:61-72,74-97` | Already signals; core 1 also sets the wake flag (§3.3). |
| `shell_hurry()`, 16 callers (12 in `src/files/`, one in `src/mail/mail_read.c`, and phase A's in `sshd.c`, `detach.c` and `chain_step()`) | `src/shell/shell_core.c:1793-1802` | Becomes the "ready" answer of a step (§3.4). |
| Job stepping: `poll_fg()`, `poll_job()`, `bg_poll()`, `chain_step()`, `shell_sub_step()` | `src/shell/shell_core.c` | Where waits are kept and honoured (§3.4). |
| `load` and `load polls`: the time asleep and the time between passes | `src/core/load.c`, `src/core/polltime.c` | Show the effect, unchanged. |

### 2.1 What each poll waits for

From a survey of every function the loop calls. Two facts frame it:

- **lwIP doesn't depend on the loop.** TCP timers, retransmits, DHCP and DNS run from the CYW43
  async context's low-priority interrupt (`pico_cyw43_arch_lwip_threadsafe_background`,
  `pico_lwip/lwip_nosys.c:23-41`). The loop only takes the lwIP lock.
- **Console input is read, not signalled.** `console_read()` reads with `getchar_timeout_us(0)`
  (`src/main.c:112`), and nothing uses `stdio_set_chars_available_callback()` yet.

**Timed work.** Every poll with timed work already keeps its own deadline. None returns it yet,
but each is a module static, so a getter is easy:

| Poll | Its deadlines (period) |
|---|---|
| `wifi_poll` (`net/wifi.c`) | scan 10 s, connect 30 s, backoff, rejoin 3 s, DNS check 1 s, ARP keepalive 60 s |
| sshd start (`main.c`) | retry 5 s doubling to 60 s |
| `timesync_*` (`time/timesync.c`) | retry 30 s to 30 min; the periodic sync (hours) |
| `sensors_poll` | 10 s |
| `health_poll` (`core/health.c`) | per check, `due_us[]`: 10 s to 6 h |
| `rngkeys_poll` | hourly; 5 min after a failure |
| `glitchdet_poll` | 1 s |
| `timesync_poll`, `nts_poll` | SNTP 30 s; NTS key exchange 20 s, query 5 s |
| `tls_tick`, `tls_poll` | each connection's `deadline_us` |
| `shell_poll` | terminal width 320 ms; `tee` sync 1 s; the jobs' own times (below) |
| `login_poll` (`shell/login.c`) | disconnect grace 1 s; idle lock 10 min; password delay 1–30 s |
| `chat_poll` | ring freed after 60 s |
| `sshd_poll`, `ssh_server_service` | login grace 30 s or 5 s; drain 10 s without progress, 5 min in all; closing 2 s after the exit status; detached shells 30 min; busy log 10 s |
| `script_host_poll` | autorun 3 s then every 2 s; idle handle 2 s; core 1 parked after 30 s |
| `cron_poll` | the next wall-clock minute; table retry 10 s; task limit |
| `sdcard_poll` | card-detect debounce 50 ms |
| `logfile_poll` | flush 5 s after the first line; retries 5 s and 60 s; rotation (wall clock) |
| LED | `next_blink`, 50–1950 ms |

Until #1225, pico-sshd's 500 ms poll gave every open session a wake twice a second, and the SSH
deadlines above were checked then at the latest. That poll now flags a session only for a send
nothing else restarts, so these deadlines have no wake behind them. In phases 1 and 2 the 5 ms cap
still covers them. Phase 3 has to report each with `loop_due()`, like the rest of this table.

Jobs that wait for a time: `tail -f` (0.5 s), `watch` (0.5–60 s; its terminal helper 0.1–3 s),
the pager's progress (1 s), `ping` (1 s), `fetch`, `http` and mail (timeouts of 2 s to 15 min,
progress lines every 0.5 s), `wall`'s wait for room (2 s), the login delay, `rootsecret burn`
(30 s, 1 s hold).

**Work sized per pass.** None of it breaks with a longer sleep, but its throughput follows the
pass rate:

- 2 KB of output per SSH session and per detached shell (about 400 KB/s each today);
- 4 typed lines, 256 input bytes for a running job;
- one SFTP request;
- one background step per shell;
- one step of a multi-step health check;
- two log-file writes;
- 100 password-hash rounds (of 2000);
- Lua's 2 KB output ring, drained once a pass;
- the jobs bounded by `STEP_US` that don't hurry: `fetch`, `http`, `cat`, `sd check`, `man`
  install, the zone install, `health run`.

**Work ready with no flag.** These rely on the next pass coming soon and say so nowhere:

- a session that used up its 2 KB budget while its output buffer still had room (§1);
- a pipeline stage whose ring the next stage emptied in the same step (§1);
- the TLS handshake between server certificates (`WC_PENDING_E`, `tls/tls.c:745-749`);
- typed input left over for the next pass (`sh->ahead.len`, `shell_core.c:4233`);
- pico-sshd setting `work_pending` from the loop when input waits or a buffer holds data
  (`pico-sshd/server.c:1327,1357,1556` and after);
- `chat_deliver()`'s "the rest on a later pass" (`chat/chat.c:343`);
- a job held while its output backlog clears;
- Lua network requests answered "again next pass" (`script/script_host.c:751`).

**Polled hardware, no interrupt:** card detect (every pass), the BOOTSEL button in
`rootsecret burn`, the glitch detector (1 s), the Wi-Fi link status, USB DTR.

**One trap, fixed at the source (#1225).** `ssh_server_poll()` set `work_pending` every 500 ms
for every open session, even an idle one (`pico-sshd/server.c:377-389`). It was left from upstream
pico-sshd, which did all of a session's work in that callback; 811cfde3 moved the work to the
loop and kept the poll as a retry. Events cover every case but one: `tcp_write()` failing for
want of lwIP heap while nothing of the session is unacknowledged, when no sent callback will
come. #1225 makes the poll mark only a session whose send was refused with nothing queued, so
an idle session, or a client that stopped reading, wakes nothing, and that one case keeps its
retry.

Nothing found needs a call at least every 5 ms to be correct. A longer sleep changes three things
(§7, phase 3):

- reaction time: card detect, a USB terminal that drops and comes back inside one sleep, a short
  BOOTSEL press;
- the log ring, which fills between passes;
- `load`'s core 1 figure, which is sampled once a pass.

## 3. The design

### 3.1 Work ready inside the loop says so (phase A)

The first two causes in §1 involve no interrupt, so they need no new sleep. They need the code
that knows the work is ready to say so through today's `shell_hurry()`:

- **`sshd_poll()`:** after a session's output has been sent, its shell hurries if it stopped at
  this pass's budget: a job was offered less room than the output buffer had, once more than
  half the budget was used, or the shell's output reached the budget, so its input waits. Only
  while the buffer has room and no backlog holds the job (`ssh_session_output_backlog()`). The
  room is there again at the next pass.
- **`detach_poll()`:** a detached shell that wrote more than half its budget in the pass
  hurries. Its ring keeps the newest bytes, so it always takes more.
- **`chain_step()`:** when a command took at least an eighth of a ring (512 bytes) whose writer,
  earlier in the same step, was offered under half of it, the line hurries. The writer has room
  again.

These are a few lines each, measured against today's `sleep_ms(5)` before anything else changes
(§1, §4). They're also the cases where a ready flag could stay set without progress (§9), so
each needs bytes to have moved in that pass: more than half the budget written for a session or
a detached shell, an eighth of the ring read in a line. A job that prints a little on every step
still sleeps, and a reader that takes a few bytes a step can't keep the loop awake.

### 3.2 The loop's sleep (phase 1)

A small module, `src/core/loopwake.[ch]`, holds two things: a **wake flag**, which any context on
either core may set, and the **earliest due time** the polls asked for in this pass.

```c
// Any context, either core: work has arrived for the loop, of the given classes (§3.4).
// Stores the bits, then __dsb(), then __sev().
void loop_wake(uint32_t classes);
// During a pass: this pass wants the next one to start no later than `at_us`.
void loop_due(uint64_t at_us);
// During a pass: the next pass should start at once (work is ready). shell_hurry() calls it,
// shell_job_ready() from phase 2 (decision 4).
void loop_due_now(void);

// The main loop's side. The clock and the wait are passed in, so the host tests run the sleep
// on a fake clock; on the board they are time_us_64() and best_effort_wfe_or_timeout().
uint32_t loop_pass_begin(void);         // takes the wake bits for this pass, clears the due time
void loop_sleep(uint64_t (*clock)(void), void (*wait)(uint64_t until_us));
```

At the end of a pass, `loop_sleep()` replaces `sleep_ms(5)`:

```c
uint64_t until = min(due_us, clock() + LOOP_SLEEP_MAX_US);
while (!wake.bits && clock() < until)
    wait(until);                        // best_effort_wfe_or_timeout(from_us_since_boot(until))
```

- **No lost wakeups.** The bits are taken (read and cleared) at the top of a pass, before any poll
  runs.
  - A wake that arrives during the pass leaves bits set, so the sleep is skipped.
  - A wake that arrives between the check and the `__wfe()` has already set the event register
    with its `__sev()`, so the `__wfe()` returns at once and the bits are checked again.
  - A wake from before the take isn't lost either: the polls that run after it find the work it
    announced.
  - The first `best_effort_wfe_or_timeout()` of a sleep adds an alarm, which forces an alarm
    interrupt whose handler ends with `__sev()` (SDK `time.c:341,386-416,560-574`). So the
    first wait can return early, which is harmless: the loop checks again.
  - Interrupts are enabled in thread mode, so `SEVONPEND` isn't needed.
- **Ordering.** Setting bits is an atomic OR (`__atomic_fetch_or`, LDREX/STREX), since core 1 and
  core 0's interrupts set them at once. The exclusives work across both cores on main SRAM, through
  the RP2350's Global Exclusive Monitor (datasheet §2.1.6, pp. 25–27, checked in phase 1). Outside
  0x20000000–0x20082000, PSRAM and XIP included, every exclusive fails and the loop never ends,
  so the bits are a plain static in `.bss`. Each core's `SEV` reaches the other's event register,
  and the flag is sticky (§3.3, p. 82). Taking them is an atomic exchange with acquire order
  (`__atomic_exchange_n(..., __ATOMIC_ACQUIRE)`), so core 0 reads `script_req.pending` and other shared
  data only after the take. `loop_wake()` sets, then `__dsb()`, then `__sev()`; a `__dmb()` doesn't
  order the `SEV`. The SDK's spin locks (software on the RP2350, the default) never `__wfe()`
  (`hardware/sync/spin_lock.h:312`), so they can't swallow the event. On core 1, `request()` sets
  `script_req.pending`, then `__dmb()`, then calls `loop_wake()`. In the other order, core 0 could
  wake, take the bits and run `script_host_poll()` before `pending` is visible, then sleep.
- **Interrupts that bring no work go back to waiting.** CYW43 interrupts, USB traffic for other
  endpoints and alarms wake the `__wfe()`, find no bits and wait again. They don't start a
  342 µs pass (the idle pass cost measured in #1222). The cost of each such wake is a few
  microseconds; phase 1's counters measure it.
- **The cap.** `LOOP_SLEEP_MAX_US` starts at 5 ms, the sleep of today, so no pass ever starts
  later than it does now and nothing timed can be late (decision 1). A longer cap is phase 3.
- **If the alarm pool is full,** `best_effort_wfe_or_timeout()` busy-waits (SDK `time.c:561-564`),
  the same fallback `sleep_ms()` has.
- **Counters (test builds, in `load polls`):** waits (calls of the wait, each at most one
  `__wfe()`: none when the time has passed or the alarm pool is full), wakes by class, sleeps
  ended or skipped by a wake (one set before the sleep skips it), by a due time or by the cap,
  passes that found work ready and didn't sleep, and the longest run of passes without a sleep.
  These replace a separate measuring phase: the first board run of phase 1 shows the spurious-wake
  cost, and the pass rate under traffic, before anything depends on them.

### 3.3 The wake sources

Each source sets its class bits, and nothing else, in the callback it already has. Phase 1 adds
core 1's; phase 1b the console and SSH input; phase 3 the rest (§8, the remark under
decision 8):

| Source | Callback or place | Context | Class |
|---|---|---|---|
| Console input (USB and UART) | a new `stdio_set_chars_available_callback()` handler | USB stdio worker interrupt; UART RX interrupt | `WAKE_CONSOLE` |
| SSH: connection accepted, data in, connection lost | `ssh_server_accept`, `ssh_server_recv`, `ssh_server_err` | lwIP (CYW43 background interrupt) | `WAKE_SSH_IN(slot)` for a logged-in shell; `WAKE_SSH_SFTP` for SFTP, not typing (decision 8); `WAKE_SSH_PRE` before the login (decision 5's gap) |
| SSH: output room freed | `ssh_server_sent`, and `ssh_server_poll` only for a blocked send (#1225, §2.1) | lwIP | `WAKE_SSH_ROOM(slot)` |
| TLS: connected, data in, connection lost | `tcp_connected_cb`, `tcp_recv_cb`, `tcp_err_cb` | lwIP | `WAKE_NET` |
| NTS answer, DNS answer, `ping` reply, Wi-Fi scan result | `q_udp_recv`, the resolver's callbacks, `ping`'s `recv_cb`, `scan_result` | lwIP, CYW43 driver | `WAKE_NET` |
| Wi-Fi link lost or back | `wifi_poll()`, when the polled link status changes | the loop | `WAKE_NET` |
| A program's request for a file | `ask()` in `run_core1.c` | core 1 | `WAKE_FILE_CALL`: of its own, so that `native_poll()` can go on with such requests in the same pass until anything else wants the loop (`loop_wanted()`) |
| A Lua request; Lua's output after core 0 drained it all, or past half full; a prompt line run; a script's end | `request()`, `sos_lua_write()`, `run_repl()` and `core1_main()` in `lua_core1.c`, in place of their `__sev()` | core 1 | `WAKE_CORE1` |
| Room or data that appears through the loop's own work: a detached shell's ring drained, background output shown, a chat post, a job ended | where it happens | the loop | `WAKE_LOOP` |

- **Wakes merge.** Wakes that arrive during a pass set bits that the next pass takes all at once.
  So a stream of packets makes at most one pass per pass time, not one pass per packet.
- **Input and room are separate classes.** `ssh_server_sent` runs on every ACK of a session's
  output, so during a transfer `WAKE_SSH_ROOM` fires all the time. A job waiting for room waits
  for that; nothing that waits for input (§3.5 included) is woken by it.
- **Remote peers can still drive the loop.** `ssh_server_recv` also runs for connections that
  haven't logged in. A stream of small packets from such a client could keep core 0 near 100%,
  running passes whose polls mostly have nothing to do. Decision 5 sets a minimum gap for wakes
  from sessions that haven't logged in, and `health` warns past a number of passes per second.
  As built (phase 1b): such connections wake with their own class, `WAKE_SSH_PRE`. A sleep that
  only it would end lasts until `LOOP_GAP_US` (1 ms) after the last pass it started, never past
  the cap or a due time. The loop counts the passes that nothing but such a wake started
  (`load_pass_peer()`), and `health`'s `load` check warns past 200 of them a second over the
  last minute (`HEALTH_PEER_PASSES_WARN`). Under the gap they reach about 1000; a login takes a
  few dozen. Not a threshold on all passes: Lua, an SFTP upload or a hurried job raise those for
  good reason, and the gap keeps a peer's below any line that would leave them alone.
  `ping`'s raw pcb receives any ICMP while it runs, a smaller source of the same kind; it gets
  the same gap.
- **Core 1 sets its own bits; the sleep doesn't look at `script_req.pending`.** A request that
  core 0 keeps open across passes (a Lua HTTP read waiting for the network) would otherwise stop
  the loop from ever sleeping. Its answer is woken by the TLS callback instead. Output wakes only
  when core 0 had drained all there was (the tail at the old head), or the ring passed half
  full, so a `print` loop wakes the loop once per drain, not once per write. The background drain
  takes all there was when it started, and the terminal's as much as the terminal has room for,
  so a script that prints all the time still gets a pass each pass, as output work should: one
  with no terminal, whose lines go to the log, keeps core 0 running passes back to back while it
  prints. One whose terminal is full waits for room and doesn't wake the loop. The edge can be
  missed when core 0 drains while core 1 writes. Phase 1 closes it two ways (`lua_core1.c`, `script_host.c`):
  - The terminal's drain stores the tail, then reads the head again, and core 1 stores the head,
    then reads the tail, with a barrier between each pair. So either core 0 sees the new bytes or
    core 1 sees the drained tail and wakes.
  - The background drain stops at the head it read first. After it, core 0 calls
    `loop_due_now()` if the ring holds bytes.
- **Core 1's other hand-overs wake too** (phase 1): a prompt line run, the names for Tab, and a
  script's end. Each told core 0 with a `__sev()` that the old sleep slept through.
- **Work found ready during a pass calls `loop_due_now()`**, like a hurrying job. That covers
  §3.1 and the other places §2.1 lists as ready with no flag: the TLS handshake between
  certificates, leftover typed input, pico-sshd's own `work_pending`, and Lua requests answered
  "again next pass". Each place calls it only when it made progress in this pass (§9). In phase 1
  this is a throughput gain, since work sized per pass gets more passes; from phase 3 on it is
  required.
- **TLS output room has no callback** (`tls.c` sets no `tcp_sent`). Until one is added, a TLS job
  that waits for room waits for a time (§3.4).

### 3.4 Jobs: saying what a step waits for (phase 2)

The step's signature stays, so every job command keeps working. The 16 callers of
`shell_hurry()`, phase A's three included, are renamed to `shell_job_ready()` (decision 4). A step
that returns `true` (more to do) may first call:

```c
void shell_job_ready(shell_t *sh);              // work ready: step me next pass, don't sleep
void shell_job_wait_until(shell_t *sh, uint64_t at_us);    // don't step me before at_us
void shell_job_wait_room(shell_t *sh, uint64_t until_us);  // my output has no room (below)
void shell_job_wait_event(shell_t *sh, uint32_t classes, uint64_t until_us);
```

**What each call means:**

- **`shell_job_ready()` is today's `shell_hurry()`**, under the name that matches the other
  three. `shell_hurry()` and `shell_hurry_take()` are removed (decision 4). It sets
  `loop_due_now()`, and still means "I have work", which no event can tell the loop. The card
  driver is synchronous, so there is no "card ready" interrupt.
- **`shell_job_wait_until()`** is for jobs that wait for a time: `tail -f` (every 0.5 s),
  `watch`, a retry. `shell_poll()` doesn't step the job before then, and passes the time to
  `loop_due()`.
- **`shell_job_wait_room()`** is for a job whose output has no room. The job can't tell where its
  output goes; the shell can (`shell_write_space()`, `shell_core.c:1886-1916`), and it picks the
  wait:
  - to an SSH session: wait for `WAKE_SSH_ROOM(slot)`;
  - into a pipeline's ring: no wait, since the stage that empties it runs in the same job (§3.1);
  - into a background or detached shell's ring: wait for `WAKE_LOOP`, set by whatever shows or
    drains it;
  - to the console: a short time (USB has no room callback);
  - to a file or a capture: no wait.
- **`shell_job_wait_event()`** is for jobs that wait for data or an answer: a network answer, a
  Lua answer, a key.

**Every event wait has a deadline.** `until_us` is required:

- It is the job's own timeout if it has one: `fetch` and `http` 30 s with no progress, IMAP's
  30 s of silence, NTS's 5 s.
- Otherwise it is at most 1 s (decision 7).

That way a lost wake, a source nobody listed, a connection that dies with no callback, or Wi-Fi
that drops silently costs at most the deadline. The job is stepped then, sees its own timeout or
the dead connection, and ends. A job never waits for an event that can't come.

**The rules:**

- **The wait lives in the job** (`shell_job_t`, `sh->job`), so it moves with the job between the
  foreground and the background (`bg_enter`, `bg_leave`, `ctx_take`, `shell_core.c:2074`).
  It is cleared at the start of every step and by `shell_run_job()`.
- **Several calls in one step combine.** "Ready" beats everything. Times: the earliest wins. An
  event wait with a time means either one.
- **Wakes are latched into the jobs that wait for them.** The bits are taken once a pass, and a
  waiting job may not be stepped in that pass: `bg_poll()` steps one background job per pass
  (`shell_core.c:2278-2290`), and a foreground job held by `out_backlog` isn't stepped
  (`shell_core.c:4224-4226`). So each pass, before choosing a turn, `shell_poll()` (and
  `detach_poll()` for detached shells) compares the bits taken in that pass with every waiting
  job, foreground, background and detached, and marks the ones they end as woken. A wake that
  arrives during a step lands in the next pass's take, and is latched then, so it isn't lost
  either.
- **Input ends any wait.** The skip is made inside `poll_job()` and `poll_raw()`
  (`shell_core.c:4094`), after their input read (`shell_core.c:4144-4170`): Ctrl-C, Ctrl-Z and every
  key for a raw-mode job end the wait, including the resize that `shell_raw_key()` delivers.
- **Every cancel gets its step:** Ctrl-C, `kill`, the session ending, a detached shell expiring,
  a removed key ending a session.
- **A skipped background job still ticks.** `pipe_tick()` (the 1 s sync of `tee` and `>`) runs
  inside `bg_step()` (`shell_core.c:2238-2243`). It keeps running for a waiting job, or its due
  time joins the job's.
- **`bg_poll()` takes the next background job that isn't waiting,** so a waiting job takes no
  turn.
- **Pipelines.** `chain_step()` runs every stage inside one job step (`shell_core.c:1349-1394`).
  The job waits only when every running stage waits. A stage reading an empty ring counts as
  waiting on the stage before it. So `tail -f | grep x` waits as `tail -f` does.
- **Scripts.** These run their lines through `shell_sub_step()` (`script.c:262`,
  `shell_core.c:3044-3075`); the inner job's wait becomes the outer job's.
- **Cron** steps its task through `shell_sub_step()` from `cron_poll()` (`cron.c:610`), outside
  `poll_fg()` and `bg_poll()`. It ignores waits in phase 2 and steps the task every pass, as
  today.
- **Without a call, a job behaves as today.** It is stepped every pass (in the foreground) or on
  its turn (in the background), and the loop sleeps up to the cap.

**As built (phase 2):**

- **A wake reaches a waiting job through the pass counter, not a compare in `shell_poll()`.**
  `shell_poll()` isn't run for every shell in every pass, so marking the jobs from each pass's bits
  could miss a wake. Instead `loop_pass_begin()` counts the passes and keeps, for each class, the
  last pass that took its bit. A wait keeps the pass its step ran in (`loop_pass_now()`), and
  `loop_woken_since(classes, pass)` ends it once a later pass took one of its bits. A wake taken by
  the step's own pass came before the step, which saw its work; one during the step is taken by
  the next pass, so it counts. The cost is 4 bytes per class and 24 per job context
  (`shell_wait_t`). The counter is 32 bits: a class quiet for 2^30 passes is pulled forward, so
  the comparison never wraps.
- **The wait is `shell_wait_t` in `shell_job_t`:** a time, the classes and their pass, and
  `ready`. The poller clears it before each step (`poll_job()`, `poll_raw()`, `bg_step()`,
  `shell_sub_step()` for a script's line, `chain_step()` for each command), and `shell_run_job()`
  clears it too.
- **Where a job is held:** `poll_job()` after its input read, unless Ctrl-C or Ctrl-Z came;
  `poll_raw()` unless a key came; `bg_poll()` passes over it. `shell_raw_key()` (a resize, a
  terminal attached) clears it. While held, its time goes to `loop_due()`: every waiting
  background job's in each pass, and a foreground job's held by its output backlog too. Cancels
  call the step directly, so they are never held.
- **Hurries from outside a step** (phase A's in `sshd_poll()` and `detach_poll()`, after the
  shell's poll) call `loop_due_now()`, not `shell_job_ready()`, which would mark the foreground
  job ready and end its wait.
- **Pipelines:** a command counts as waiting when it set a wait, or when the command before it
  waits and, in this step, it asked its ring for input (`shell_read_in()`), found none, wrote
  nothing, and wasn't offered less than 256 bytes of room (a job short of room is stepped every
  pass until phase 3). A reader with other work, such as Lua serving core 1, doesn't ask its ring
  each step, so its writer's wait doesn't hold it. One that ended, or that had its ring end,
  makes the line step again.
- **A pager's producer and `watch`'s command don't pass their wait on.** They are stepped inside
  the pager's or `watch`'s step (`shell_pipe_feed()`, `shell_capture_feed()`), which keeps its own
  wait around them: the pager and `watch` don't wait while their command runs.
- **Ticks:** a waiting line with a stage that ticks (`tee`, `>`) waits at most 0.5 s outside the
  foreground, so its file is still synced within about 1.5 s. Its tick runs only in its steps
  there (`bg_step()`, `shell_sub_step()`); the foreground ticks every pass.
- **`shell_job_wait_room()` waits 1 ms on every channel and background ring for now**
  (`SHELL_ROOM_WAIT_US`, the console's short time), and not at all into a ring, a capture or a
  file. Phase 3 gives the channels their room classes. Nothing calls it in phase 2.
- **The conversions:** `tail -f` waits for its next look (0.5 s), unless its output is held for
  room. `watch` waits between runs, with its frame out, until the next run, the header's next
  second, or fsterm's own times (`fsterm_due()`: the size question's wait and expiry, a resize,
  the console's log count). The pager waits when idle with its frame out, for a key or fsterm's
  times. `ping` waits between a reply and its next request. Each waits 1 s at most. The pager's
  1 s progress line wasn't converted: it runs during a scan, which is work stepped every pass. A
  `ping` waiting for its reply, `dmesg -w` waiting for log lines and `tail -f` waiting for room
  wait for wakes that come in phase 3.

**Wake classes, not one count (decision 2).** A waiting job names the classes it waits for. Each
class has a bit: console, SSH input and SSH room for each slot, network, core 1, the loop's own.
With 3 SSH slots that is 10 bits. A job's wait ends only
when one of its bits arrives. With a single count for the whole board, every packet of an SSH
transfer would end every waiting job's wait, and the turns of §1 would be back during any
transfer.

### 3.5 Batch steps give way to typing (phase 1b)

#1222 measured the echo median at 55 ms while another SSH session ran `sha256sum`, against 30 ms
idle. That hash job took about 14 ms a pass and mostly hurried, so the loop seldom slept. A
keystroke for session B that arrives during session A's step waits for:

1. **the rest of the pass**, about 7 ms on average. `sshd_poll()` runs `ssh_server_service()`
   first (`src/ssh/sshd.c:501`, called from `src/main.c:432`), then each slot's `shell_poll()`,
   then its `ssh_session_send_output()` (`sshd.c:503-565`), so input that arrives after the
   service waits for the next pass;
2. **the 5 ms sleep**, when there is one;
3. **A's next step, when A has the lower slot**: about 14 ms, as B echoes after A's step;
4. **other packets ahead of it.** `ssh_session_process_input()` calls `wolfSSH_worker()` once per
   session per pass (`pico-sshd/server.c:1125`), and that handles one SSH packet. Input left
   over is marked `work_pending`. A keystroke behind a window adjust, a keepalive or OpenSSH's
   keystroke-timing chaff (a packet every 20 ms while typing) is decrypted a pass later.

1 + 3 and part of 2 come to about 22–25 ms, which matches the 25 ms measured. #1222 doesn't
record which slot A had. The console's section comes before `sshd`'s, so console typing waits
for 1 and 2 only. One more path decrypts input: `ssh_session_write()` runs
`ssh_session_process_input()` inside a job's write when `rb_out` is full (`server.c:1913-1916`).

**The fix has three parts.**

- **SSH input is decrypted in the pass it arrives in.** For a shell session,
  `ssh_server_service()` calls `wolfSSH_worker()` again while `rb_tcp_in` holds data, within a
  small time budget (about 1 ms), instead of once per pass. A keystroke behind other packets then
  reaches `rb_in` in the same pass.
- **"Typing waits" is a fact about the shells, not a wake bit.** After `ssh_server_service()`,
  typing waits when a slot with a shell (SFTP slots don't count) has unread bytes in `rb_in`,
  or input left in `rb_tcp_in`. The job's own session counts too: its typed input includes
  Ctrl-C. The condition clears by itself once that shell has read its input, so A doesn't give
  way for a keystroke another session already handled. Wake bits can't serve here:
  `WAKE_SSH_ROOM` fires on every ACK of A's own output, and `WAKE_SSH_IN` on every window adjust
  and chaff packet, none of which is typing.
- **During a step,** typing waits also when `WAKE_SSH_IN` arrives for another shell slot, or
  `WAKE_CONSOLE` for the console. A's own `WAKE_SSH_IN` doesn't count here, since the client's
  window adjusts for A's output would end every step. A Ctrl-C for A is seen at A's next step,
  within its budget.

The batch steps check this through a helper:

```c
// A job step's loop condition: within its budget, and no typing waits. `rounds` is the number of
// rounds done in this step: with 0 it returns true, so a step always does at least one.
bool shell_step_more(uint64_t t0_us, uint32_t budget_us, unsigned rounds);
```

Most of those loops test the condition before the first round (`while (time_us_64() - t0 <
STEP_US)`, as in `sums.c:211`); `tar.c:852`, `gzip.c:432` and `tar_create.c:596` are do-while
loops already. The `rounds` argument keeps the rule in either form.

**The rules:**

- **A step always does at least one round** before the helper can end it, so a batch job
  always moves, however much input flows.
- **A job that gives way returns `true`** (more to do), as when its budget runs out.
- **What changes:** the step loops, the helper and the typing state in the shell and `sshd`,
  and the extra `wolfSSH_worker()` calls (§5). Nothing else in the shell changes.

**What it should give:**

- The wait drops to one round of the batch job, plus the end of the pass. A round is short for
  a hash (about 1–2 ms), but longer for others: a card read and write for `cp` (#1222 saw 66 ms
  `sshd` passes), an inflate for `tar` and `gzip`. The echo during a hash job should come back
  near the idle median; during `cp`, by less.
- It costs the batch job one pass's overhead per keystroke, about 0.4 ms, so a few percent at
  typing speed, and nothing when nobody types.

A pasted or piped flood of input into a shell would make every step give way after one round.
The job still moves, one round per pass. Phase 1b's board pass measures how much that costs.

**As built (phase 1b):**

- **The helper is `loop_step_more(t0_us, now_us, budget_us, rounds)` in `core/loopwake.h`,** not
  `shell_step_more()` in the shell. Lua's `sos.hashfile`, the health job, `tzzone.c` and the
  network jobs step too, and their host tests don't link the shell. The caller passes the time,
  so each module keeps its own clock (the host tests fake it). The do-while loops pass 1 for
  `rounds`.
- **"During a step" is since the step's first check.** The bits gather through the whole pass,
  so a keystroke that an earlier poll of the pass has handled already would otherwise end every
  later step. `loop_step_more()` keeps the bits it saw at the step's first call (a new `t0_us`
  starts a new step) and counts only the ones that came after.
- **For the stepping session, only `rb_in` counts.** Its `rb_tcp_in` fills with its client's
  window adjusts for the job's own output, the same reason its own `WAKE_SSH_IN` doesn't count.
  Its typed input reaches `rb_in` in the next service; its shell reads that before the next step
  (`poll_job()`), Ctrl-C included.
- **The typing state is read live,** through checks `sshd.c` (`typing_waits()`) and `main.c`
  (`console_typing()`: the UART's receive count, and USB CDC's while a terminal holds DTR, as
  stdio reads it only then) register, not once after the
  service: the console's steps run before `sshd_poll()` in the pass. The console needs its
  check as SSH does: a key that came before a step began has no wake in it, and without the
  check only the step running when it came would give way.
- **Input its shell can't read yet doesn't count** (`ssh_session_input_waiting()`). While a
  session's output fills `rb_out` past its reserve, `ssh_session_read()` holds its input back. A
  client that stops reading (suspended, say) would otherwise hold every batch step on the board
  to a round a pass for as long as it stays connected.
- **SFTP has its own class,** `WAKE_SSH_SFTP`, which ends no step: an upload's segments aren't
  typing (decision 8).
- **The extra `wolfSSH_worker()` calls** check the time after each call, so a rekey whose two
  packets come together now runs both in one pass, and a paste costs up to 1 ms per shell
  session per pass. Both are bounded, and both happened a pass later before.

### 3.6 What doesn't change

- **The watchdog** is still fed once a pass. A longer cap (phase 3) must stay far below its 8 s.
- **`load` counts the time in `loop_sleep()` as idle**, as it counts `sleep_ms()` today.
  `load polls` keeps measuring the time between passes.
- **Interrupt handlers still only buffer data and set flags.** Each new line sets one more.

### 3.7 The longer sleep (phase 3, as built)

The cap is 100 ms (`LOOP_SLEEP_MAX_US`, decision 3). What brings each pass sooner:

- **The wakes of §3.3,** all of them now:
  - `WAKE_SSH_ROOM(slot)` from pico-sshd's sent callback, its poll's retry of a refused send, and
    its service when it handed output on from the session's buffer (the client's window opened with
    nothing in flight, so no ACK would report the room: the board pass found `cat` stepped at the
    next 100 ms pass then, 5.0 s once against 2.3 s). Before the login it is `WAKE_SSH_PRE`'s, and
    an SFTP session's is `WAKE_SSH_SFTP`.
  - `WAKE_NET` from TLS (connected, data in, lost, a DNS answer), NTS (its DNS answer and
    reply), SNTP's reply, `ping` (its DNS answer, a reply or an ICMP error to its request),
    Lua's DNS answer, a Wi-Fi scan result for one of our networks, and the link coming up or
    going (`wifi_poll()`).
  - `WAKE_LOOP` from a background job's held output shown (when the step passed some on: a client
    that stopped reading kept the loop awake before the review) or freed, a detached shell's
    budget used (room again next pass), a chat post, and every log message.
  - `WAKE_CONSOLE` also from the USB link's mount and unmount.
  - `WAKE_NET` also from the TLS handshake paused between certificates (`WC_PENDING_E`): no
    event comes for it, and `fetch` and `http` wait for `WAKE_NET` in the step that polls it.
  - TLS now has a sent callback, which wakes the loop with `WAKE_NET`. So a TLS writer that
    found no room tries again at the next ACK, and §3.3's "waits for a time" isn't needed.
- **Every timer in §2.1 is reported with `loop_due()`,** by the poll that keeps it: Wi-Fi (the scan,
  the join, the backoff, the DNS check, the keepalive, the SSID list), the SSH start's retry (only
  while it is still to come: with no host key it stays past, which kept the loop awake before the
  review), time sync (its retry, the periodic sync, SNTP's timeout), NTS (the key exchange's 20 s,
  the query's 5 s), sensors, health's checks, the master DRBG's reseed, the glitch detector's
  second, TLS's handshake deadlines, the shell's width question and `tee`'s tick, the console's
  disconnect and idle locks, chat's ring, SSH's login grace and drain limits and busy log, a
  detached shell's 30 minutes, Lua's autorun, held handle and park, cron's minute, retry, task limit
  and Lua grace, the log files' flush, rotation and retries, the card's debounce, `mem release`'s delay, and
  the LED. (The removal trace's flush and the directory tables' idle release, left out as checked
  every pass, went in ext4 phase 4's step 4.)
- **Work found ready calls `loop_due_now()`:** a job's first step (`shell_run_job()`), typed input
  left for the next pass (past the four lines, past 256 bytes read during a job, or typed during
  a job that just ended), a health check's next step and a second check due in the same pass, the
  log files past two flushes, NTS's next sample and its end, a cron
  task's start, and the login's password check (a step of 100 rounds).
  - **pico-sshd's `work_pending` hurries only after progress:** the session's state, its rings
    or the bytes it sent moved in its service. One left with input for its shell, once the shell
    has read some, hurries too (`ssh_session_input_ready()`). Before the login the hurry is a
    `WAKE_SSH_PRE` wake, so decision 5's gap holds it. Work that can't move waits for the
    event that unblocks it, so a stuck session doesn't keep the loop awake (§9).
- **The polled hardware** has its own short times: the USB terminal's line state every 100 ms
  while the console is logged in, the card-detect pin every 100 ms while a card is in, the Wi-Fi
  link every 100 ms while joining and every second while up. BOOTSEL in `rootsecret burn` is
  read by its job, stepped every 5 ms (below).
- **`load` samples core 1 on a timer** (10 ms) while a script may run, not once a pass
  (`load_core1_add()`). Its alarm ends a `__wfe()`, which finds no wake and waits again.

**Jobs.** A step that called none of the four calls is stepped again within 5 ms
(`SHELL_STEP_AGAIN_US`): the old sleep, so a job not converted keeps its pace while the loop
sleeps longer. Its time goes to `loop_due()` after each step, in the foreground, in the
background (every running job's, each pass) and for cron's task (`shell_job_due()`). Converted:

- **Room:** `shell_job_room(sh, need)` (at most what the output offers when empty, `space_max`),
  at every "no room: return true" in the commands, and
  `shell_job_wait_room()` where they size their writes (`cat`, `zcat`, `tar`, `tail`, `fetch`,
  `http`, the mail view). The wait is the channel's room class (`shell_io_t.room_wake`): an SSH
  session's `WAKE_SSH_ROOM(slot)`, which sshd also wakes when the budget cut the room (it is back
  next pass); a detached shell's `WAKE_LOOP`; a background job's ring `WAKE_LOOP`. A channel
  without one waits 1 ms: cron's log, short while its second's lines are used up, and the locked
  console's held output. The console's own is `WAKE_CONSOLE_ROOM`, since #1259: its USB buffer has
  room again (`src/shell/console_board.c`).
- **The network:** `fetch` and `http` wait for `WAKE_NET` when nothing came, at most 0.5 s
  (`fetch`'s progress line) or 1 s; when their step's budget ran out they say they are ready.
  `ping` waits for its DNS answer and its reply. `dmesg -w` waits for a log message.
- **Mail** (since #1263, `src/mail/mail_net.h`): its state machines mix network waits with card
  work, so the jobs' transport keeps the score of each step instead. A step that moved bytes, one
  that read nothing at all (the session is held for card work) and one with no answer outstanding
  are ready; one that asked, got nothing and moved nothing waits for `WAKE_NET`, at most 1 s, or
  100 ms after a refused write (no wake comes when lwIP was out of memory with none of our bytes
  on their way). The card's jobs (`mail list`, `mail save`, the view, the draft's build, the quote)
  say they are ready. Under the full-screen reader, which is the job there, a wait is dropped: a
  mail step that waits for the server is stepped every 5 ms, as before; a ready one at once.
- **Not converted, so stepped every 5 ms as before:** the Lua job, raw-mode jobs
  other than the pager and `watch` (the editor), `rootsecret burn`, and the jobs bounded by a step
  budget that don't say they are ready (`man`, the zone install, `sd check`, `health run`).

**Where this differs from §3.3 and §7:** every log message wakes the loop, not only past half
the ring: `dmesg -w` waits for its lines, and a message logged in interrupt context reaches the
console then, not a cap later. A loop that logs every pass would never sleep; the counters'
longest awake run shows that.

## 4. Expected and measured

Each row is a cost from #1222 or a phase's probe, what the note expected of the change, and what
dev-1's board pass measured (each job timed from start to end, against main on the same day; cron's
minute on main and the other timers on a probe image, after phase 3's merge, §7). The expectations
are the note's own before each pass: the first draft (2026-12-13), the revision after the ceiling
test (§4.1), and each phase's "done when" (§7). Phase A's first two rows are the exception: their
costs were found at its pass, and their expectation is the goal it was rewritten to then. Verdicts:
**met**, **better**, **missed** and **no cost** (no time lost to the cost expected).

| Cost before | Phase | Expected | Measured | Verdict |
|---|---|---|---|---|
| `cat … \| sha256sum` asleep 20%: the pipeline's ring | A (§3.1) | Found at phase A's pass; the goal then: no longer asleep while its work is ready | 5.16 s to 4.20 s, no longer asleep | Met |
| `cat` in a detached shell asleep 29%: the 2 KB budget | A | Found at the pass, with the same goal | 5.87 s to 4.02 s, two sleeps | Met |
| `sha256sum` over SSH asleep 23%, the background `sha256sum \| wc` 30% | A | Little time asleep (the first draft) | No sleep in either job: #1222's figures were the window's idle passes (§1) | No cost |
| `cat` over SSH asleep 40–55% | 1 (first draft), then none | Phase 1's `sent` wake for the client's TCP room (first draft); after §4.1, nothing to gain | As fast with a 1 ms sleep (§4.1): Wi-Fi and TCP decide it. Phase 3, after its room fix (§3.7): 2.22–2.71 s in six runs against main's 2.24–4.56 s in eight | No cost: asleep, but no slower for it |
| `cp` asleep 22% over the window | 1, then none | Found by phase 1's counters and fixed where it is | The ceiling test, before phase 1, found no sleep in the job (§4.1) | No cost |
| A background job waiting for a time takes turns: +49% | 2 (§3.4) | The +49% gone | A 1.9 MB hash beside two `tail -f`: 1.66 s on main, 1.12 s (1.11 s alone). Beside a script whose line is `tail -f`: 1.39 s, 1.11 s | Met |
| Lua requests: about 350 a second, core 0 asleep 89% | 1 (core 1's wake) | 3.5× or more, near the 1 ms ceiling of §4.1 (0.82 s) or past it | 1000 `sos.time()` calls 2.84 s to 0.29 s, about 3,500 a second | Better |
| Console and SSH input waits up to 5 ms for the pass: about 3 ms of the idle echo | 1b (their wakes) | No figure given; the ceiling's 1 ms sleep gave 19.8 ms against 23.0 at 5 ms (§4.1) | Idle SSH echo median 17.9 ms; console 0.9 ms (main 2.2). At phase 3's pass 20.3 ms against main's 19.3 (§7) | Better than the ceiling |
| Typing during another session's batch job: echo median 55 ms against 30 ms idle | 1b (§3.5) | The echo median near the idle one; the batch job a few percent slower while someone types | 24.9 ms with the hasher in the lower slot, 24.6 in the higher; console echo during an SSH hash 3.9 ms (main 19.0). The hash 1–2% slower while someone types; during a 4 KB paste 2% in two runs, but 25% in a first one, not explained. Typing during `cp`: median 24 ms, but p90 286 ms, as a round is a card write | Met, with the 25% run and `cp`'s p90 open |
| Idle passes: about 190 a second | 3 (§3.7) | Tens a second with a 100 ms cap | 12 a second (main 191), each ended by a due time, none by the cap; 0.11 s of work in 10 s against 0.91 s | Met |
| Everything timed in the loop | 3 | Still on time: the LED, cron's minute, NTS, the health checks, the console's idle lock, sensors; power, if #39 has a meter | Cron's minute: an `every 1m` entry ran four times 60.000 s apart, about 10 ms past the minute. Over 14 minutes (§7): sensors' readings median 73 µs late (88, worst 0.9 ms), the health checks median 81 µs (190 runs), the LED's steps about 0.65 ms in 60-step averages (840 steps, after the pass's other polls), the idle lock 1 ms (at ms resolution). The larger delays were other work holding the loop, except one reading 0.9 ms late. NTS's timeouts and 24-hour sync weren't reached; power not checked | Met (NTS's timers and power not checked) |

What the expectations didn't foresee, all in phase 3 (§3.7, §7):

| Found | Measured | Outcome |
|---|---|---|
| Lua requests slower | 1000 `sos.time()` calls 0.357–0.367 s against main's 0.333–0.347 s (+5–8%): about 30 µs more work in each pass, spread over the polls' due reports | A cost, kept: idle work is down to an eighth |
| `cat` over SSH stalled waiting for a room wake that didn't come | 5.0 s once against 2.3 s | Fixed before review (pico-sshd wakes the room when it hands output on) |
| The review: HTTPS `fetch` and `http` held to their timeout after each certificate; the loop never sleeping when sshd can't start, or while a client that stopped reading has a background job's output to show | Not timed on the board | Fixed before merge (§3.7) |

### 4.1 The ceiling (2026-12-13)

What any wake design can gain is at most what a shorter fixed sleep gains. On dev-1, main
(9e8439c3, phase A in) with the sleep at 5 ms and at 1 ms, timed inside the jobs:

| Probe | 5 ms | 1 ms |
|---|---|---|
| 1000 Lua `sos.time()` calls (core 0 requests) | 2.84 s, 2.52 s asleep | 0.82 s |
| Echo over SSH, idle (p50) | 23.0 ms | 19.8 ms |
| `cat` of 645 KB over SSH | 6.1–7.4 s | 6.4–8.3 s |
| `cp` of 520 KB into `/var/tmp` | 12.15–12.19 s, one sleep | 12.18–12.20 s |
| Echo during a hash job in another session (p50) | 54.7 ms | 56.0 ms |
| Idle passes | 192 a second, 332 µs each | 770 a second, 315 µs each |

So waking on events pays for Lua requests, and a little for typing on an idle board. Transfers
and card work are as fast without it, and typing during a batch job needs phase 1b's give-way,
not a shorter sleep. A 1 ms fixed sleep would cost four times the idle passes, which is why the
sleep stays at 5 ms and wakes come from events.

## 5. What changes where

| File | Change |
|---|---|
| `src/ssh/sshd.c`, `src/ssh/detach.c`, `src/shell/shell_core.c` (phase A) | hurry when the budget ran out with room left, and when a later pipeline stage drained a ring |
| `src/core/loopwake.[ch]` (new, phase 1) | the wake bits, the due time, `loop_sleep()`, the counters; pure C apart from the barriers and `sev`, the clock and the wait given by `main.c`, host tested |
| `src/main.c` (phase 1) | `loop_pass_begin()` at the top of a pass; `loop_sleep()` instead of `sleep_ms(5)` |
| `src/shell/shell_core.c`, `shell.h` (phase 1) | `shell_hurry()` calls `loop_due_now()`; `shell_hurry_take()` removed, as the loop no longer takes a flag |
| `src/lua/lua_core1.c`, `src/script/script_host.c` (phase 1) | core 1's hand-overs wake the loop (§3.3); a background drain that leaves bytes calls `loop_due_now()` |
| `src/ssh/pico-sshd/server.c`, `src/main.c` (phase 1b) | `WAKE_SSH_IN` in `ssh_server_accept`, `ssh_server_recv`, `ssh_server_err`, with decision 5's gap; `WAKE_CONSOLE` from the console input callback |
| `src/ssh/pico-sshd/server.c`, `src/tls/tls.c`, `src/time/nts.c`, `src/net/resolve.c`, `src/net/ping.c`, `src/net/wifi.c` (phase 3) | the other wakes of §3.3 |
| `src/core/loopwake.[ch]`, `src/ssh/sshd.c` (phase 1b) | `loop_step_more()`; the typing state: shell slots with input waiting, and `WAKE_SSH_IN` or `WAKE_CONSOLE` during a step |
| `src/core/health.[ch]`, `health_board.c` (phase 1b) | the `load` check warns past `HEALTH_PASSES_WARN` passes a second |
| `src/ssh/pico-sshd/server.c` (phase 1b) | `wolfSSH_worker()` again while `rb_tcp_in` holds data, for shell sessions, within about 1 ms |
| Every job with a step budget (phase 1b): `src/files/*.c` (`STEP_US`), `src/net/fetch.c`, `src/net/http.c` (5 ms), `src/man/man.c` (`MAN_STEP_US`), `src/time/tzzone.c` (`TZZONE_STEP_US`), the health job (`src/shell/health_job.c`, `STEP_US`, and `health.c`'s budget), Lua's `sos.hashfile` (`src/script/script_hash.c`, run on core 0) | the loop condition becomes `loop_step_more()` |
| `src/shell/shell.h`, `shell_core.c`, `pipe.[ch]` (phase 2) | the four calls; the wait in `shell_job_t`; skipping in `poll_job()`, `poll_raw()` and `bg_poll()`; pipelines and scripts as §3.4 says; `shell_hurry()` removed |
| `src/core/loopwake.[ch]` (phase 2) | the pass counter and each class's last pass: `loop_pass_now()`, `loop_woken_since()` |
| `src/files/*.c`, `src/mail/mail_read.c`, phase A's callers (phase 2) | `shell_hurry()` renamed to `shell_job_ready()` |
| Job commands (phase 2) | `tail -f`, `watch`, the idle pager and `ping`'s pause wait for their time (`src/files/tail.c`, `src/edit/watch.c`, `src/edit/view.c`, `src/edit/fsterm.[ch]`, `src/net/ping.c`) |
| Job commands (phase 3) | the commands that stop when room runs out call `shell_job_room()` or `shell_job_wait_room()`; `fetch`, `http`, `ping` and `dmesg -w` wait for their wake (§3.7) |
| Every poll with a timer (phase 3) | reports it with `loop_due()`; work left ready calls `loop_due_now()` (§3.7) |
| `src/shell/shell.h`, `shell_core.c`, `sshd.c`, `detach.c` (phase 3) | `shell_io_t.room_wake`; `shell_job_room()`, `shell_job_due()`; a step that says nothing is due within 5 ms |
| `src/main.c`, `src/core/load.[ch]` (phase 3) | core 1's load on a timer of its own (`load_core1_add()`); the cap at 100 ms (`loopwake.h`) |
| `docs/development.md`, `src/README.md` | the loop's sleep as it now works |

## 6. Measurements

Every phase runs #1222's probes again on dev-1:

- echo latency over SSH, idle and during a hash job;
- `sha256sum`, `cat` and `cp` over SSH, and `cat` in a detached shell (job time, and the time
  asleep inside the job);
- `cat … | sha256sum`, a line of two commands;
- the background hash job alone, beside two `tail -f`, and with its output into `wc`;
- `load polls` on an idle board (passes per second, work per pass).

The time asleep is taken from the job's start to its end, not over the `load polls` window:
the window also holds the idle passes around the job, each with a 5 ms sleep (§1). Until
phase 1's counters, a test image that logs each SSH shell's busy span with the loop's sleeps in
it does this.

Phase 1 adds its counters (§3.2), the Lua request rate (a loop of `sos.time()` calls), and passes
per second during an SSH transfer and under a flood of packets from a client that hasn't logged
in.

## 7. Phases

- **A. Work ready inside the loop** (§3.1). No new module and no interrupt changes: hurry where
  the budget ran out with room left, and where a pipeline stage drained a ring. Board: the probes
  of §6, against today's sleep. Done when the line of two commands and the detached shell no
  longer sleep while their work is ready. (Before the board pass this said `sha256sum` over SSH
  and the piped background hash; inside the job, neither sleeps, §1.)
- **1. The sleep, with core 1's wake** (§3.2, §3.3), the cap still 5 ms and the counters in the
  test build. One mechanism: `shell_hurry()` goes through `loop_due_now()`. Core 1's hand-overs
  wake the loop: a request, its output, a prompt line, a script's end. The only source is core 1
  (§8, the remark under decision 8). Board: the probes of §6 and the Lua loop. Done when the Lua
  rate is near the 1 ms ceiling of §4.1 or past it, an idle board makes as many passes as today,
  and nothing else got slower. (`cp`'s sleep is explained: there is none, §4.1.)
- **1b. Batch steps give way to typing** (§3.5), after phase 1. It adds the `WAKE_SSH_IN` and
  `WAKE_CONSOLE` sources it uses during a step, with decision 5's gap for sessions that haven't
  logged in and `health`'s passes-per-second warning. Board: the echo probe during a hash job in
  another session, with A in the lower slot and in the higher; the hash job's time with and without
  typing; a paste of a few KB into a shell while a batch job runs; Ctrl-C on a batch job; typing
  during `cp`. Done when the echo median during a batch job is near the idle one, and the batch job
  loses only a few percent while someone types.
- **2. Waits for jobs** (§3.4): the four calls and the rename of `shell_hurry()`'s callers, then
  the conversions that wait for a time: `tail -f`, `watch`, the idle pager, `ping`'s pause.
  Board: the background probe with the +49% gone, a `tail -f | grep`, a script, a cron task, and
  Ctrl-C on a waiting job in the foreground and in the background. (Before the build this phase
  also converted the commands that wait for room and the network jobs; they moved to phase 3, §8.)
  Phase 2's board pass (2026-12-13, dev-1): the hash numbers in §4. Idle: 194 passes a second,
  400 µs a pass (main 193, 436 µs). `tail -f | grep` showed a matching line 78–503 ms after it was
  appended, as on main (its look every 0.5 s), and dropped the others; Ctrl-C gave the prompt back
  in 9–15 ms, in the foreground and after `fg`; `kill` ended the waiting ones. `watch -n 1` drew
  every second and left on `q`. The card had been reformatted, so the hash read a 640 KB file
  put in `/var/tmp` for the pass, not `/sys/man`. #1241's missing done notice came from the
  probe: its `run("")` drops what came before the line it sends, and the notice comes by itself at
  the prompt. Read that way, every notice showed, on main and with phase 2. A cron task wasn't
  run: adding one writes the cron table, outside `/var/tmp`.
- **3. A longer sleep.**
  - The rest of §3.3's wake sources: SSH output room, TLS, NTS, DNS, `ping`, the Wi-Fi scan and
    link, and `WAKE_LOOP`, with the spurious-wake cost measured.
  - With them, the conversions that wait for those wakes (moved from phase 2, §8): the commands
    that stop when room runs out call `shell_job_wait_room()`, which gets each channel's room
    class; the network jobs, `ping`'s reply and `dmesg -w` wait for their event.
  - Every deadline in §2.1 is reported with `loop_due()`.
  - Every place that is ready with no flag calls `loop_due_now()`.
  - `log_msg()` wakes the loop once the log ring is half full.
  - The polled hardware gets a short due time while it matters: card detect while a card is in,
    BOOTSEL during `rootsecret burn`, DTR while the console is logged in.
  - `load` samples core 1 on its own timer, not once a pass.
  - Then the cap goes up (decision 3).

  Board: idle passes per second; everything timed still on time (LED, cron's minute, NTS, the
  health checks, the console's idle lock, sensors); power, if #39 has a meter by then.

  Phase 3's board pass (2026-12-14, dev-1, against main 996fa5e7 and a8cd8a75): idle, the §4
  row. The background hash alone 1.119 s (main 1.110), beside two `tail -f` 1.140 s (1.144),
  beside the `tail -f` script 1.134 s (1.130). `cat` of 640 KB over SSH 2.22–2.71 s in six runs
  after the room fix of §3.7 (main 2.24–4.56 s in eight: Wi-Fi's spread). `tail -f | grep`
  showed a match 87–491 ms after the append (main 79–514); Ctrl-C on it 7 ms (main 40), on a
  foreground job 14 ms (10); `watch -n 1` drew five frames in five seconds; idle SSH echo median
  20.3 ms, p99 39.6 (main 19.3, 48.4). One thing got slower: 1000 `sos.time()` calls take
  0.357–0.367 s against 0.333–0.347 s on main (+5–8%). A request costs a pass, and a pass does
  about 30 µs more work, spread over the polls' new due reports (every section moved by 5–10 µs
  between two builds of the same code, so no one poll stands out); reading the wall clock once
  a minute instead of every pass in cron and the log files changed nothing measurable. These
  ran on the image before the fixes from PR #1251's review; none of those fixes was timed on the
  board. Cron's minute, after the merge (main 8aa982de, with the user's permission for a
  temporary entry): an entry `every 1m` ran four times, each start 60.000 s after the one
  before, the first about 10 ms past the minute by the host's clock; the entry was then deleted.
  The other timers, the same day (main 95ec82ab as a test image, with a local patch, not committed,
  that logged how late each fired against its due time; 14 minutes, read back from the card's
  `/sys/log`): sensors' readings 65–937 µs late, median 73 µs, in 88; the background health checks
  median 81 µs in 190; the LED's steps about 0.65 ms in 60-step averages (840 steps), as they come
  after the pass's other polls; the console's idle lock 1 ms after its 10 minutes, at the probe's ms
  resolution. A timer the loop didn't know about would come up to a cap (100 ms) late. The larger
  delays: checks due in the same pass run in turn, up to 8.5 ms; a health check 105 ms late behind
  `crypto-ssh`'s 96 ms known-answer run; one 353 ms late behind timesync's wait of up to 1 s for a
  second boundary before it writes the RTC (since November; timesync.c), and an LED step 220 ms late
  in the window that held two of those waits; one sensors reading 0.9 ms late, with nothing in the
  logs to explain it. Four NTS syncs asked for by hand took their four samples about 50 ms apart and
  logged the RTC written 4–5 ms past the second boundary; NTS's own timers, its timeouts (only on a
  failure) and its 24-hour sync, weren't reached. Not checked: power.

Each phase is a PR, reviewed by a different agent, with a board pass on dev-1.

## 8. Decisions (taken by the user, 2026-12-13)

1. **The cap in phases 1 and 2: 5 ms**, today's sleep, so nothing timed can be late. A longer
   cap waits for phase 3's audit.
2. **What ends an event wait: a wake of one of the classes the job names** (§3.4), so the packets
   of a transfer don't end every waiting job's wait. Not any wake on the board.
3. **The cap in phase 3: 100 ms**, far below the watchdog's 8 s.

   (Remark, 2026-12-24, the user's decision: 100 ms is final. The first decision was 100 ms, then
   1 s after a week of board use; that step is dropped. Every idle pass measured ended at a due
   time, none at the cap (§4), so a longer cap would save nothing there, and a lost wake costs at
   most 100 ms this way.)

4. **`shell_hurry()` is renamed at every caller** to `shell_job_ready()` in phase 2, and
   `shell_hurry()` and `shell_hurry_take()` are removed. Not kept as another name.

   (Remark, 2026-12-13, the user's decision before phase 2's build: phase 2 has the four calls,
   the rename and the conversions that wait for a time. The room and network conversions move
   to phase 3, with the wakes they wait for. Why: phase 2 stops stepping a waiting job every
   pass, and the wakes for room and the network come only in phase 3 (the remark under
   decision 8), so those jobs would have waited until their deadline, up to 1 s each time. The
   split under decision 8 was made with only the cap in view. A console room wait is 1 ms.)
5. **Passes driven by remote peers: a minimum gap of 1 ms between passes woken by sessions that
   haven't logged in**, plus a `health` warning past a number of passes per second. Not a gap for
   every wake, and not none.
6. **Order: phase A first**, since it addresses two of the three measured sleep causes with no
   interrupt work, and is measured against today's sleep. Then phases 1, 1b (decision 8), 2
   and 3.
   (Remark, 2026-12-13: phase A's board pass found that two of those three measured causes,
   `sha256sum` over SSH and the piped background hash, were the measuring window's idle passes,
   not sleeps in the jobs (§1). Phase A still addressed the budget and the ring, where `cat` in
   a detached shell and a line of two commands slept. The order stands; the reason changed.)
7. **The longest event wait without its own timeout: 1 s**, a job's worst case after a lost or
   unlisted wake. Not 250 ms, which would wake waiting jobs four times as often.
8. **Batch steps give way to typing as phase 1b, after phase 1** (§3.5). SFTP slots don't
   count as typing; a step always does at least one round; the job's own session counts.

   (Remark, 2026-12-13, the user's decision after the ceiling test of §4.1, changing how
   decisions 6 and 8 are carried out: the wake sources are split over three phases. Phase 1 has
   core 1's alone, the one with a measured gain, and routes `shell_hurry()` through
   `loop_due_now()`, so the loop has one mechanism. Phase 1b adds `WAKE_SSH_IN` and
   `WAKE_CONSOLE`, the bits it uses during a step, with decision 5's gap. Phase 3 adds the rest,
   when a longer cap makes them needed and a lost wake shows. Why: at a 5 ms cap the other
   sources gained about 3 ms of idle echo and nothing else (§4.1), while each is a change in an
   interrupt or lwIP callback whose mistakes a 5 ms cap would hide. The order A, 1, 1b, 2, 3
   stands.)

## 9. Risks

- **Lost wakeups.** A wake that the sleep misses would delay a job by up to the cap. The
  bits-then-`__dsb()`-then-`__sev()` order (§3.2) closes the gap between the check and the
  `__wfe()`. Latching each pass's bits into every waiting job (§3.4) closes the gap for jobs not
  stepped in that pass. The
  deadline on every event wait bounds what any missed or unlisted wake can cost. The module's
  logic is host tested; phase 1's board pass includes a long SSH transfer and a Lua request
  loop.
- **A ready flag that stays set without progress** (pico-sshd's `work_pending` while the reader is
  stuck, for example) would make the loop run without sleeping, at 100% of core 0. Each
  `loop_due_now()` is made only when the work moved in this pass. The counters record the
  longest run of passes without a sleep, and `health` warns past a limit.
- **Remote peers driving the loop** (§3.3): decision 5 and the passes-per-second warning.
- **Something timed runs late once the cap is longer.** Phase 3 starts with §2.1's audit. A poll
  that it misses runs at worst once per cap.
- **Callbacks in interrupt context.** Each gets one line that sets bits. None may call lwIP or the
  shell from there, as today.
- **A job converted wrongly.** One that waits for the wrong class, or a wait a pipeline or script
  doesn't pass on, is stepped at its deadline at the latest: at most 1 s late, never hung.
  Phase 2's board pass covers pipelines, scripts, cron and Ctrl-C on a waiting job.
- **Steps that give way too often** (§3.5): a flood of input into a shell makes every batch step
  stop after one round. The job still moves; phase 1b measures what it loses.

## 10. Reviews (2026-12-13)

### 10.1 First review

A different agent reviewed the first draft against the code and the SDK. Its findings, as folded
in:

- **Two of the three measured sleep causes are work ready inside the loop**, not outside events:
  the SSH budget and the pipeline ring. Hence phase A (§3.1) and decision 6.
- **Waits for room depend on where the output goes**, which the job can't tell. Hence
  `shell_job_wait_room()` (§3.4).
- **Reading the wake count when the step calls its wait could lose a wake** that arrived during
  the step. Hence every event wait has a deadline; the second review replaced reading the bits at
  the start of the step with latching them (§10.2).
- **The wait has to live in the job**, and the rules for pipelines, scripts, cron, input, cancel,
  background ticks and combined calls had to be stated (§3.4).
- **One count for the whole board would bring the turns back under traffic.** Hence wake classes
  (decision 2).
- **Barriers:** `__dsb()` before `__sev()`, and core 1 setting `pending` before its wake (§3.2).
- **USB input comes in an interrupt, not on a 1 ms timer.** The UART is a context too.
- **More wake sources:** TLS connected and errors, SSH errors, `ping`, the Wi-Fi scan, the Wi-Fi
  link. Together with the deadlines, these also cover connections that die and Wi-Fi that drops.
- **Remote peers can drive passes** (decision 5). Lua output wakes only on empty-to-not-empty or
  past half full.
- **A separate measuring phase isn't worth it**: its counters need phase 1's own sleep, so they
  are part of phase 1.

### 10.2 Second review

Another agent reviewed the whole note, with phase 1b, against the code and the SDK. Its findings,
as folded in:

- **One SSH bit can't mean "typing".** `ssh_server_sent` fires on every ACK, and
  `ssh_server_recv` on window adjusts, keepalives and chaff. Hence `WAKE_SSH_IN` and
  `WAKE_SSH_ROOM` (§3.3), and "typing waits" taken from the shells' input state, not from bits
  (§3.5).
- **`wolfSSH_worker()` handles one packet per pass**, so a keystroke behind another packet waits
  a pass more and the slot order comes back. Hence the extra calls within about 1 ms (§3.5), and
  the corrected account of `sshd_poll()`.
- **Most step loops test before the first round**, so a plain swap of the condition could do no
  round at all. Hence `rounds` in `shell_step_more()`.
- **Wakes could be lost for jobs not stepped in the pass** that took the bit (`bg_poll()`'s turn,
  `out_backlog`). Hence latching (§3.4), and the skip in `poll_raw()` too.
- **Ordering on the taking side:** an acquire on the take, and an atomic OR for setting bits from
  both cores (§3.2).
- **Lua's output edge can be missed** while core 0 drains. Hence `loop_due_now()` after a drain
  that leaves bytes (§3.3).
- **Phase 1b had no decision behind it.** Hence decision 8.
- **Numbers:** the hash job took about 14 ms a pass, not 20; a round of `cp` or `tar` is far
  longer than a hash's; `http.c`'s budget is 5 ms; more jobs have step budgets (§5).
- **Smaller:** `ctx_take`'s line, and `ping` as a peer-driven wake source.

Checked and found right: the SDK's sleep and alarm behaviour, the lost-wakeup argument of §3.2,
the console callbacks (USB and UART), the order of work in `sshd_poll()`, the code references of
§1, #1225's account, the watchdog, and the figures from #1222.
