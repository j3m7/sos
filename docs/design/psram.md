# PSRAM on the Pico Plus 2 W: design note

Status (2026-12-06): draft for review. Nothing is built. This is phase 4 of the Plus 2 W port
(docs/design/board-plus2w.md §7, §9), which promised a design of its own. The user's answers to §10's
questions are in §10.1.

Goal: use the Plus 2 W's 8 MB of PSRAM for the large, long-held buffers that crowd the 378 KB
SRAM heap today, so that SSH logins, TLS connections and `mail sync` stop being refused while
a big job runs, and so that limits that exist only because SRAM is small (a script's 128 KB, the
directory tables' 32 KB) can rise. The approach is to measure first (DMA into PSRAM, the real cost
of a flash write, the speed), then add a second allocator behind the existing heap API, then
move callers over one group at a time, each with a board test.

Non-goals: running code from PSRAM; putting stacks, network buffers or secrets in it; any change
for the Pico 2 W, whose image must stay the same in behaviour.

## 1. The heap today

In short (code: `src/core/heap.c`, `heaptag.c`, `cryptoheap.c`, `heapwalk.c`; figures:
docs/system.md, "What runs together in the heap"):

- **One heap.** All of main RAM above the static data is newlib's malloc (Doug Lea's 2.6.4),
  grown with `sbrk`: about 378 KB in a release build. Core 0's 8 KB stack is the two scratch
  banks (`config/ld/`, #787); core 1 gets a 32 KB stack from the heap while Lua runs.
- **Locking.** The SDK's `pico_malloc` wraps malloc in a mutex; `heap.c` makes newlib's
  `__malloc_lock` a recursive mutex too, so `mallinfo()` is safe from either core. Nothing
  allocates in an interrupt handler.
- **Tags.** Almost every allocation goes through `heap_alloc(tag, n)` and its family
  (`core/heaptag.h`): 14 tags, each with bytes held and a peak, counted with
  `malloc_usable_size`. wolfSSL, wolfCrypt and wolfSSH come in through `cryptoheap.c` under
  `HEAP_NET`.
- **Admission, not failure halfway.** Buffers a shell keeps open-ended leave `HEAP_RESERVE`
  (64 KB, plus 64 KB per TLS connection still opening) free (#541, #763). TLS connections are
  admitted on free total and on the largest free block (`tls_admit.h`, #687), which
  `heap_largest_free()` reads from newlib's bins. Lua starts and grows only above the reserve
  (`lua_mem.h`, #710, #914). The directory tables (`HEAP_DIRTABLE`) are a cache freed under
  pressure (#1008, #1088).

What crowds it, measured on dev-1: each SSH session about 47 KB idle; a big `tar x` with three
sessions open holds 230-259 KB, and then TLS requests, Lua `sos.http` and `mail sync` are
refused (#687, #707). Memory, and the largest free block, are the limit on what runs together.

## 2. The hardware

- **The chip:** an APS6404L, 8 MB, on the QMI's second chip select (CS1, GPIO47, a 100k pull-up
  keeps it deselected while nothing drives it). It appears at `0x11000000`-`0x117fffff`
  (cached) and `0x15000000`-`0x157fffff` (uncached), datasheet §4.4.1.
- **The XIP cache** (datasheet §4.4.1): 16 KB, two-way set-associative, 8-byte lines, random
  eviction, write-back. It is **one cache for the flash and the PSRAM**, so PSRAM traffic evicts
  code fetched from flash and the other way round, on both cores. It sits in the XIP block, in
  front of the QMI, and every master reaching XIP goes through it: "software does not have to
  consider cache coherence unless performing flash programming operations". DMA through the
  cached window is coherent with the processors.
- **Speed.** The SDK picks a clock divisor so the PSRAM's clock stays at or under 133 MHz
  (`PICO_DEFAULT_PSRAM_MAX_FREQ`), and never divisor 1 above 100 MHz (`psram.c:195-206`): at
  SOS's 150 MHz system clock that is divisor 2, a 75 MHz quad-SPI clock. A cache hit is one cycle;
  a miss is a serial transfer, tens of times slower than SRAM. How much slower, sequential and
  random, is measured in §8 (M1), not assumed.
- **Writes** to the window must be enabled (`XIP_CTRL.WRITABLE_M1`); the SDK's setup does it.
- **Setup.** `hardware_psram` registers `runtime_init_setup_psram()` as a runtime initialiser
  (`psram.c:446-447`). With `PICO_PSRAM_SIZE_BYTES` and `PICO_PSRAM_CS_PIN` from the board
  header it configures CS1 without checking the chip is there; `PICO_AUTO_DETECT_PSRAM_SIZE`
  detects the size first (`psram.h`). SOS links `hardware_psram` only for the `plus2` family
  (`cmake/board.cmake`) and sets `PICO_AUTO_DETECT_PSRAM_SIZE=1`: a board whose PSRAM doesn't
  answer then has a pool of 0 bytes, and every `HEAP_BULK` allocation goes to SRAM (§4.3) with
  a boot log line, instead of faulting on its first access.

## 3. Constraints

### 3.1 Flash writes

Every flash erase or program in SOS goes through `flashop_run()` (`core/flashop.c`), which wraps
the SDK's `flash_safe_execute()`: core 1 is stopped in a RAM loop with its interrupts off, core 0
runs the flash routine from RAM with interrupts off, and the QMI is in direct mode. For that time
no code runs that could reach PSRAM, but **a DMA access to XIP returns a bus fault** (datasheet
§5.4.8.10). A page program takes about 1 ms; a sector erase tens of milliseconds, up to about
400 ms in the worst case (`time/timesync.c:254-257`). `uptime` shows the count, the last and the
longest.

Around each operation SDK 2.3.1 calls `xip_cache_clean_all()` first, which writes every dirty
line back (PSRAM data survives), saves and restores CS1's QMI setup
(`flash_rp2350_save_qmi_cs1()`, `hardware_flash/flash.c:115-176`), and invalidates the whole
cache after. Two costs follow, both measured in §8 (M3):

- **The interrupts-off window grows** by the time to clean the cache: up to 16 KB of dirty PSRAM
  lines written out while nothing else runs.
- **The cache comes back empty**: code and PSRAM data both miss for a while after each write.

Who writes, and when:

| Store | Written when | How often |
|---|---|---|
| History sector (`core/history_board.c`) | each boot; each time sync that sets the clock (an RTC record and its confirmation); the NTS time floor | a page or two per sync (about 1 ms); a sector erase every 240 records (up to about 400 ms); the floor at most once a day |
| Configuration, A/B slots (`core/settings.c`) | `setup`, `wifi`, `key`, `hostname`, `timectl`, `temp cal`, `passwd`, `config reset`; trusted certificates added or removed; cron on/off; an encrypted card's first use | when someone changes something: an erase and the record |
| Wrong console passwords (`core/failflash.c`) | each wrong password at the console, and the clear after a right one | a page each; an erase when the sector fills |
| SSH host key (`core/keysector.c`) | made at setup; a copy repaired at boot | rare |
| Root secret (`core/rootflash.c`) | first boot | once |
| JEDEC read (`core/health_board.c:179`) | the `flash` health check | not a write, the same wrapper |

The only writes that come without anyone acting are the time syncs and the boot record, so a
long PSRAM job meets the history sector's writes and, now and then, its erase.

Already true and kept: `flashop.c` refuses a `flash_range_program()` source outside SRAM
(#421), so a record built in PSRAM is refused, not a lockup. Records are secret anyway (§3.3).

### 3.2 DMA

- **The SD card.** The SPI driver (`sd_driver/SPI/my_spi.c:111-150`) points the RX and TX DMA
  channels straight at the caller's buffer, and FatFs passes the user's buffer down for whole
  sectors (`f_read`/`f_write` direct transfers; `FF_FS_TINY 0` gives every `FIL` its own sector
  buffer, also a DMA target). So **any buffer handed to a file read or write, and any `FIL`, is
  a DMA target**: most `HEAP_FILES` jobs embed a `FIL` or their copy buffer. Multi-block reads
  overlap the DMA of one block with the processor's CRC check of the last
  (`sd_card_spi.c:858-876`).
- **Ordering.** SD transfers start and complete inside main-loop calls on core 0; flash writes
  are main loop only (`flashop.h`). They cannot overlap, so the bus fault of §3.1 can't happen
  from the card. A future DMA that runs across main-loop passes (an audio stream, a display)
  would have to be checked against this.
- **The open question is pacing.** The SPI's RX DMA is paced by the SPI's DREQ and writes one
  byte at a time. A byte written to a PSRAM line that isn't cached is a write miss: the cache
  fills the line (a serial read) and may first write back a dirty line it evicts. At 25 MHz the
  card delivers a byte every 320 ns and the SPI's receive FIFO holds 8: a stall of about 2.5 µs
  overruns it. Whether misses stall that long, under load from the other core, is not known.
  §8 (M2) measures it; until then **no DMA target goes in PSRAM**.
- **Wi-Fi and USB.** The CYW43 driver's PIO/DMA transfers use its own state and lwIP's static
  pools; USB uses its own dual-port RAM and TinyUSB's static buffers. None of it is heap and none
  of it moves. Rule: nothing handed to the Wi-Fi driver or lwIP is `HEAP_BULK`.

### 3.3 Secrets

PSRAM is a separate chip on the board: it can be probed, and nothing in it is sealed or cleared
on reset. SRAM isn't safe from an attacker with the board either, but it is inside the RP2350's
package and under its glitch detector and debug lock (docs/security/). So:

- **Never in PSRAM:** wolfSSL, wolfCrypt and wolfSSH state (keys, session keys, handshake
  secrets: everything `cryptoheap.c` allocates), keys made or loaded by SOS, passwords, mail
  account credentials, NTS cookies and keys, the configuration and its sealing buffers, the
  root secret and anything derived from it.
- **Plaintext from encrypted cards is accepted in PSRAM** (user, 2026-12-06, §10.1): files read
  from an encrypted card are plaintext once read, and file, editor, mail and tar buffers in PSRAM
  put it on an external chip. The RP2350 can't encrypt PSRAM: its only encryption is encrypted
  boot, which decrypts an image into SRAM (datasheet §10.1.2); there is no AES hardware for
  encrypting it in software at speed.
- Freed PSRAM blocks keep their contents, as SRAM's do today.

### 3.4 Speed

- **Shared cache.** A core streaming PSRAM evicts the other core's code. The worst case is Lua on
  core 1 with its state in PSRAM while core 0 serves SSH and TLS from flash. Measured in M4.
- **Access pattern matters more than size.** Streams (a pipe ring, a zlib window copied
  forward, a file buffer) fill whole cache lines; pointer chasing (Lua's garbage collector,
  hash chains) misses on nearly every step.
- **Interrupt handlers** keep their data in SRAM for latency, not for flash writes: a miss in a
  handler adds microseconds.

## 4. The API

### 4.1 Access classes

The caller says how memory is used; a per-board policy says where it goes; the tag stays the
accounting.

```c
typedef enum {
    HEAP_FAST,      // SRAM. Everything today; what heap_alloc() and its family mean.
    HEAP_BULK,      // large and streamed or cold: PSRAM when the board has it (and room),
                    // else SRAM
    HEAP_INTERNAL,  // never PSRAM, whatever the board or a later policy says: secrets, DMA
                    // targets, data an interrupt handler reads
} heap_class_t;

void *heap_alloc_in(heap_tag_t tag, heap_class_t cls, size_t n);
void *heap_zalloc_in(heap_tag_t tag, heap_class_t cls, size_t n);
void *heap_alloc_reserved_in(heap_tag_t tag, heap_class_t cls, size_t n);
void *heap_alloc_or_reclaim_in(heap_tag_t tag, heap_class_t cls, size_t n);
```

- **The existing functions don't change.** `heap_alloc(tag, n)` is
  `heap_alloc_in(tag, HEAP_FAST, n)`, and so on. Nothing moves until a call site says
  `HEAP_BULK`: the migration is a series of small changes, each one reviewable and measured.
- **`HEAP_FAST` and `HEAP_INTERNAL` both mean SRAM today.** They differ in intent: a later
  policy may move `HEAP_FAST` (e.g. on a board with more SRAM, or if PSRAM turns out fast
  enough for some of it), never `HEAP_INTERNAL`. Marking secrets and DMA targets as such now
  keeps that later step safe.
- **Policy, per board** (`heap.c`): on the `pico2` family every class is SRAM. On `plus2`,
  `HEAP_BULK` is PSRAM with SRAM as the fallback (§4.3).
- **A tag can rule a class out.** `HEAP_NET` refuses `HEAP_BULK` except for the uses listed in
  §5 that hold only public data (certificates), which use a separate tag (§4.5). A refused
  combination is a programming error: it asserts in test builds and falls back to SRAM in
  release builds.

### 4.2 Release and resize

- **`heap_release(tag, p)` and `heap_realloc(tag, p, n)` take no class.** The pools are at
  different addresses (`0x11...` and `0x20...`), so the address says which pool a block is in,
  and which `usable_size` counts it.
- **A block stays in its pool.** `heap_realloc` grows it in place or moves it within the same
  pool. A PSRAM block that can't grow fails (NULL, the old block kept), as a SRAM one does today;
  it doesn't move to SRAM. `realloc(NULL, n)` needs a class: `heap_realloc_in(tag, cls, NULL, n)`
  for the allocators that start from NULL (Lua's).
- **The `_reserved` and `_or_reclaim` resizes** (`heap_realloc_reserved`,
  `heap_realloc_or_reclaim`) keep their rules for SRAM blocks and check the PSRAM pool's room
  for PSRAM blocks (§4.3).

### 4.3 Room, reserve and pressure

- **The 64 KB reserve protects SRAM** for SSH and TLS, which never move. A `HEAP_BULK`
  allocation placed in PSRAM doesn't count against it; that is most of the gain.
- **PSRAM has no reserve of its own** (user, 2026-12-06): nothing that must always get memory
  lives there. Each program's limit (§5, §7's tunable limits) keeps one user from taking the
  pool, and a request that falls back to SRAM keeps SRAM's reserve, so a full pool is at worst
  today's behaviour. One is added only if the measurements show a need.
- **Fallback:** a `HEAP_BULK` request the PSRAM pool can't meet goes to SRAM under the rules of
  the function called (`_reserved` keeps the 64 KB reserve, plain doesn't), and counts a
  fallback in `mem`. On the `pico2` family that is every `HEAP_BULK` request, which is why the
  Pico 2 W behaves exactly as now.
- **Pressure is per pool.** A refusal in SRAM tells the SRAM directory tables to give memory back,
  not PSRAM ones (freeing PSRAM doesn't help SRAM). `heap_pressure()` and `heap_reclaim()` gain a
  pool; their current callers mean SRAM.
- **Admission checks name the pool they guard.** TLS (`tls_admit`) looks at SRAM only, as the
  64 KB reserve that SSH logins count on does; Lua's start check looks at SRAM for its stack and bridge block and at the
  pool its state goes to (§6); `mail sync`'s check splits the same way.

### 4.4 Figures

- `heap_free()`, `heap_largest_free()` and `heap_info()` stay SRAM's (their callers all mean
  SRAM). New: `heap_pool_free(HEAP_POOL_PSRAM)`, `heap_pool_largest_free(...)`,
  `heap_pool_info(...)`.
- Tags count per pool: `heap_tag_used(tag)` stays the total, `heap_tag_used_in(tag, pool)` the
  part. `mem` shows two columns on a board with PSRAM, and the fallback count; Lua's `sos.mem()`
  gains the PSRAM figures.
- The `heap-sum` health check and `health heap-walk` stay newlib's; the PSRAM pool gets its own
  consistency walk (the allocator's, §4.6) in `health heap-walk` and its own `heap-sum` line.

### 4.5 Tags

Tags keep naming what memory is for. Two split, because their memory is of two kinds:

- **`HEAP_NET` → `HEAP_NET` and `HEAP_CERTS`.** Certificate bundles, stored DER certificates
  and the `cert add` job (30 KB) hold public data and can be bulk; the rest of `HEAP_NET` is
  wolfSSL's and stays internal.
- **`HEAP_SHELL`**: the console's password shell (internal) and the SSH shells' structures and
  detached-output rings (fast or bulk) share it. The ring moves (§5); the split is decided when it
  does.

### 4.6 The PSRAM allocator

newlib's malloc has one arena grown by `sbrk`; it can't manage a second region. The PSRAM pool
needs its own allocator, chosen for:

- a fixed region given at boot (8 MB, or what was detected);
- `usable_size(p)`, for the tag counters;
- the largest free block, cheaply, for admission checks (§4.3);
- bounded time per call (core 1's Lua allocates from it; a long walk under its lock stalls
  core 0's allocations);
- low fragmentation with blocks from 32 bytes to megabytes;
- host-testable and fuzzable (it runs over a buffer in the host tests, as `heapwalk.c` does);
- a GPL-3.0-compatible licence, small, no data compiled in.

Candidates:

| Allocator | Licence | For | Against |
|---|---|---|---|
| TLSF (Matthew Conte's) | BSD-3 | O(1) malloc and free, two-level bitmaps give the largest free class at once, `tlsf_block_size`, `tlsf_walk_pool`, a pool added at run time, about 1,300 lines | largest free is a class bound (exact only by walking that class's list); upstream is quiet |
| dlmalloc 2.8.6 with `MSPACES` | CC0 | the same family as newlib's, `create_mspace_with_base`, `mspace_usable_size`, `mspace_mallinfo`, long history | 6,000 lines; largest free needs a walk; a second copy of malloc in the image |
| o1heap | MIT | O(1), small, built for hard real time | rounds every block up to a power of two (up to 2x waste), no largest-free query |
| umm_malloc | MIT | small, used in embedded | 15-bit block indices: a pool of 256 KB at its default block size, too small without changes |

Decision (user, 2026-12-06): **TLSF**, under `lib/tlsf`, behind a small `core/psheap.c` that adds
the lock (a recursive mutex like `heap.c`'s), the per-pool counters and the exact largest-free
walk for `health`. Its control block (the bitmaps and class heads, about 3 KB) is in SRAM and
only the pool is in PSRAM (`tlsf_create()` then `tlsf_add_pool()`), so a call touches PSRAM
only at the block headers it uses. Each call takes a fixed number of steps and walks no list,
which matters in PSRAM, where every block header touched is likely a cache miss, under a lock
core 0 and core 1 share. The largest free block's class comes from the bitmaps' highest set bit;
its lower bound never says more than the truth, as `heap_largest_free()` promises. The costs:
rounding up to a class wastes up to about 3% of a block, and the upstream is quiet, so SOS keeps
its copy.

## 5. What can move

From a scan of the 170 tagged call sites (2026-12-06; sizes from the release ELF's debug
information and the source constants):

| Area | What | Size | Class |
|---|---|---|---|
| Lua | the script's state (`lua_mem.c`, one `lua_Alloc`) | up to 128 KB today | bulk (§6) |
| Lua | core 1's stack; the 6 KB request/output block shared with core 0 | 32 KB; 6 KB | fast |
| zlib | the inflate window and state (`files/gz.c`, one `zalloc`); the deflate encoder (`gzw.h`) | about 40 KB; about 54 KB | bulk, chosen by size inside `zalloc` (§7 phase 2) |
| tar, gzip | the remembered paths (`tar.c`); `tar c`'s and gzip's name lists | up to 32 KB; grow with the file count | bulk |
| tar, gzip | the job structures (`tarjob_t` 21 KB, `tarc_t` 15 KB, `gzjob_t` 10 KB) | | fast until M2: they embed `FIL`s and DMA buffers (§3.2) |
| Directory tables | all of it (`dirtable_board.c`'s allocator) | 32 KB budget | bulk (§7 phase 2) |
| Mail | folder list 30 KB, move 32 KB, reply fields 33 KB, reply headers 16 KB, drafts 15 KB, reply job 14 KB, the MIME viewer 11 KB, save 7 KB, the sync's work state | most of the 146 KB a sync asks for | bulk, except account, login and anything holding a credential (internal) |
| Editor, pager, shell | the editor's text and state (11 KB), `watch` (12 KB), viewers (11 KB), the pager's window, `\| more` captures, pipe rings (4 KB each), glob name lists | grow with use, within the reserve today | bulk; the shell's own structures stay fast |
| Files | `cp` 7 KB, `du` 9 KB, checksums 10 KB, `tail` 4 KB, `man` unpack 10 KB, `fetch` 5 KB; `sd format`'s 32 KB work buffer; the time zone download 16 KB | | after M2; `sd test` and `sd bench` buffers stay fast (they measure the card) |
| Certificates | the `cert add` job 30 KB, bundle text, stored DER | | bulk (as `HEAP_CERTS`, §4.5) |
| Misc | chat ring 6 KB, a detached SSH shell's output 4 KB each, cron's runner 5 KB, an http request 7 KB | | bulk |
| Stays internal | everything `cryptoheap.c` allocates; keys (`ecc_key` 4 KB, `RsaKey` 2 KB); `selftest_t`; TLS connections; SSH server, sessions and their rings; mail accounts and login; NTS key exchange | | internal |
| Stays fast | the RAM test (`health full`) | | it tests SRAM; a PSRAM test is separate (§9) |
| Not worth moving | about 80 small job and control structures (100 B to 2 KB) | | fast |

So a quarter or so of the call sites hold nearly all the bytes that can move. Everything bulk at
its peak at once comes to roughly 0.5 MB: PSRAM's size isn't the limit; its speed and the rules
above are.

What that buys, on dev-1's measured scenarios:

- **`tar x` with three SSH sessions:** of 230-259 KB in SRAM, the 142 KB of SSH stays, and about
  93 KB (tar's paths, zlib, the job's buffers after M2) moves. TLS connections and `mail sync`
  that were refused would fit.
- **A Lua script:** up to 160 KB of SRAM today; 38 KB after (stack and bridge block).
- **`mail sync`:** about 80-100 KB of its 146 KB check is work state that moves; its TLS
  connection stays.

Limits that can then rise, each by experiment (user, 2026-12-06): every program's limit starts in
PSRAM at today's figure and is raised in steps, measuring the cost at each. The limits: Lua's 128 KB, the directory
tables' 32 KB budget (about 5,700 files; 1 MB would cover about 180,000), tar's 4,096 remembered
paths, gzip's compression settings (zlib's defaults take about 262 KB; `gzw.h` uses a 4 KB window
for SRAM's sake), the editor's and pager's file sizes, the mail index caps.

## 6. Lua

Lua's allocator (`lua_mem.c`) is one `lua_Alloc` for the whole state, so the state is in one pool
or the other. With the state in PSRAM:

- **The start check** (`lua_mem_start_check`) needs SRAM for core 1's stack and the 6 KB block,
  above the 64 KB reserve as now, and PSRAM for `LUA_START_MIN` (24 KB).
- **The limit** (`LUA_MEM_LIMIT`, 128 KB) becomes a per-pool constant: 128 KB in SRAM, and in
  PSRAM 128 KB at first, raised step by step with M5 rerun at each step to see what it costs
  (§5, §10.1).
- **Growth** checks the PSRAM pool's room instead of SRAM's reserve (`LUA_MEM_LOOK` stays).
- **Speed** is the risk: the garbage collector chases pointers. M5 measures a benchmark set with
  the state in each pool. If scripts get much slower, the state could start in SRAM and only large
  strings and tables' arrays go to PSRAM; that needs a size test inside `lua_Alloc` and is not
  proposed unless M5 calls for it.

## 7. Phases

Each phase is a PR (or two), reviewed by the Reviewer, board-tested on dev-3 and merged by its
owner. Every phase leaves the Pico 2 W's image behaving as before; its CI builds and host tests
cover that.

**Phase 0: measurements, alone** (user, 2026-12-06). A small test tool that runs the tests and
prints the results on the console (§8); no allocator, no caller moves. It uses fixed regions of
PSRAM. Each measurement has a stop condition; the figures go into this note (§8) and are
reviewed before phase 1 starts.

**Phase 1: the pool and the API.** `hardware_psram` linked for `plus2` with size detection
(§2), the PSRAM allocator (§4.6), `heap_alloc_in` and family, per-pool counters, `mem` and
`sos.mem()` columns, the policy, the tag split of §4.5, the `psram` health check (§9). No caller
uses `HEAP_BULK` yet, except the test commands. Host tests and a fuzz target for the pool
through the API. And the tunable limits below, for the experiments of phases 2-5.

**Tunable limits in test builds** (user, 2026-12-06). The limits are raised by experiment (§5),
so a test build lets them change without a rebuild or a reflash:

- `mem limit` lists each program's limit; `mem limit <program> <bytes>` sets one
  (`-DSOS_TEST_COMMANDS=ON` only). A release build keeps the compiled constants.
- **In RAM only:** never saved, no configuration field, no flash write. A reboot restores the
  defaults, so a forgotten experiment doesn't outlive the session.
- **Taken at the next start:** a running script, tar or table keeps the limit it started with.
- **Between today's figure and a compiled ceiling.** Limits that size a fixed array
  (`DT_CHUNKS`'s 64 chunk pointers in the directory tables, tar's `SEEN_BLOCKS`) have the array
  sized for the ceiling in test builds. Lua's limit (`lua_job.mem_limit`) and gzip's settings
  (`deflateInit2()`'s arguments) are already chosen per run.
- `mem` marks a changed limit (`lua limit 512 KB (test)`), so a measurement's output records
  the limits it ran under.

**Phase 2: the four big, simple moves.** Lua's state (§6), zlib (`gz.c`'s `zalloc` chooses
`HEAP_BULK` for the window and the deflate tables, by size), tar's remembered paths, the
directory tables (with their pressure moved to the PSRAM pool). About five call sites. Board run:
the `tar x` scenario of §5 with three SSH sessions and a TLS request, before and after; the Lua
benchmark; `uptime`'s longest flash write with a history sector erase forced during a PSRAM-heavy
script.

**Phase 3: mail, editor, pager, pipes, globs, certificates, chat, detach rings.** One PR per
area. Board run: `mail sync` with `tar x` running; the editor and pager on a large file;
`| more` on a large capture.

**Phase 4: file jobs**, only as M2 allows: either DMA targets may be in PSRAM (then the jobs
move whole), or each job's `FIL` and DMA buffer split out into a fast block and the rest moves.

**Phase 5: raised limits**, one decision at a time (§5's list), each with the user.

Static data (`__uninitialized_psram`) is not planned: SOS's large static blocks are lwIP's pools
and driver state, which stay in SRAM.

## 8. Phase 0 measurements

Run on dev-3 (it has a card and an RTC since 2026-12-06), Release image, the board reserved
through the Reviewer. Each result recorded here with the image's commit.

**The tool:** a test-build command (`-DSOS_TEST_COMMANDS=ON`, `plus2` only), `psram test
<m1|m2|m3|m4|all>`, that runs on the USB console and prints one line per figure. It lives in
SOS, not in a separate image like `tools/hwcheck/`, because M2 needs the SD driver and FatFs as
SOS configures them, M3 needs `flashop_run()` and the real stores, and M4 needs SSH and the main
loop. It links `hardware_psram` in the test build only.

**M1. Speed.** Sequential read and write (memcpy SRAM→PSRAM, PSRAM→SRAM, PSRAM→PSRAM, 64 KB to
1 MB), random 4-byte reads over 1 MB and over 8 MB, through the cached and the uncached window;
SRAM's figures beside them. *Stop:* errors in a pattern check over the whole 8 MB.

**M2. DMA from the card.** `sd bench` style reads and writes with the buffer in PSRAM against the
same in SRAM: single and multi-block, 1 to 64 sectors, at the card's working clock; then the
same with core 1 streaming PSRAM (a cache-thrashing loop) during the transfer. Count CRC
errors, timeouts, retries and the driver's DMA error reports; compare speeds. *Result decides
§3.2:* no errors under load and a speed within a few percent → DMA targets may be `HEAP_BULK`;
any error → they stay `HEAP_INTERNAL`, and phase 4 splits them out.

**M3. Flash writes.** `uptime`'s figures for: a history page program, a configuration save
(erase and write), and a history sector erase, each (a) with the cache clean, (b) right after
writing 16 KB of PSRAM in a pattern that leaves every line dirty. Then: PSRAM contents intact
after each (the pattern), CS1 still configured (a read after), and a core-0 benchmark's speed in
the 100 ms after a write against before (the cache refilling). The JEDEC read
(`health_board.c`'s `flash_do_cmd()`) checked the same way, as board-plus2w.md §7 asks.
*Stop:* any PSRAM corruption, or the longest interrupts-off time growing by more than a few
milliseconds.

**M4. The shared cache.** Core 0 benchmarks (a SHA-256 over an SRAM buffer, an SSH transfer's
throughput, `load`'s longest main-loop pass) alone, then with core 1 streaming PSRAM, then with
core 1 chasing pointers over 1 MB of PSRAM. *Result:* how much a PSRAM-heavy script costs the
rest of the system; feeds §6.

**M5. Lua.** A benchmark set (string building, table inserts and lookups, a JSON round trip, a
GC-heavy allocation loop) with the state in SRAM and in PSRAM. Needs phase 1's allocator; run at
the start of phase 2, before Lua's move is merged. *Result:* Lua's PSRAM limit and whether the
split of §6 is needed.

## 9. Testing

- **Host:** the PSRAM allocator and `heap_alloc_in` over a buffer standing in for PSRAM
  (`tests/`), including the class rules, fallback, per-pool counters, the reserve and pressure
  per pool; a fuzz target that drives the API with random allocations, resizes and frees and
  checks the walk after each step.
- **Health:** a `psram` check at boot (a short pattern over a few lines, and the detected size)
  and in `health full` (a march over the whole pool's free blocks, taken and given back as the
  RAM test does its blocks).
- **Board, every phase:** smoke on dev-3 and dev-1 (Pico 2 W unchanged), `mem` before and
  after, the phase's scenario (§7), `uptime`'s flash-write figures.
- **Out of memory:** `mem hold` learns a pool, so a full PSRAM pool and the fallback to SRAM can
  be made to happen on the board.

## 10. Questions for the user

1. **Plaintext from encrypted cards in PSRAM** (§3.3): acceptable, keep those buffers fast while
   an encrypted card is mounted, or wipe bulk buffers on free?
2. **The PSRAM allocator** (§4.6): TLSF under `lib/`, as proposed?
3. **Lua's limit in PSRAM** (§6): set after M5, or a figure now (for example 2 MB)?
4. **The PSRAM reserve** (§4.3): 256 KB as proposed?
5. **Order:** phase 0 alone first, its figures reviewed, then phase 1 (as proposed); or phases 0
   and 1 together?

### 10.1 Answers (user, 2026-12-06)

1. Plaintext from encrypted cards in PSRAM: **accepted** (§3.3). PSRAM can't be encrypted.
2. The PSRAM allocator: **TLSF** (§4.6).
3. Limits: **by experiment**, for every program: each starts in PSRAM at today's figure and is
   raised in steps, measuring the cost at each (§5, §6).
4. The PSRAM reserve: **none**; per-program limits and SRAM's reserve on fallback cover it (§4.3).
5. Order: **phase 0 alone first**, with a small tool that runs the tests and prints the results on
   the console (§7, §8).

## 11. Risks

- **DMA into PSRAM fails under load** (M2): file buffers stay in SRAM; phase 4 becomes a split of
  every file job. The gain from phases 2-3 doesn't depend on it.
- **PSRAM slows the whole system** through the shared cache (M4): bulk use is kept to streams,
  and Lua's state stays in SRAM unless M5 shows the cost is small.
- **A longer interrupts-off window at flash writes** (M3): already up to about 400 ms for an
  erase; if dirty-line cleaning adds much, a clean by address of the PSRAM pool's dirty lines
  before the write, outside the window, is an option.
- **Two allocators to keep correct**: the second is host-tested and fuzzed through the same API
  the firmware uses, and walked by `health heap-walk`.
- **A secret slipping into a bulk buffer**: `HEAP_INTERNAL` at every secret's allocation, the
  `HEAP_NET` refusal of `HEAP_BULK` (§4.1), and the Reviewer's check of each migration PR against
  §3.3.
