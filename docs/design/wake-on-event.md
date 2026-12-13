# Waking the main loop on events: design note (#1222)

Status (2026-12-13): **draft**, reviewed once by a different agent the same day, with its
findings folded in (§10). The user took the seven decisions in §8 the same day. The note
follows the measurements in #1222, made with `load polls` (PR #1219). §2.1 comes from a survey
of every poll in the loop, made on the same date.

Terms:

- **Pass:** one run of the loop in `src/main.c`, calling every poll once.
- **Step:** one call of a job's step function, `bool (*shell_job_fn)(shell_t *, void *, bool
  cancel)` (`src/shell/shell.h:138`).
- **Turn:** each shell steps one background job per pass, taking them in turn (`bg_poll()`).
- **Hurry:** `shell_hurry()` (#1079), a step's way of saying it has more work ready, so the loop
  skips its sleep.

## 1. The problem

Every pass ends with `sleep_ms(5)` unless a step hurried. #1222 measured what that costs on
dev-1. Reading the code behind each measurement:

- **Jobs that stop hurrying sleep the full 5 ms, even when their work is ready again at the next
  pass.** Busy jobs spent 20–33% of their time asleep. Three different causes:
  - **The SSH output budget.** A session may write 2 KB per pass (`SESSION_POLL_OUTPUT_BUDGET`,
    `src/ssh/sshd.c:55`), and `session_write_space()` reports only what is left of it
    (`sshd.c:213-221`). Once a pass has taken about 1 KB, `sha256sum`'s `room_for()` fails
    (`src/files/sums.c:127-130`), so it doesn't hurry (`sums.c:486-488`). The loop then sleeps
    5 ms, although the room comes back at the very next pass. No interrupt is involved.
  - **A pipeline's ring.** In `sha256sum … | wc`, the hash's room is the room in the ring to
    `wc` (`shell_core.c:1886-1890`). `chain_step()` steps `wc`, which empties that ring, only
    after the hash's step (`shell_core.c:1371-1384`). So the hash sees a full ring, doesn't
    hurry, and the pass ends asleep. No interrupt is involved here either.
  - **TCP room.** When the client is slow to acknowledge, the room comes back when lwIP's
    `sent` callback runs, which can be at any time in the 5 ms.
  - `cp` hurries on every step that has work (`src/files/files.c:1181,1184`), yet it spent 22%
    of its time asleep. That cause is still unknown; phase 1's counters (§3.2) are meant to find
    it.
- **Jobs that wait still take turns.** A `tail -f` that only waits is still a running background
  job, and takes its turn. A hash job beside two `tail -f` took **49% longer**.
- **Core 1 waits too.** A Lua request is answered at most once per pass. Core 1's `__sev()` wakes
  core 0's sleep without ending it, which caps requests at about 190 a second (from the code, not
  measured).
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

- console output that blocks the loop (151 ms passes);
- card and log writes that make long single passes;
- priority for interactive sessions over batch steps.

No scheduler order fixes those. They get their own notes. Waking on input also helps typing
little: it saves at most 5 ms per key, about 2.5 ms on average, against a median echo of 30 ms
that is mostly Wi-Fi.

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
| Core 1's request: `lua_req.pending = true; __sev();`, and its output ring | `src/lua/lua_core1.c:61-72,74-97` | Already signals; core 1 also sets the wake flag (§3.3). |
| `shell_hurry()`, 13 callers (12 in `src/files/`, one in `src/mail/mail_read.c`) | `src/shell/shell_core.c:1783-1792` | Becomes the "ready" answer of a step (§3.4). |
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
| `sshd_poll`, `ssh_server_service` | login grace 30 s or 5 s; drain 10 s; closing 2 s; detached shells 30 min; busy log 10 s |
| `lua_host_poll` | autorun 3 s then every 2 s; idle handle 2 s; core 1 parked after 30 s |
| `cron_poll` | the next wall-clock minute; table retry 10 s; task limit |
| `sdcard_poll` | card-detect debounce 50 ms; directory tables freed after 10 min |
| `logfile_poll` | flush 5 s after the first line; retries 5 s and 60 s; rotation (wall clock) |
| `fsops_poll` | 1 s, sooner when half full |
| LED | `next_blink`, 50–1950 ms |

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
- the fsops fill;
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
- Lua network requests answered "again next pass" (`lua/lua_host.c:751`).

**Polled hardware, no interrupt:** card detect (every pass), the BOOTSEL button in
`rootsecret burn`, the glitch detector (1 s), the Wi-Fi link status, USB DTR.

**One trap, fixed at the source (#1225).** `ssh_server_poll()` sets `work_pending` every 500 ms
for every open session, even an idle one (`pico-sshd/server.c:371-380`). It's left from upstream
pico-sshd, which did all of a session's work in that callback; 811cfde3 moved the work to the
loop and kept the poll as a retry. Events cover every case but one: `tcp_write()` failing for
want of lwIP heap while nothing of the session is unacknowledged, when no sent callback will
come. #1225 makes the poll mark only a session whose send is blocked, so an idle session wakes
nothing and a blocked send keeps its retry.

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

- **`sshd_poll()`:** a session that used up its budget in this pass while its output buffer
  still had room hurries. The room is there again at the next pass.
- **`chain_step()`:** when a later stage took bytes from a ring that an earlier stage found short
  of room in the same step, the job hurries. The earlier stage has room again.
- The same for detached shells, which drain 2 KB per pass with no connection behind them.

These are a few lines each, and they can be measured against today's `sleep_ms(5)` before
anything else changes. They're also the cases where a ready flag could stay set without progress
(§9), so each hurries only when the consumer actually took bytes in that pass.

### 3.2 The loop's sleep (phase 1)

A small module, `src/core/loopwake.[ch]`, holds two things: a **wake flag**, which any context on
either core may set, and the **earliest due time** the polls asked for in this pass.

```c
// Any context, either core: work has arrived for the loop, of the given classes (§3.4).
// Stores the bits, then __dsb(), then __sev().
void loop_wake(uint32_t classes);
// During a pass: this pass wants the next one to start no later than `at_us`.
void loop_due(uint64_t at_us);
// During a pass: the next pass should start at once (work is ready). shell_job_ready() calls it.
void loop_due_now(void);

