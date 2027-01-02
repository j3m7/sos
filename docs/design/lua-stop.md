# Stopping a script stuck in one C call: design note (#483)

> **Since 2027-01-01** Lua and Python are out of the firmware: `src/lua`, `src/script` and `src/python` are gone
> ([#2204](https://github.com/j3m7/sos/issues/2204)). Lua is a program now ([apps/lua](../../apps/lua/README.md)). Where this note speaks of
> them it describes the time before; commit `4442babfd` is the last with that code.

Status (2026-12-01): final, decided by the Reviewer (the user left this one to them): build A
(§3A) with a copied, patched `lstrlib.c` (§5), built in PR #634 (the copy is now
`src/lua/lstrlib_sos.c`, on Lua 5.5 since #1144); #483 is closed; B was parked, and since
2026-12-24 a reset of core 1 is built on the Plus 2 W, as lua-arena.md §5.7 has it. Part of #415 (the Lua
security model); audit F005.

*Since card-jobs.md §3 (the core 1 runner):* `script_job.cancel` is the runner's stop flag
(`core1_stop_asked()`) and `lua_beat` its heartbeat (`core1_task`); the mechanism is unchanged.

## 1. The problem

A script stops cooperatively. Ctrl-C and `lua stop` set `script_job.cancel`. Core 1 notices it in
two places:

- the count hook, between VM instructions (`hook()` in `lua_core1.c`; set by a 50 ms tick since #1431);
- a few `sos.*` wait loops.

A C library call that doesn't return has no instruction boundary. The known case is a pattern
match that backtracks, all inside `lstrlib.c`:

```lua
("a"):rep(30):find(("a*"):rep(30) .. "b")   -- 30 items: under MAXCCALLS (40, #505), runs for ever
```

Nothing recovers core 1 after that:

- `lua_core1_start()` launches it once.
- `start_job()` refuses every new script while the job isn't idle.
- `health` says `core1 FAIL: core 1 ignored stop for N s`.

Lua is then gone until a reboot, `/var/lua/autorun.lua` included, and an `autorun.lua` with
such a pattern pins core 1 at every boot. Core 0, SSH, the network and mail keep running.

## 2. Which C calls can run long

Core 1 runs only Lua and its standard libraries; every `sos.*` call that does work runs on core 0
(`script_bridge.h` requests), which has its own limits and its own stop. Going through what a
script can reach on core 1:

| Call | Bounded by | Long? |
|---|---|---|
| `string.find/match/gmatch/gsub` | pattern backtracking: exponential in the pattern's items, up to 40 levels deep | **yes**: minutes to forever |
| `string.rep`, `table.concat`, `string.format`, `utf8.*`, `sos.json.*` | the 128 KB memory limit, linear work | no: well under a second |
| `table.sort` with a comparator, `gsub` with a function | they call Lua, so the hook runs | no (interruptible) |
| `load` (text only) | the source's length | no |

So today the matcher is the only unbounded C call. A future C library, or a bug in one of ours,
could add another.

## 3. Two fixes

### A. A stop check inside the matcher (recommended first: S/M)

`match()` in `lstrlib.c` counts its steps. Every 1024 steps it calls `sos_lua_match_tick(L)`
(`lua_core1.c`), which does what the hook does: one heartbeat for `health`'s `core1` check, and,
when `script_job.cancel` is set, `interrupt(L)`. That function raises "interrupted" and sets the
hook to fire on every instruction. The error unwinds out of the matcher by `longjmp`, which is
safe: `MatchState` lives on the C stack and holds nothing else.

- **The vendored file stays untouched.** `lib/lua` is a submodule, so the firmware and the
  host tests compile `src/lua/lstrlib_sos.c` in its place. That is a copy of `${LUA_ROOT}/lstrlib.c`
  with the tick added. CMake records the SHA-256 of the upstream file the copy was made from.
  At configure time it checks `${LUA_ROOT}/lstrlib.c` against that hash and fails on a mismatch
  (a Lua update), naming the file and giving the diff command to make the copy again. So a Lua
  update can't silently drop the check. `src/lua/patches/lstrlib-tick.patch` (about 10 lines)
  documents what differs. It is never applied by the build, so builds need no `patch` tool.
- **The counter** is a static in the patched file. Only core 1 runs Lua, so no atomics are needed.
- **Cost:** one decrement and compare per match step. Not measurable next to a step.
- **What it changes for people:**
  - Ctrl-C and `lua stop` end a stuck pattern within milliseconds.
  - The `core1` health check sees beats during a long match, so it stays PASS instead of the
    30 s "in one C call" WARN. The tick's beat is for that check only. It feeds nothing that
    core 0's watchdog reads: core 1's progress is no proof that core 0 is alive.
  - A long match that nobody stops runs on, as any long loop does.
- **Tests:**
  - A host test builds `lstrlib_sos.c` with a test tick that "cancels" after N calls, and checks
    that the 30-item pattern ends with "interrupted". It also runs a normal pattern taking more
    than 1024 steps with no cancel: the tick fires and changes nothing.
  - dev-1: the stuck pattern, `lua stop`, `health` PASS, then a second script runs and `mem`'s
    Lua line is back at idle.

This covers every unbounded call core 1 can reach today (§2). It does nothing for a future C
call that loops.

### B. Resetting core 1 (complete: L) — parked

Parked (the Reviewer, 2026-12-01): build B when a new unbounded C path appears, or when a second
board makes testing the reset safe. If it is built, `PICO_USE_MALLOC_MUTEX=0` is a global
allocator change. It gets its own PR, with heap tests, before the reset logic.

When a stop isn't honoured within `BGCHECK_CORE1_STOP_US` (10 s), core 0 resets core 1,
reclaims what the script held, and relaunches it. Nothing then depends on the stuck code
cooperating.

**B.1 The allocator: core 1 must never be inside it when reset.** Today two locks guard
malloc:

- the SDK's `malloc_mutex`, taken in pico_malloc's wrappers. It is `static` in the SDK, so SOS
  can't take or repair it.
- `heap_lock`, SOS's recursive mutex in `__malloc_lock`, which newlib takes for every allocation,
  including its own internal ones (dtoa's `_Balloc`).

A core reset inside either would leave it owned by a dead core, and core 0's next allocation
would hang the board.

- Build with `PICO_USE_MALLOC_MUTEX=0`, so `heap_lock` is the only lock. It already serialises
  every newlib allocation from both cores (`heap.c`'s comment), and it is ours to take.
- Core 0 takes `heap_lock` before the reset. That waits for any allocation core 1 is in the
  middle of, and core 1 can't start another. Core 1 is then reset outside the allocator, and
  the heap is consistent.
- Core 1 could be reset in the few cycles while it holds a hardware spin lock: inside
  `mutex_enter_blocking`, waiting for `heap_lock`. So after the reset, with core 0's interrupts
  off and core 0 inside no critical section, every hardware spin lock still locked belongs to
  the dead core. Core 0 releases those (`SPINLOCK_ST` says which).

**B.2 Reclaiming the script's memory.** `HEAP_LUA` blocks carry no header and sit in the same
arena as everything else, so nothing today can tell which blocks the dead `lua_State` held.

- `l_alloc` (the only allocator Lua uses) adds an 8-byte header to each block: the previous and
  next block, in a list of the script's live blocks.
- Linking and unlinking happen with `heap_lock` held. The list is then consistent whenever core
  0 holds that lock, which it does for the reset.
- After the reset, core 0 walks the list and frees every block. There's no `lua_close`: the
  state is in an unknown condition.
- **Cost:** 8 bytes per Lua allocation, counted in the script's 128 KB. Lua objects average
  roughly 40-60 bytes, so expect a 10-20 % smaller effective limit. To be measured with a typical
  script while building it. If too much, a per-script arena (one 128 KB block, its own allocator)
  frees everything at once without headers, at the price of 128 KB contiguous at each start and a
  second allocator in the image.
- Blocks that core 0 allocated for the job (`owner_code`, the request/output block) are freed by
  `finish()` as now.

**B.3 A half-done `sos.*` request.** A request is a mailbox (`script_req`) that core 0 serves from
its main loop. After the reset, core 0 runs the end-of-job path, `finish()`. That already drops
what a script can leave behind: the HTTP request, a scan, lookup or ping, a hash, the output ring.
It adds:

- clearing `script_req` (`pending`, `done`);
- a file write in progress: `LR_WRITE` is one request per chunk, so nothing stays open on core 0
  between requests. A half-written file is what a Ctrl-C between two writes leaves today.

**B.4 The relaunch.** `multicore_reset_core1()`, then `multicore_launch_core1_with_stack()` with
the same stack block, repainted. The SDK re-applies core 1's stack guard (MSPLIM). `core1_main`
calls `flash_safe_execute_core_init()` again, so flash writes go on pausing it. The reset never
runs while core 0 is inside a flash write: it runs from the main loop's Lua poll.

**B.5 When.** Only after a stop was asked for (Ctrl-C, `lua stop`, the owning shell gone) and
ignored for 10 s: the moment `health` turns FAIL today. A script that runs a long loop without a
stop is left alone. `lua stop` prints `core 1 didn't stop in 10 s: reset`, and the log records it
at warning.

**B.6 Risks.** It touches the allocator's lock discipline, which every subsystem depends on. A
mistake there turns "Lua is gone until a reboot" into heap corruption on core 0. It needs:

- host tests of the list and of the spin-lock rule (simulated);
- a dev-1 run with a reset during an allocation-heavy script (loop on `string.rep` while stopping);
- a run of `health heap-walk` after each reset.

### Recommendation (decided)

Build **A** now. It fixes every case that exists, it is small, and it is easy to review. **B** is
designed here and parked (above). It is about ten times A's size and risk.

## 4. Changes for A

| Where | What |
|---|---|
| `src/lua/lstrlib_sos.c` | `${LUA_ROOT}/lstrlib.c` with, in `match()`: `if (l_unlikely(--match_ticks == 0)) { match_ticks = 1024; sos_lua_match_tick(ms->L); }` and the static counter |
| `src/lua/patches/lstrlib-tick.patch` | the same difference as a patch, for review and for making the copy again; not applied by the build |
| `CMakeLists.txt`, `tests/CMakeLists.txt` | `lstrlib_sos.c` instead of `${LUA_ROOT}/lstrlib.c` in the Lua sources; at configure time, the upstream file's SHA-256 against the recorded one: on a mismatch, fail naming the file and the `diff` to re-derive the copy |
| `src/lua/lua_port.h` | `void sos_lua_match_tick(struct lua_State *L);` |
| `src/lua/lua_core1.c` | `sos_lua_match_tick()`: `lua_beat.beats++`; on `script_job.cancel`, `interrupt(L)` |
| `tests/test_lua_match.c` | the host test of §3A |
| `docs/lua.md` (Limits: Stopping) | a long pattern match is interrupted like a loop; what can still not be interrupted (none known; B is designed) |
| `docs/design/health.md` (§9.5 core1) | beats now come from the matcher too; the FAIL row's "needs a reboot" names B as the designed recovery |

## 5. Decisions (the Reviewer, 2026-12-01)

1. A now; B parked: build it when a new unbounded C path appears, or when a second board makes the
   reset testing safe. `PICO_USE_MALLOC_MUTEX=0` would come first, in its own PR with heap
   tests.
2. A copied, patched `src/lua/lstrlib_sos.c` with a configure-time SHA-256 check of the upstream
   file, not a patch applied at build time. It fails as loudly on a Lua update, needs no `patch`
   tool in CI containers or host builds, and the patch file stays as documentation.
3. Implementation notes: the tick's heartbeat counts for `health`'s `core1` check only, never as
   progress for core 0's watchdog. The host test also covers a normal pattern of more than 1024
   steps with no cancel, where the tick is inert.