// The main loop's side.
void loop_pass_begin(void);             // takes the wake bits for this pass, clears the due time
void loop_sleep(uint64_t now_us);       // sleeps until the due time, the cap, or a wake
```

At the end of a pass, `loop_sleep()` replaces `sleep_ms(5)`:

```c
uint64_t until = min(due_us, now_us + LOOP_SLEEP_MAX_US);
while (!wake_bits && time_us_64() < until)
    best_effort_wfe_or_timeout(from_us_since_boot(until));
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
- **Ordering.** The bits are `volatile` and updated atomically. `loop_wake()` stores, then
  `__dsb()`, then `__sev()`; a `__dmb()` doesn't order the `SEV`. On core 1, `request()` sets
  `lua_req.pending`, then `__dmb()`, then calls `loop_wake()`. In the other order, core 0 could
  wake, take the bits and run `lua_host_poll()` before `pending` is visible, then sleep.
- **Interrupts that bring no work go back to waiting.** CYW43 interrupts, USB traffic for other
  endpoints and alarms wake the `__wfe()`, find no bits and wait again. They don't start a
  342 µs pass (the idle pass cost measured in #1222). The cost of each such wake is a few
  microseconds; phase 1's counters measure it.
- **The cap.** `LOOP_SLEEP_MAX_US` starts at 5 ms, the sleep of today, so no pass ever starts
  later than it does now and nothing timed can be late (decision 1). A longer cap is phase 3.
- **If the alarm pool is full,** `best_effort_wfe_or_timeout()` busy-waits (SDK `time.c:561-564`),
  the same fallback `sleep_ms()` has.
- **Counters (test builds, in `load polls`):** `__wfe()` returns, wakes by class, passes started
  by a wake, a due time, a hurry or the cap, and the longest run of passes without a sleep. These
  replace a separate measuring phase: the first board run of phase 1 shows the spurious-wake
  cost, and the pass rate under traffic, before anything depends on them.

### 3.3 The wake sources

Each source sets its class bits, and nothing else, in the callback it already has:

| Source | Callback or place | Context | Class |
|---|---|---|---|
| Console input (USB and UART) | a new `stdio_set_chars_available_callback()` handler | USB stdio worker interrupt; UART RX interrupt | `WAKE_CONSOLE` |
| SSH: connection accepted, data in, output room freed, connection lost | `ssh_server_accept`, `ssh_server_recv`, `ssh_server_sent`, `ssh_server_err`, and `ssh_server_poll` only for a blocked send (#1225, §2.1) | lwIP (CYW43 background interrupt) | `WAKE_SSH(slot)` |
| TLS: connected, data in, connection lost | `tcp_connected_cb`, `tcp_recv_cb`, `tcp_err_cb` | lwIP | `WAKE_NET` |
| NTS answer, DNS answer, `ping` reply, Wi-Fi scan result | `q_udp_recv`, the resolver's callbacks, `ping`'s `recv_cb`, `scan_result` | lwIP, CYW43 driver | `WAKE_NET` |
| Wi-Fi link lost or back | `wifi_poll()`, when the polled link status changes | the loop | `WAKE_NET` |
| A Lua request; Lua's output ring going from empty to not empty, or past half full | `request()` and `sos_lua_write()` in `lua_core1.c`, beside their `__sev()` | core 1 | `WAKE_CORE1` |
| Room or data that appears through the loop's own work: a detached shell's ring drained, background output shown, a chat post, a job ended | where it happens | the loop | `WAKE_LOOP` |

- **Wakes merge.** Wakes that arrive during a pass set bits that the next pass takes all at once.
  So a stream of packets makes at most one pass per pass time, not one pass per packet.
- **Remote peers can still drive the loop.** `ssh_server_recv` also runs for connections that
  haven't logged in. A stream of small packets from such a client could keep core 0 near 100%,
  running passes whose polls mostly have nothing to do. Decision 5 sets a minimum gap for wakes
  from sessions that haven't logged in, and `health` warns past a number of passes per second.
- **Core 1 sets its own bits; the sleep doesn't look at `lua_req.pending`.** A request that
  core 0 keeps open across passes (a Lua HTTP read waiting for the network) would otherwise stop
  the loop from ever sleeping. Its answer is woken by the TLS callback instead. Output wakes only
  when the ring goes from empty to not empty, or past half full, so a `print` loop doesn't drive
  passes back to back.
- **Work found ready during a pass calls `loop_due_now()`**, like a hurrying job. That covers
  §3.1 and the other places §2.1 lists as ready with no flag: the TLS handshake between
  certificates, leftover typed input, pico-sshd's own `work_pending`, and Lua requests answered
  "again next pass". Each place calls it only when it made progress in this pass (§9). In phase 1
  this is a throughput gain, since work sized per pass gets more passes; from phase 3 on it is
  required.
- **TLS output room has no callback** (`tls.c` sets no `tcp_sent`). Until one is added, a TLS job
  that waits for room waits for a time (§3.4).

### 3.4 Jobs: saying what a step waits for (phase 2)

The step's signature stays, so every job command keeps working. The 13 callers of
`shell_hurry()`, and phase A's new ones, are renamed to `shell_job_ready()` (decision 4). A step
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
  - to an SSH session: wait for `WAKE_SSH(slot)` (output room freed);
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
  foreground and the background (`bg_enter`, `bg_leave`, `ctx_take`, `shell_core.c:2087-2100`).
  It is cleared at the start of every step and by `shell_run_job()`.
- **Several calls in one step combine.** "Ready" beats everything. Times: the earliest wins. An
  event wait with a time means either one.
- **The wake bits a job compares against are read when its step starts,** not when it calls
  `shell_job_wait_event()`. A wake that arrives during the step, after the job looked for its
  data, then still ends the wait.
- **Input ends any wait.** The skip is made inside `poll_job()`, after its input read
  (`shell_core.c:4144-4170`): Ctrl-C, Ctrl-Z and every key for a raw-mode job end the wait,
  including the resize that `shell_raw_key()` delivers.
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

**Wake classes, not one count (decision 2).** A waiting job names the classes it waits for. Each
class has a bit: console, each SSH slot, network, core 1, the loop's own. A job's wait ends only
when one of its bits arrives. With a single count for the whole board, every packet of an SSH
transfer would end every waiting job's wait, and the turns of §1 would be back during any
transfer.

### 3.5 What doesn't change

- **The watchdog** is still fed once a pass. A longer cap (phase 3) must stay far below its 8 s.
- **`load` counts the time in `loop_sleep()` as idle**, as it counts `sleep_ms()` today.
  `load polls` keeps measuring the time between passes.
- **Interrupt handlers still only buffer data and set flags.** Each new line sets one more.

## 4. Expected gains

From #1222's numbers and the causes in §1, before any measurement of the change:

| Measured cost | Phase that addresses it |
|---|---|
| `sha256sum` over SSH asleep 23% of its time: the 2 KB budget | Phase A (§3.1) |
| Background `sha256sum \| wc` asleep 30%: the pipeline's ring | Phase A |
| A slow client's TCP room | Phase 1 (the `sent` wake) |
| `cp` asleep 22%: cause not known | Found by phase 1's counters, then fixed where it is |
| A background job waiting for a time takes turns: +49% | Phase 2 |
| Lua requests capped at about 190 a second | Phase 1: limited by the pass time, not the sleep |
| Input waits up to 5 ms for the pass (small next to Wi-Fi) | Phase 1 |
| Idle passes: about 190 a second | Phase 3: tens a second with a 100 ms cap |

## 5. What changes where

| File | Change |
|---|---|
| `src/ssh/sshd.c`, `src/ssh/detach.c`, `src/shell/shell_core.c` (phase A) | hurry when the budget ran out with room left, and when a later pipeline stage drained a ring |
| `src/core/loopwake.[ch]` (new, phase 1) | the wake bits, the due time, `loop_sleep()`, the counters; pure C apart from `__wfe` and the clock, host tested |
| `src/main.c` | `loop_pass_begin()` at the top of a pass; `loop_sleep()` instead of `sleep_ms(5)`; the console input callback |
| `src/ssh/pico-sshd/server.c`, `src/tls/tls.c`, `src/time/nts.c`, `src/net/resolve.c`, `src/net/ping.c`, `src/net/wifi.c`, `src/lua/lua_core1.c` | `loop_wake()` in the callbacks and hand-overs of §3.3 |
| `src/shell/shell.h`, `shell_core.c`, `script.c` (phase 2) | the four calls; the wait in `shell_job_t`; skipping in `poll_job()` and `bg_poll()`; pipelines and scripts as §3.4 says; `shell_hurry()` and `shell_hurry_take()` removed |
| `src/files/*.c`, `src/mail/mail_read.c`, phase A's callers (phase 2) | `shell_hurry()` renamed to `shell_job_ready()` |
| Job commands (phase 2) | `tail -f` and `watch` wait for their time; the commands that stop when room runs out call `shell_job_wait_room()`; network jobs wait for `WAKE_NET` with their own timeout |
| `docs/development.md`, `src/README.md` | the loop's sleep as it now works |

## 6. Measurements

Every phase runs #1222's probes again on dev-1:

- echo latency over SSH, idle and during a hash job;
- `sha256sum` and `cp` over SSH (job time, and the time asleep between passes);
- the background hash job alone, beside two `tail -f`, and with its output into `wc`;
- `load polls` on an idle board (passes per second, work per pass).

Phase 1 adds its counters (§3.2), the Lua request rate (a loop of `sos.time()` calls), and passes
per second during an SSH transfer and under a flood of packets from a client that hasn't logged
in.

## 7. Phases

- **A. Work ready inside the loop** (§3.1). No new module and no interrupt changes: hurry where
  the budget ran out with room left, and where a pipeline stage drained a ring. Board: the probes
  of §6, against today's sleep. Done when `sha256sum` over SSH and the piped background hash spend
  little time asleep.
- **1. The sleep and its wake sources** (§3.2, §3.3), with the cap still 5 ms and the counters in
  the test build. #1225 lands first, so `ssh_server_poll` can be a wake source. Board: the probes
  of §6. Done when the spurious-wake cost and the pass rate under traffic are known and
  acceptable, the Lua rate is no longer capped near 190 a second, an idle board makes as many
  passes as today, and `cp`'s sleep is explained.
- **2. Waits for jobs** (§3.4): the four calls and the rename of `shell_hurry()`'s callers, then
  the conversions: `tail -f`, `watch`, the commands that wait for room, the network jobs.
  Board: the background probe with the +49% gone, a `tail -f | grep`, a script, a cron task, and
  Ctrl-C on a waiting job in the foreground and in the background.
- **3. A longer sleep.**
  - Every deadline in §2.1 is reported with `loop_due()`.
  - Every place that is ready with no flag calls `loop_due_now()`.
  - `log_msg()` wakes the loop once the log ring is half full.
  - The polled hardware gets a short due time while it matters: card detect while a card is in,
    BOOTSEL during `rootsecret burn`, DTR while the console is logged in.
  - `load` samples core 1 on its own timer, not once a pass.
  - Then the cap goes up (decision 3).

  Board: idle passes per second; everything timed still on time (LED, cron's minute, NTS, the
  health checks, the console's idle lock, sensors); power, if #39 has a meter by then.

Each phase is a PR, reviewed by a different agent, with a board pass on dev-1.

## 8. Decisions (taken by the user, 2026-12-13)

1. **The cap in phases 1 and 2: 5 ms**, today's sleep, so nothing timed can be late. A longer
   cap waits for phase 3's audit.
2. **What ends an event wait: a wake of one of the classes the job names** (§3.4), so the packets
   of a transfer don't end every waiting job's wait. Not any wake on the board.
3. **The cap in phase 3: 100 ms first, then 1 s** after a week of board use. Either is far below
   the watchdog's 8 s.
4. **`shell_hurry()` is renamed at every caller** to `shell_job_ready()` in phase 2, and
   `shell_hurry()` and `shell_hurry_take()` are removed. Not kept as another name.
5. **Passes driven by remote peers: a minimum gap of 1 ms between passes woken by sessions that
   haven't logged in**, plus a `health` warning past a number of passes per second. Not a gap for
   every wake, and not none.
6. **Order: phase A first**, since it addresses two of the three measured sleep causes with no
   interrupt work, and is measured against today's sleep. Then phases 1, 2 and 3.
7. **The longest event wait without its own timeout: 1 s**, a job's worst case after a lost or
   unlisted wake. Not 250 ms, which would wake waiting jobs four times as often.

## 9. Risks

- **Lost wakeups.** A wake that the sleep misses would delay a job by up to the cap. The
  bits-then-`__dsb()`-then-`__sev()` order (§3.2) closes the gap between the check and the
  `__wfe()`. Reading a job's wake bits at the start of its step closes the gap inside a step. The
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

## 10. Review (2026-12-13)

A different agent reviewed the first draft against the code and the SDK. Its findings, as folded
in:

- **Two of the three measured sleep causes are work ready inside the loop**, not outside events:
  the SSH budget and the pipeline ring. Hence phase A (§3.1) and decision 6.
- **Waits for room depend on where the output goes**, which the job can't tell. Hence
  `shell_job_wait_room()` (§3.4).
- **Reading the wake count when the step calls its wait could lose a wake** that arrived during
  the step. Hence the bits are read at the start of the step, and every event wait has a
  deadline.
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
