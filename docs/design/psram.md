# PSRAM on the Pico Plus 2 W: design note

> **Since 2027-01-01** `man install`, `tools/man-install.sh` and `src/man/man.c` are gone, and the
> firmware has no `man`. Where this note speaks of them it describes the time before.

> **Since 2026-12-27 (#1185)** a build with a card has no built-in roots: only the approved file on
> the card is trusted, and a board without one trusts no server. Where this note speaks of built-in
> roots it describes the time before; [tls.md](../tls.md) is current.

> **Since [users.md](users.md) step 5:** "console only" in this note means *root's*: the
> serial console, or an SSH login as root. Only the six things of users.md §8.2 (`setup`,
> `config reset`, `passwd`, `rootsecret forget` and `burn`, `poweroff --halt`) are the serial
> console's alone. Where this note gives a reason that needed the console ("SSH can't
> ..."), read it for an ordinary user's SSH session.

Status (2026-12-19): **done.** Phases 0 to 5 are built and the design (#1111) is finished. Built:
the measurements (phase 0, #1113, results in §8.1); the pool, the API, what shows it and the
tunable limits (phase 1: 1a #1119, 1b #1120, 1c #1122); inflate's window and tar's paths (2a
#1125), the directory tables (2b #1127) and `lua -p` (2c #1131; M5's figures in §8.1); the
secrets and DMA targets marked `HEAP_INTERNAL` (#1160); phase 2's scenario measured (#1159,
§8.1); phase 3's mail (#1161, PR #1178), rings (#1164, PR #1180), captures, pipe rings and glob
lists (PR #1181) and certificates (#1163, PR #1182). Phase 4 moves whole, with no split, since
FatFs is gone (#1351; §7): mail first (#1166, PR #1378), then the file commands' jobs, tar's among
them (#1168, which took in #1165; gzip's and the checksums' jobs stay in SRAM, measured, §8.1),
and the drafts block (the user, 2026-12-18: a draft is not a secret, §3.3), then the editor's
text (by path, §3.3) and the pager's window (#1167, PR #1429, with what #1162 left; the editor's
and viewers' own structures stay in SRAM, small and read on every redraw). Phase 5, each limit the
user's pick from dev-3's figures (§8.1): `lua -m <size>`, a script's limit for one run, in the
`lua` command and cron's Lua tasks (#1137, §6); `lua -p`'s default raised to 2 MB (#1169; PR
#1430); tar's remembered paths 16,384 on the Plus 2 W (#1171; PR #1432), past which the card's
own file count is the limit (about 30,000 on an 8 GB card); and the editor's text kept at 128 KB
(PR #1432: a test build's `mem limit edit` measured larger ones, and a save of a large file holds
the main loop). Not planned or closed: the directory tables' budget (#1170), the uncached window
(#1172, measured with phase 4's file jobs, §8.1), the pager's window and the mail caps (§7, phase
5). M2's second run (#1173) is in §8.1: writes from PSRAM fail at any size, reads into it passed
(§3.2). The design itself was #1111, phase 4 of the Plus 2 W port (docs/design/board-plus2w.md §7,
§9). The user's answers to §10's questions are in §10.1 to §10.3.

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
  detects the size first (`psram.h`). Since phase 1a (#1119) every `plus2` image links it
  (`CMakeLists.txt`, the PSRAM block) with `PICO_AUTO_DETECT_PSRAM_SIZE=1`, so that a board whose
  PSRAM doesn't answer has a pool of 0 bytes, and every `HEAP_BULK` allocation goes to SRAM
  (§4.3) with a boot log line, instead of faulting on its first access. Phase 0's test build was
  the first image to link it (§8).

## 3. Constraints

### 3.1 Flash writes

Every flash erase or program in SOS goes through `flashop_run()` (`core/flashop.c`), which wraps
the SDK's `flash_safe_execute()`: core 1 is stopped in a RAM loop with its interrupts off, core 0
runs the flash routine from RAM with interrupts off, and the QMI is in direct mode. For that time
no code runs that could reach PSRAM, but **a DMA access to XIP returns a bus fault** (datasheet
§5.4.8.10). A page program takes about 1 ms; a sector erase tens of milliseconds, up to about
400 ms in the worst case (`time/timesync.c:254-257`). `uptime` shows the count, the last and the
longest.

Around each operation SDK 2.3.1 calls `xip_cache_clean_all()` first (`flash.c:145-147`), which
writes every dirty line back, so PSRAM data survives. Because of erratum RP2350-E11 it is in
effect a clean and an invalidate (`xip_cache.c:88-94`): the cache comes back empty.

Once `hardware_psram` is linked, the PSRAM is **set up again** after every operation, not
restored. `psram_reinitialize()` registers `psram_initialize_internal` with
`flash_set_qmi_cs1_setup_function()` (`psram.c:301`) and records CS1's size in
`FLASH_DEVINFO` (`psram.c:381`). The ROM's `flash_exit_xip` then takes the PSRAM out of its
quad mode too, and the SDK's "restore" (`flash_rp2350_restore_qmi_cs1()`, `flash.c:121-140`)
reruns the whole PSRAM setup: the quad-enable command (`0x35`), every CS1 register,
`WRITABLE_M1` (`psram.c:236-285`). This happens on every erase and program, and on every
`flash_do_cmd()` (the JEDEC read). Three costs follow, all measured in §8 (M3):

- **The interrupts-off window grows** by the time to clean the cache (up to 16 KB of dirty PSRAM
  lines written out while nothing else runs) and by the PSRAM's setup.
- **The cache comes back empty**: code and PSRAM data both miss for a while after each write.
- **A failed setup would lose the PSRAM** until the next one: M3 checks it after each write.

Who writes, and when:

| Store | Written when | How often |
|---|---|---|
| History sector (`core/history_board.c`) | each boot; each time sync that sets the clock (an RTC record and its confirmation); the NTS time floor | a page or two per sync (about 1 ms); a sector erase every 240 records (up to about 400 ms); the floor at most once a day |
| Settings, two copies of three records (`core/settings.c`) | `setup`, `wifi`, `key`, `hostname`, `timectl`, `temp cal`, `passwd`, `config reset`; trusted certificates added or removed; cron on/off; an encrypted card's first use | when someone changes something: two erases and the record twice |
| Wrong console passwords (`core/failflash.c`) | each wrong password at the console, and the clear after a right one | a page each; an erase when the sector fills |
| SSH host key (`ssh/hostkey.c`, in the identity record) | made at setup | rare |
| Root secret (`core/rootflash.c`) | first boot; `rootsecret forget` (`shell.c:1247`) | once each |
| History sector, by hand (`history_rtc_by_hand()`) | setting the RTC by hand (`timesync.c:680`, `:692`) | when someone does it |
| JEDEC read (`core/health_board.c:179`) | the `flash` health check | not a write. It calls `flash_safe_execute()` directly, not through `flashop_run()`, so its time isn't in `uptime`'s figures (M3 times it itself) |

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
  (`sd_card_spi.c:858-876`). *That was FatFs's.* Since ext4 replaced it (#1351) a file handle
  holds no buffer, and the card layer sends a buffer in the pool through its own SRAM buffer
  (`files/bounce.c`, ext4.md §5.3): only raw card transfers (the card jobs' work block, `sd
  test`, `sd rbench`, the read-ahead and bounce buffers, the encrypted layer's) are DMA targets
  now.
- **Not always the caller's buffer.** Single-sector reads go through the read-ahead buffer
  (`ra.buf`, 4 KB) and are copied out of it (`readahead.c:47-65`), and an encrypted card's
  writes go from the encryption layer's buffer (`cs->buf`, 4 KB, on the Pico 2 W 2 KB: ext4.md §5.3). Both are
  DMA targets and stay `HEAP_INTERNAL` whatever M2 shows (`cs` also holds the card's key, §3.3).
  On an encrypted card no TX DMA ever reads a caller's buffer, so M2 runs on a plain card (§8).
- **Ordering.** SD transfers start and complete inside main-loop calls on core 0; flash writes
  are main loop only (`flashop.h`). They cannot overlap, so the bus fault of §3.1 can't happen
  from the card. A future DMA that runs across main-loop passes (an audio stream, a display)
  would have to be checked against this.
- **Pacing: measured twice (M2, §8.1), and the two directions differ.** A serial transfer on the
  QMI bus, which is what a cache miss on PSRAM costs, stalls the DMA, every channel of it:
  "stalling the DMA prevents any other active DMA channels from making progress during this
  time" (RP2350 datasheet §4.4.3).
  - **A transmit DMA reading PSRAM fails, at any size.** The driver moves one 512-byte block per
    DMA whatever the call's size, so no size is safe. When the TX channel's read misses, the RX
    channel stops with it, but the SPI goes on clocking out the bytes already in its transmit
    FIFO, and each brings a byte into the receive FIFO, which holds 8. It overruns, the RX
    channel never gets the lost bytes, and the driver's wait gives the block up after about
    4 ms. Measured: every failed transfer had the SPI's receive-overrun flag set, the TX channel
    done and the RX channel one or more bytes short. That §4.4.3's stall is the cause is read
    from the datasheet and fits those figures; it wasn't measured itself.
  - **A receive DMA into PSRAM didn't fail:** 491,520 block transfers from the card and 270,336
    without it, core 1 streaming PSRAM during more than half, none failed. Why receive survives
    the same stalls is not established: this is a result on one board and one plain card, not a
    derived one.
  - **The rule: nothing a write can DMA from is in PSRAM.** Under FatFs that was every `FIL`
    opened for writing and every buffer handed to `f_write`, hence phase 4's planned split.
    Under ext4 (#1351) it is only what the driver's DMA reaches directly (above): file buffers
    go through the card layer's bounce, and phase 4 moves the jobs whole (§7). A buffer
    the card only ever fills (a `FIL` opened read-only and the buffer its reads fill, or a block
    cache that writes through an SRAM buffer) passed M2 on a plain card. **Whether such a buffer
    may be `HEAP_BULK` is not decided; until it is, it stays `HEAP_INTERNAL` too.** An encrypted
    card's multi-sector reads DMA into the caller's buffer and decrypt it in place
    (`sdcard.c:351-361`): that path wasn't run with the buffer in PSRAM.
- **Wi-Fi and USB.** The CYW43 driver's PIO/DMA transfers use its own state and lwIP's static
  pools; USB uses its own dual-port RAM and TinyUSB's static buffers. None of it is heap and none
  of it moves. Rule: nothing handed to the Wi-Fi driver or lwIP is `HEAP_BULK`.

### 3.3 Secrets

PSRAM is a separate chip on the board: it can be probed, and nothing in it is sealed or cleared
on reset. SRAM isn't safe from an attacker with the board either, but it is inside the RP2350's
package and under its glitch detector and debug lock (docs/security/). So:

- **Never in PSRAM:**
  - wolfSSL, wolfCrypt and wolfSSH state (keys, session keys, handshake secrets: everything
    `cryptoheap.c` allocates, but for SFTP's file data, below), and keys made or loaded by SOS;
  - the encrypted-card layer's state (`crypt_state_t cs`, `sdcard.c:287-310`, `HEAP_FILES`), which
    holds the card's key;
  - shells: the console's and the SSH sessions' (`ssh_shell_t` embeds a `shell_t`, whose line
    editor holds what is typed, passwords included, `detach.h:28`, `lineedit.c:135-152`);
  - mail: accounts, login, and `send_job_t`'s separately allocated `j->imap`, `j->m` and `j->p`,
    which carry the encoded login (`mail_send.c:576`, `:810`). The outbox build's SHA-256 state
    is not one of these: it hashes the message's text, which goes to the card, and no key (#1166);
  - an http request's output buffer (`http.c:78`), which holds the caller's headers (tokens), and
    `fetch`'s job (`fetch_job_t`), which holds the URL as typed (it may carry a token) and is
    never wiped;
  - NTS cookies and keys, the configuration and its sealing buffers, the root secret and anything
    derived from it.
- **The rule, for review:** a block that is wiped before it is freed (`keyprov_wipe()`,
  `sdcrypt_wipe()`, `mail_session_wipe()`) is `HEAP_INTERNAL`. A migration PR that moves one is
  wrong, but for the exceptions the user decided, listed here: **a mail draft is not a secret**
  (user, 2026-12-18), so `mail drafts`' work block is `FS_HEAP_FILES` and keeps its wipe in either
  pool.
- **Lua scripts' own secrets** (a token a script builds into a header, a password it reads) are in
  the script's state. A script's state is in SRAM by default; only a script started in PSRAM mode
  (`lua -p`, §6) puts its state, and the secrets in it, in PSRAM. Whoever asks for that mode
  accepts it (the user's answers to questions 6 and 8, §10.1 and §10.2).
- **A program's record in part** (the user, 2026-12-31; for today's programs): the data of its call, its output on the way, the
  line typed for it, its last words and the paths of its files lie in PSRAM below its memory (`native_aside_t`, `src/native/run.h`).
  Programs run from PSRAM, so these bytes are there in their own memory anyway, and only cross the wires to the chip a second
  time. A stored password goes from core 0 straight to the connection and through none of them. What decides anything stays in
  SRAM: lengths, positions, the request and its answer, registers, rights, handles. The part is in no region of any program, no
  call may name an address in it, and it is wiped when the program ends, which doesn't make it `HEAP_INTERNAL` as the rule above
  would. **A command that asks for a password itself** (`ssh`, `sudo`, `login`, `secret add`) and becomes a program needs the
  user's own decision first.
- **The editor's text and the pager's window, by path** (the user, 2026-12-10; #1167): `edit` puts
  a file's text in the pool unless `path_is_protected()` says the path is in `/sys` or `/var/conf`
  (the places only the console and root write), or doubts it; those texts stay `HEAP_INTERNAL`.
  The pager does the same with a file's window (`more`, `man`, `mail read`, a file shown over a
  list: `view.c` decides by the file's path, not the name shown; a path not absolute counts as
  protected). A text in RAM paged with `edit_view()` goes to the pool whatever it is: a caller
  with protected text must not use it. The path is resolved
  first, so any spelling of a protected file counts. The editor has no save-as: the path it opened
  is the one it saves, so the choice holds for the session (a save-as must not write a protected
  path from a text in the pool). The wipe stays in both pools, since freed PSRAM keeps its
  contents. A secret kept outside those directories goes to the pool when edited, as it does for
  `cat`, `tar` and mail (the next point). The clipboard stays internal: it is wiped, and holds no
  more than the editor's limit lets a cut take.
- **SFTP's file data is accepted in PSRAM, whatever the file** (user, 2026-12-24). An SFTP session's
  requests and replies, up to 33 KB each, and its channel's 16 KB receive window come from the pool
  (`cryptoheap_alloc_bulk()`). They hold what a client sends to or gets from the card, names
  included, never keys or the session's state. That takes in files in `/sys` and `/var/conf`, which
  the editor and the pager keep in SRAM: only root can copy those over SFTP, and a request's buffer
  is taken before its file is known. So while root copies such a file, its words pass through a chip
  that can be probed on an open board. Every such block is wiped when it is freed, whatever wolfSSH
  wiped itself (`cryptoheap.c`). With no room in the pool they are in SRAM, as on a Pico 2 W.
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
- **Per-byte state stays in SRAM**, even in a block that holds file handles: a hash context or a
  coder's state is read and written for every byte that passes. In the pool the checksums' job
  made `sha256sum` 10 % slower and gzip's made `zcat | sha256sum` 22 % slower (§8.1, phase 4);
  both stay fast.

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
  enough for some of it), never `HEAP_INTERNAL`. The §3.3 list and §3.2's DMA targets say
  `HEAP_INTERNAL` at their call sites, each with a comment naming the reason (#1160): that keeps
  the later step safe. Under FatFs every block that embedded a `FIL` or was `f_read`'s or
  `f_write`'s buffer was such a target; since ext4 (#1351) only the raw card transfers of §3.2
  are, and a block that holds file handles or a file call's buffer takes `FS_HEAP_FILES`
  (`fs/fs.h`: `HEAP_BULK` on the Plus 2 W, `HEAP_INTERNAL` on the Pico 2 W).
- **Policy, per board** (`heap.c`): on the `pico2` family every class is SRAM. On `plus2`,
  `HEAP_BULK` is PSRAM with SRAM as the fallback (§4.3).
- **A tag can rule a class out.** `HEAP_NET` refuses `HEAP_BULK` except for the uses listed in
  §5 that hold only public data (certificates), which use a separate tag (§4.5). A refused
  combination is a programming error: it asserts in test builds and falls back to SRAM in
  release builds.

### 4.2 Release and resize

- **`heap_release(tag, p)` and `heap_realloc(tag, p, n)` take no class.** The pools are in
  different places, so the address says which pool a block is in, and which `usable_size` counts
  it. The test is against the PSRAM pool's bounds as set up at boot, not an address prefix: that
  covers the host tests' stand-in buffer, and a pointer through the uncached `0x15...` window
  isn't mistaken for a pool block.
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
- **Fallback:** a `HEAP_BULK` request the PSRAM pool can't meet goes to SRAM, **always keeping
  the 64 KB reserve** (whichever function was called) and under the program's SRAM-side limit,
  not its PSRAM one, so a raised PSRAM limit can never take SRAM beyond what the program may take
  today. It counts a fallback in `mem`. On the `pico2` family every `HEAP_BULK` request is a
  fallback, under today's limits, which is why the Pico 2 W behaves exactly as now.
- **A block that took no reserve before** (a plain `heap_alloc()`) would start keeping it on a
  Pico 2 W through the fallback above, and dropping the directory tables when refused. Such a block
  uses `heap_alloc_bulk_unreserved()` instead: the pool, or else `heap_alloc()` as before, counted
  but raising no pressure, and on a Pico 2 W `heap_alloc()` alone (#1163's certificates but the
  roots file, which keeps the reserve on a board with a pool: §7, 3d). The detached shells' ring
  (#1164) uses it too.
- **No per-block fallback for one-pool programs.** A program whose memory must stay in one pool
  (Lua's state, §6) chooses the pool when it starts and doesn't fall back block by block.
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

Tags keep naming what memory is for. `HEAP_NET` splits, because its memory is of two kinds;
`HEAP_SHELL`, of two kinds too, doesn't:

- **`HEAP_NET` → `HEAP_NET` and `HEAP_CERTS`.** Certificate bundles, stored DER certificates
  and the `cert add` job (30 KB) hold public data and can be bulk; the rest of `HEAP_NET` is
  wolfSSL's and stays internal. SFTP's large buffers are counted under `HEAP_FILES` while they are
  in the pool (§3.3), so `HEAP_NET` still never has PSRAM.
- **`HEAP_SHELL` stays one tag** (#1164): each call site chooses its class. The shells (the
  console's and the SSH sessions') are `HEAP_INTERNAL` (#1160: their line editors hold typed
  passwords, §3.3); the detached shells' output rings and cron's task runner are `HEAP_BULK`
  (§5). `mem` already shows each tag's SRAM and PSRAM, so a tag of their own would show nothing
  new.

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

**Resizing outside the lock.** `tlsf_realloc()` allocates, copies and frees when a block can't
grow in place, and holding `psheap`'s lock across a large PSRAM copy would stall core 0's
allocations. `psheap` does it in steps instead: try to grow in place under the lock; otherwise
allocate under the lock, copy with it released, and free the old block under the lock again.

## 5. What can move

From a scan of the 170 tagged call sites (2026-12-06; sizes from the release ELF's debug
information, read in each struct's own source file since several files share a struct name, and
the source constants):

| Area | What | Size | Class |
|---|---|---|---|
| Lua | the script's state (`lua_mem.c`, one `lua_Alloc`) | up to 128 KB in SRAM; 2 MB with `lua -p` (#1169), 16 KB to 8 MB with `lua -m` | bulk (§6) |
| Lua | core 1's stack; the 6 KB request/output block shared with core 0 | 32 KB; 6 KB | fast |
| zlib | the inflate window and state (`files/gz.c`, one `zalloc`); the deflate encoder (`gzw.h`) | about 40 KB; about 54 KB | the inflate window bulk, its state fast; **deflate fast** (measured below, #1125) |
| tar, gzip | the remembered paths (`extract.c`); `tar c`'s and gzip's name lists | up to 32 KB (Pico 2 W) or 128 KB (Plus 2 W, #1171); grow with the file count | bulk |
| tar | the job structures (`tarjob_t` 24 KB, `tarc_t` 12 KB) | | `FS_HEAP_FILES` (`fs/fs.h`, phase 4, #1168): bulk on the Plus 2 W, internal on the Pico 2 W; moved whole, their admission counting SRAM's part (`heap_bulk_sram()`) |
| gzip | the job structure (`gzjob_t` 9 KB: two handles, the buffers, the coder's state) | | fast, its admission counting all of it: the coder's state is touched for every byte (§3.4); in the pool `zcat \| sha256sum` was 22 % slower (§8.1, phase 4) |
| Directory tables | all of it (`dirtable_board.c`'s allocator) | 32 KB budget | bulk (§7 phase 2) |
| Mail | the folder list 30 KB (`mail folders`' table and the sync's, `folders_t`), the sync's targets' choice 3 KB (`pick_work_t`), move 32 KB (`move_work_t`, a `folders_t` and the names typed), the reply head's strings 16 KB (`reply.c`'s `head_work_t`) | 33 KB of a sync's check | bulk (phase 3, #1161) |
| Mail | the blocks that hold file handles or are a file's buffer: the sync's work state 13 KB and folder state (`mail_sync_size()`), the list job and the folder state a change loads (16 B a message), the reply job 14 KB and fields 33 KB, the MIME viewer 26.6 KB plus the parser, save 10 KB, the outbox build 17.5 KB, the move's targets 18 KB | | `FS_HEAP_FILES` (`fs/fs.h`, phase 4, #1166): bulk on the Plus 2 W, where a handle has no sector buffer and the glue bounces PSRAM buffers (ext4.md §5.3); internal on the Pico 2 W (a fallback would keep the reserve these never kept). Moved whole, no split |
| Mail | `mail drafts`' work block 15 KB (wiped before it is freed) | | `FS_HEAP_FILES` (#1168): a draft is not a secret (§3.3), the wipe kept |
| Mail | the small blocks with a handle (`stage_t`, `send_job_t`, the outbox source, compose, the kept marks, the account claim's 1.9 KB) | | internal or fast: 1-4 KB, not worth the pool |
| Mail | accounts, login, `send_job_t`'s `j->imap`, `j->m` and `j->p` | | internal (§3.3) |
| Shell, pager | `\| more`'s capture, `watch`'s capture, a chain's pipe rings (4 KB each), glob name lists | `\| more`'s and the rings grow with use to 32 KB; `watch`'s is fixed; the glob list's names reach 8 KB, plus its arrays | bulk (phase 3, #1162): copied in and out, never a file's buffer; on core 0's main loop only |
| Editor, pager | the editor's text, the pager's window (16 KB), `edit_view()`'s copy of a text | the editor's text up to 128 KB | bulk (phase 4, #1167, with what #1162 left). The editor's text and a file's pager window by path (§3.3): bulk unless `path_is_protected()`, internal then; the text wiped in both pools, its room sized from the pool's largest free block (`text_limit()`), still at most `EDITOR_MAX_TEXT`. A fallback keeps the reserve, as before. `edit_view()`'s copy and a text in RAM's window: bulk, whatever the text |
| Editor | the clipboard | up to 32 KB | internal (§3.3): wiped before it is freed |
| Editor, pager | the editor's file state (`edit.c`'s `edit_t`: the path and a handle), the editor's view (`fsedit.c`'s `fsedit_t`, the editor's state), the viewers (`edit/view.c`'s `view_t`, the pager's state and a handle), `watch` (`watch_t`) | 0.7 KB, 1.9 KB, 1.9 KB, 3.2 KB | fast (`edit_t` and `fsedit_t` internal: wiped): small since FatFs went (the 10-12 KB #1167 planned for were FatFs's sector buffers), and read on every key and redraw (§3.4) |
| Shells | the console's and the SSH shells' structures | | internal (§3.3) |
| Files | the checksums' job, 5 KB with its read buffer (the hash context), 9 KB with `-c` | | fast: the hash context is touched for every byte (§3.4); in the pool `sha256sum` was 10 % slower (§8.1, phase 4) |
| Files | `cp` 6 KB, `du` 9 KB, `tail` 4 KB, `man install`'s job 3 KB and `man -k`'s 5 KB, `timectl zone install --from`'s copy 2.6 KB and the bundle it reads whole, the time zone download's 16 KB body | | `FS_HEAP_FILES` (phase 4, #1168): moved whole. Those no start check counts keep no reserve on a fallback (`fs_files_alloc()`, as before); the bundle and the download keep it, as before |
| Files | `fetch`'s job 5 KB | | internal: the URL as typed may carry a token, and the job isn't wiped (§3.3) |
| Files | the small blocks with a handle (`cat`'s 0.7 KB, a pipe's file 96 B, the staging sweep, the time zone list and install jobs, a bare handle's 80 B in cron, SFTP, scripts and Lua's file hash) | | fast: not worth the pool |
| Files | `sd format`'s work block (the card job's, `card_job.c`), `sd test`'s and `sd rbench`'s buffers | | internal: the driver's DMA writes from them to raw sectors, and a transmit DMA from PSRAM fails (§3.2); `sd test` and `sd rbench` also measure the card |
| Files | `man install`'s unpacking (`unpack_t`, 10 KB: zlib's state, the tar parser) | | fast: no file handle; not moved |
| Files | the read-ahead buffer (4 KB), the encrypted-card layer (7.5 KB; 5.5 on the Pico 2 W) | | internal (§3.2, §3.3) |
| Certificates | the stored roots' file and its DER (`certstore.c`, up to 64 KB), the DER of an old file and a bundle's base64 (`certchain.c`, `certbundle.c`), `tls roots add`'s job 30 KB (`add_job_t`) and its question 4 KB (`add_pending_t`) | the file's size; 30 KB and 4 KB for the job and the question | bulk (phase 3, #1163): public, parsed and copied on core 0's main loop; the file too, as the card layer sends a PSRAM buffer through SRAM (ext4.md §5.3); the job's chain filled inside `wolfSSL_connect()` under `tls_poll()`, its body by `http_read()`'s copy, never by lwIP's callbacks |
| Certificates | `tls roots add`'s stage (its file handle) and the new file (`fs_write()`'s buffer) | the file's size | bulk (the handle holds no buffer; the card layer sends a PSRAM buffer through SRAM), with no reserve kept on a fallback, unlike `FS_HEAP_FILES`'s blocks (3d) |
| Misc | the chat ring 6 KB (`chat.c`), a detached SSH shell's output ring 4 KB each (`detach.c`), cron's task runner 4.5 KB (`cron.c`'s `runner_t`: a shell never typed into, its line from the card's table, no file buffer) | | bulk (phase 3, #1164); each used on core 0's main loop only, never by an interrupt handler or core 1 |
| http | the request's output buffer (`http.c:78`, 1.5 KB plus the body): the caller's headers | | internal (§3.3) |
| SFTP | a session's requests and replies (up to 33 KB), its channel's receive window (16 KB) | | the pool, else SRAM as before (`cryptoheap_alloc_bulk()`, under `HEAP_FILES`): file data, wiped when freed (§3.3); used by wolfSSH on the main loop only. The TCP input ring (12 KB) stays internal: lwIP's callbacks write it |
| Stays internal | everything else `cryptoheap.c` allocates; keys (`ecc_key` 4 KB, `RsaKey` 2 KB); `selftest_t`; TLS connections; SSH server, sessions and their rings; mail accounts and login; NTS key exchange | | internal |
| Stays fast | the RAM test (`health full`) | | it tests SRAM; a PSRAM test is separate (§9) |
| Not worth moving | about 80 small job and control structures (100 B to 2 KB) | | fast |

**zlib in PSRAM, measured** (dev-3, 2026-12-07, #1125; medians of 12 rounds, the 2 MB rows one run
each; "all" puts inflate's window and deflate's window, prev, head and pending buffer in PSRAM,
"pending" keeps deflate's window, prev and head in SRAM):

| | SRAM (main) | all | pending |
|---|---|---|---|
| gzip 256 KB | 0.91 s | 1.54 s (+69 %) | 0.99 s (+8 %) |
| gzip 2 MB | 280 KB/s | 169 KB/s (+66 %) | 227 KB/s (+23 %) |
| `tar cz`, 300 small files | 6.4 s | 9.6 s (+50 %) | 6.7 s (+5 %) |
| zcat 256 KB, 2 MB | 0.58 s, 4.7 s | +8 % | +8 % |
| `tar x`, 300 small files (gzipped) | 17.7 s | +2 % | +2 % |

Deflate's match search follows hash chains through its window, prev and head: each step a cache
miss in PSRAM. Even its pending buffer, written and read in order, cost 8-23 %. So deflate stays
in SRAM, and the user chose to move only inflate's window (+8 % for gunzip and zcat, about +2 % on
a whole `tar x`, 32 KB of SRAM freed while it runs). Don't move deflate's tables without measuring
again. tar's remembered paths cost nothing measurable. dev-1 (no PSRAM) ran the same with and
without the change.

So a quarter or so of the call sites hold nearly all the bytes that can move. Everything bulk at
its peak at once comes to roughly 0.5 MB: PSRAM's size isn't the limit; its speed and the rules
above are.

What that buys, measured on dev-3 after phase 2 (#1159; the run and its figures in §8.1, "The
phase 2 scenario"), with dev-1's figures for what isn't measured yet:

- **`tar x` with three SSH sessions:** the three idle sessions hold 168 KB either way. Before
  phase 2 the extraction added 88 KB of SRAM (tar's job 21 KB and paths 16 KB, zlib 39 KB, the
  directory tables 12 KB) for 256 KB in use and a largest free block of 88 KB at its lowest;
  after, it adds 28 KB (the job 21 KB, zlib's state 7 KB) with 60 KB in PSRAM (the window
  32 KB, the paths growing to 16 KB, the directory tables 12 KB) for 196 KB in use and 107 KB
  free in one block at its lowest. 60 KB of SRAM moved; the job (measured at 21 KB) stayed, and
  phase 4 (#1168) moved it later. A TLS request (`http head`) and a Lua `sos.http` script were admitted on both images
  in this run; before phase 2 their peak left 36 KB in one block and 42 KB free in all, below
  the 64 KB another connection needs. `mail sync`'s check (171 KB free at the default cap of 500;
  146 KB when #687 measured it) would fail before (124 KB free beside the extraction) and pass
  after (183 KB); run after with a 250-message account (a 160 KB check): admitted (§8.1).
- **A Lua script:** up to 160 KB of SRAM today; 38 KB with `lua -p` (stack and bridge block;
  M5, 2c).
- **`mail sync`:** phase 3 (#1161) moved 33 KB of its check (LIST's table and the targets'
  choice) to the pool, so at the default cap of 500 it asks SRAM for 138 KB where the whole sum
  is 171 KB (the release ELF's sizes: its work state 13 KB, the folder's state 29 KB, the TLS
  connection's 64 KB and 32 KB kept free). Phase 4 (#1166) moved its work state and the folder's
  state too on the Plus 2 W, so SRAM is asked for the TLS connection's 64 KB and the
  32 KB kept free only; its TLS connection stays. Computed, not yet run on dev-3. Since #1374 the
  folder's state follows LIST's table rather than being held beside it, so the whole sum, the Pico
  2 W's, is 142 KB (and the file system's part, #1372).

Limits that can then rise, each by experiment (user, 2026-12-06): every program's limit starts in
PSRAM at today's figure and is raised in steps, measuring the cost at each. The limits: Lua's 128 KB, the directory
tables' 32 KB budget (about 5,700 files; 1 MB would cover about 180,000), tar's 4,096 remembered
paths, gzip's compression settings (zlib's defaults take about 262 KB; `gzw.h` uses a 4 KB window
for SRAM's sake), the editor's and pager's file sizes, the mail index caps.

## 6. Lua

*Since lua-arena.md's step 1 (2026-12-23) this section is history on two points:* on the Plus 2 W a
script's memory is one arena, in PSRAM by default and in SRAM with `lua -s`
([lua-arena.md](lua-arena.md) §4 and §5), and `may_grow()`'s PSRAM side is gone.

Lua's allocator (`lua_mem.c`) is one `lua_Alloc` for the whole state, so the state is in one pool
or the other. With the state in PSRAM:

- **The start check** (`lua_mem_start_check`) needs SRAM for core 1's stack and the 6 KB block,
  above the 64 KB reserve as now, and PSRAM for `LUA_START_MIN` (30 KB).
- **The limit** (`MEMLIMIT_LUA`, 128 KB, `core/memlimit.h`) becomes a per-pool constant: 128 KB
  in SRAM, as now, and in PSRAM (`MEMLIMIT_LUA_PSRAM`) 128 KB at first, then raised by experiment
  (§5, §10.1). *Built:* #1169 measured 128 KB to 8 MB (§8.1) and the user picked **2 MB** as
  `lua -p`'s default (2026-12-18, §10.3 answer 14).
- **A limit per run** (#1137, the user's answer 11 in §10.3): `lua -m <size>` (bytes, or `K` or
  `M`; `MEMLIMIT_LUA_MIN` to `MEMLIMIT_LUA_MAX`, 16 KB to 8 MB) replaces the pool's default for
  that run, with or without `-p`, for any user; nothing is saved. It only caps the script: the
  start check and growth's checks (the SRAM reserve, the pool's free bytes) are the same at any
  limit. One parser (`script/script_opts.c`, pure, in every build) serves the `lua` command and cron,
  whose Lua task is now `lua [-p] [-m <size>] <file>`. `lua ps` shows the limit. The
  `psram-march` health check leaves the default free in the pool, or a running `-p` script's own
  whole limit when it is larger (not limit − used, which would need core 1's count); when that
  covers every free byte the check is a SKIP that says so. `/var/lua/autorun.lua` keeps the
  default. So #1169 only picked the default for `lua -p`, from its figures (2 MB).
- **One pool per script, SRAM by default, PSRAM when asked** (user, 2026-12-07, §10.2, answer 8,
  after M4's figures). The pool is chosen when the script starts and every block of its state
  comes from it; a block the pool refuses fails, with no fallback to the other pool (§4.3). So
  `may_grow()` (`lua_mem.c:23-41`) checks one pool, the script's.
  - **By default** a script runs as today: its state in SRAM, under today's 128 KB limit and
    today's start and growth checks. `/var/lua/autorun.lua` starts the same way.
  - **`lua -p`** (PSRAM mode) starts a script with its state in PSRAM, under the PSRAM limit: for
    a task that needs more memory than SRAM's limit allows. It goes with every form that starts a
    script: `lua -p <file>`, `lua -p -e <code>`, `lua -p -b <file>`, and `lua -p` for the prompt.
    It is refused when the PSRAM pool has no room for `LUA_START_MIN`, and on a board without
    PSRAM (no silent fallback to SRAM: the script asked for the larger limit). While it runs,
    the rest of the system slows (§8.1, M4): that is the trade the person asking for it makes.
    `lua ps` shows which pool a running script's state is in. Built as `-p` in 2c (#1131).
- **Growth** checks the PSRAM pool's room instead of SRAM's reserve (`LUA_MEM_LOOK` stays).
- **Speed** is the risk: the garbage collector chases pointers, and M4 (§8.1) showed that pointer
  chasing in PSRAM on core 1 slows core 0's code about 10× in the worst case. M5 (§8.1) measured
  real scripts: 1.6 to 2.3× slower with the state in PSRAM, and core 0's bulk work about 1.5×
  slower beside a `-p` script than beside the same script in SRAM. The user merged `lua -p` as
  it is, opt-in (2026-12-08). The split considered here (the state in SRAM, only large strings
  and tables' arrays in PSRAM, with a size test inside `lua_Alloc`) is not built: PSRAM mode is
  chosen by whoever needs the room, and the default pays nothing.

## 7. Phases

Each phase is a PR (or two), reviewed by the Reviewer, board-tested on dev-3 and merged by its
owner. Every phase leaves the Pico 2 W's image behaving as before; its CI builds and host tests
cover that.

**Phase 0: measurements, alone** (user, 2026-12-06; built in #1113, results in §8.1). A small
test tool that runs the tests and prints the results on the console (§8); no allocator, no
caller moves. It uses fixed regions of PSRAM. Each measurement has a stop condition; the figures
go into this note (§8) and are reviewed before phase 1 starts.

**Phase 1: the pool and the API** (merged: 1a #1119, 1b #1120, 1c #1122). `hardware_psram`
linked for `plus2` with size detection (§2), the PSRAM allocator (§4.6), `heap_alloc_in` and
family, per-pool counters, `mem` and `sos.mem()` columns, the policy, the tag split of §4.5, the
`psram` health check (§9). No caller used `HEAP_BULK` in this phase, except the test commands.
Host tests and a fuzz target for the pool through the API. And the tunable limits below, for the
experiments of phases 2-5.

Phase 1 is three PRs:

- **1a, the pool:** TLSF in `lib/tlsf`, `core/psheap` (the pool, its lock, its setup at boot),
  `hardware_psram` for `plus2`, `heap_alloc_in` and family, the policy, the per-pool counters,
  the fallback count, the pool figures, host tests (`test_psheap`, `test_heaptag_psram`) and the
  fuzz target `psheap`. The `psram` tool takes its 7 MB from the pool as one block.
- **1b, what shows it:** `mem` and `sos.mem()` columns, the `HEAP_CERTS` split, the `psram`
  (boot) and `psram-march` (`health full`) checks, heap-sum's PSRAM half, `mem hold psram`, and
  `heap_alloc_from()` for what must use one pool only.
- **1c, the tunable limits** (`mem limit`), for phase 2's experiments: Lua's, the directory
  tables', tar's remembered paths and gzip's settings first (`core/memlimit.h`, the table in
  docs/development.md); the editor's, the pager's and the mail index's with phase 3, whose PRs
  move those.

Every block is aligned to 8 bytes, as newlib's are: TLSF alone gives 4 on a 32-bit build, so
`psheap` asks `tlsf_memalign()` for twice TLSF's alignment, which costs up to a header and an
alignment's slack per block. The host build (64-bit, TLSF aligns to 8, `psheap` to 16) runs
the same path.

**Tunable limits in test builds** (user, 2026-12-06). The limits are raised by experiment (§5),
so a test build lets them change without a rebuild or a reflash:

- `mem limit` lists each program's limit; `mem limit <program> <bytes>` sets one
  (`-DSOS_TEST_COMMANDS=ON` only). A release build keeps the compiled constants.
- **In RAM only:** never saved, no configuration field, no flash write. A reboot restores the
  defaults, so a forgotten experiment doesn't outlive the session.
- **Taken at the next start:** a running script, tar or gzip keeps the limit it started with
  (gzip takes it again for each file). The directory tables are a cache and take a new budget
  at once: tables over a lower one are freed, and a higher one lets a directory marked too big
  build again.
- **Between today's figure and a compiled ceiling.** Limits that size a fixed array
  (`DT_CHUNKS`'s 64 chunk pointers in the directory tables, tar's `SEEN_BLOCKS`) have the array
  sized for the ceiling in test builds. Lua's limit (`script_job.mem_limit`) and gzip's settings
  (`deflateInit2()`'s arguments) are already chosen per run.
- `mem` marks a changed limit (`limit: lua 524288 bytes (test; default 131072)`), so a
  measurement's output records the limits it ran under.

**Phase 2: the four big, simple moves** (merged: 2a #1125, 2b #1127, 2c #1131; the board run below
in §8.1, #1159: the `tar x` scenario with `mail sync`, the Lua benchmark and the forced history
erase). Lua's PSRAM mode, `lua -p` (§6), zlib (`gz.c`'s `zalloc` chooses `HEAP_BULK` for the window
and the deflate tables, by size), tar's remembered paths, the directory tables (with their pressure
moved to the PSRAM pool). About five call sites. Board run: the `tar x` scenario of §5 with three
SSH sessions and a TLS request, before and after; the Lua benchmark; `uptime`'s longest flash write
with a history sector erase forced during a PSRAM-heavy script (M3's case (c) already showed PSRAM
survives that; this checks it with the real users).

- **2a, inflate's window and tar's paths:** inflate's 32 KB window (`gz.c`'s blocks of
  `GZ_BULK_MIN`, 8 KB, and more, `files/gz.h`) and tar's remembered paths are `HEAP_BULK`;
  inflate's state stays fast, and **deflate stays fast entirely** (`gzw.c`'s own allocator; the
  measurements in §5 and #1125, the user's choice). The admission checks of `tar x`, gunzip/zcat,
  `man install` and `timectl zone install` count only what will land in SRAM (`gz_heap_sram()`,
  from `heap_bulk_sram()`, which counts a bulk part as SRAM's unless the pool's largest block
  holds it). Without a pool every bulk block falls back with the 64 KB reserve, the callers' own
  `HEAP_KEEP`, so the Pico 2 W behaves as before.
- **2b, the directory tables:** all of them in the PSRAM pool (`dirtable_board.c` picks the pool
  at start: `heap_alloc_from()`, no fallback, no reserve, the 16 KB margin kept in the pool) and
  deaf to SRAM's pressure (`dirtable_env_t.own_pool`), so an SRAM shortage no longer drops them
  (dir-table.md §3.5). The Pico 2 W keeps them in SRAM as before.
- **2c, `lua -p`:** a script's state in the PSRAM pool when asked (§6), under `MEMLIMIT_LUA_PSRAM`
  (`mem limit lua-psram`, 128 KB then; 2 MB since #1169). **The pool gets its own pressure** (§4.3):
  `heap_pressure_in()` and `heap_reclaim_in()` take a pool; a `lua -p` script refused PSRAM, or a
  start short of it, makes the tables in the pool give theirs back (`dirtable_pool_pressure()`,
  `_reclaim()`), and never touches SRAM's. Without it a script could be refused PSRAM held by the
  tables' cache. A script in PSRAM has no fallback, unlike every pool user before it, so
  `psram-march` (`health full`) now leaves the script's limit free and untested instead of taking
  the whole pool.
- **Later, with the user (#1170, closed as not planned: the tables go with FatFs):** the directory tables' budget on the Plus. Out of SRAM, the 32 KB
  `DT_BUDGET` no longer has SRAM's reason; `mem limit dirtable` measures a larger one (phase 5).

**Phase 3: mail (#1161); editor, pager, pipes and globs (#1162); certificates (#1163); chat and
detach rings (#1164).** One PR per area, moving only what §5 marks bulk: the structures that
embed a `FIL` or a read buffer wait for phase 4. #1160 (the secrets and DMA targets marked
`HEAP_INTERNAL`) came first, so each move is reviewed against declared neighbours.
Board run: `mail sync` with `tar x` running; the editor and pager on a large file; `| more` on a
large capture.

- **3a, mail** (merged, PR #1178): the folder list, the sync's
  targets' choice, `mail move`'s block and the reply head's strings are `HEAP_BULK` (§5). The sync's
  admission asks SRAM for its work state, the folder's state, `TLS_HEAP_NEEDED`, `MAIL_HEAP_KEEP`
  and the opening connections' share, plus the two bulk blocks only when the pool's largest free
  block can't hold both (`heap_bulk_sram()`, as `tar x` since #1125); `mail folders` and `mail move`
  gain the same check for their table and the connection after it, so that on a Pico 2 W, where
  every `HEAP_BULK` block falls back keeping the reserve, they refuse the runs `tls_admit()` refused
  before and say what was short rather than "out of memory". The sync's work state stayed internal:
  its targets file is read into it (§3.2), the split is #1166's. Host tests: `test_mail_cmd_psram`,
  the mail command tests over a pool.

- **3b, rings** (merged, PR #1180): the chat ring, the detached
  shells' output rings and cron's task runner are `HEAP_BULK` (§5); `HEAP_SHELL` stays one tag
  (§4.5). The chat ring's fallback is `heap_alloc_or_reclaim()`'s, as before. The detach ring's
  fallback takes SRAM as `heap_alloc()` did, reserve or not (`heap_alloc_bulk_unreserved()` since
  #1163): a detach is an SSH session's memory, and a refusal ends the dropped session's running
  work. Cron's runner keeps the reserve when it falls back, so on a Pico 2 W a task that
  `heap_zalloc()` let start with less than the reserve and its 5 KB free is now refused, logged and
  listed as refused (an unattended task has no claim on the room SSH and TLS count on). Host tests:
  `test_chat_psram`, `test_ssh_detach_psram` and `test_cron_psram`, those suites over a pool.

- **3c, pipes, captures and globs** (merged, PR #1181): `| more`'s
  capture, `watch`'s, a chain's pipe rings and the glob name lists are `HEAP_BULK` (§5). Each starts
  with an `_in` request, so it starts in the pool, grows there and fails in place when the pool
  can't grow it (§4.2), with the message a full SRAM gives ("[out of memory: the output is cut
  here]", "output over 32 KB for a pipe", "not enough free memory to expand ..."). A fallback keeps
  the reserve as `heap_alloc_or_reclaim()` did. The editor's text and the pager's window stayed
  internal here, as file call targets, and moved in phase 4 (#1167), but for a protected file's
  (§3.3); the editor's clipboard stays internal (§3.3). The filters' state
  (`pipe_stage_t`: `tail`'s lines and `grep`'s line go on to a `tee` or `>` file's `f_write`) and a
  chain's state stay fast. Host tests: `test_pipe_psram` and `test_shell_line_psram`, those suites
  over a pool.

- **3d, certificates** (built, PR pending; run on dev-3): the stored roots' file, the DER
  `certchain.c` parses from an old file, a PEM bundle's base64, and `tls roots add`'s job and
  question are `HEAP_BULK` (§5); keys and the TLS connections stay `HEAP_NET`, and nothing private
  was under `HEAP_CERTS`.
  - **The file layer allows it.** The roots file, and `tls roots add`'s stage and new file, are
    bulk: the card layer sends a PSRAM buffer through SRAM (ext4.md §5.3), so the file is one
    `fs_read()` into the pool. (Built while FatFs was still an option, behind a switch,
    `FS_BUFFERS_IN_PSRAM`, that kept them internal over FatFs; the switch went with phase 4,
    #1383.)
  - **Cost.** Every TLS connection reads the file, so this is paid per connection. With a 64 KB
    file (31 roots) on dev-3 over ext4 (2026-12-17), session setup took a median of 176.5 ms
    against main's 144 ms (10 connections each; main 708c2059, this PR c205f05a): +32 ms, nearly
    all of it the hash, parse and load reading PSRAM. The FatFs-era build of this PR, reading
    through a 512-byte chunk, measured 217 ms against 180 ms; a file of one root added about
    1 ms.
  - **Admission.** A connection's admission counts the file only when it will land in SRAM
    (`certstore_setup_cost()` through `heap_bulk_sram()`). So a pool that fills between admission
    and setup would send the file into SRAM nothing counted for it; before, admission counted the
    file, the roots loaded from it and the context beyond the other connections' share. With a pool,
    the file's fallback therefore keeps the reserve (`heap_alloc_in()`): refused, that load uses the
    built-in roots alone and logs it, as for an unreadable file. On a Pico 2 W, where admission
    counts all of it, the file is a plain `heap_alloc()` as before. `tls roots approve` and `tls
    roots add` read the file the same way, so with a full pool and SRAM short of the reserve they
    refuse with "out of memory" (nothing changed, nothing newly trusted) where a plain
    `heap_alloc()` would have taken the reserve.
  - **No reserve for the rest.** The other blocks took no reserve before they moved and are not
    admitted, so a fallback still takes none: `heap_alloc_bulk_unreserved()` is the pool, or else
    `heap_alloc()` with no pressure raised, and on a Pico 2 W just `heap_alloc()`. The stage and
    new file use it too where they are bulk.
  - **Host tests:** the helper's cases in `test_heaptag` and `test_heaptag_psram`;
    `test_certstore_psram` (with the file's refusal beside the reserve), `test_certchain_psram`
    and `test_certadd_psram` (a new suite, `test_certadd`, and its twin over a pool), those
    suites over a pool, the certstore and certadd ones with the file layer as over ext4.

**Phase 4: everything holding a file handle or a file call's buffer** (file jobs, tar's and
gzip's jobs, the mail and editor structures). Planned while FatFs was the file system, as a
split: M2 failed (§8.1), so each job's `FIL` and DMA buffer would have stayed in a fast block and
the rest moved.

*It moves whole* (the user, 2026-12-11, ext4.md §12, 9; started 2026-12-18 once FatFs was gone,
#1351). Under ext4 a file handle holds no buffer, and the card layer sends any buffer in the pool
through SRAM by its address (`files/bounce.c`, ext4.md §5.3), so no split is needed (#1165 closed
into #1168). Each block that holds file handles or is a file call's buffer takes the class
`FS_HEAP_FILES` (`fs/fs.h`): `HEAP_BULK` on the Plus 2 W, `HEAP_INTERNAL` on the Pico 2 W, where a
bulk request would keep the 64 KB reserve these blocks never kept. What stays:

- **Secrets** and blocks wiped before they are freed (§3.3), but for the decided exceptions.
- **Raw card transfers**: the card job's work block (`sd format`, `card_job.c`), `sd test`'s and
  `sd rbench`'s buffers, the read-ahead buffer and the card layer's own bounce buffer: the
  driver's DMA reaches them directly.
- **Small blocks** (a handle of 80 bytes, jobs under 2 KB): fast, not worth the pool (§5).
- **Per-byte state**: the checksums' and gzip's jobs, which hold the hash context and the coder's
  state: fast (§3.4, measured in §8.1).
- **The editor's and viewers' own structures** (`edit_t`, `fsedit_t`, `view_t`, `watch_t`): under
  4 KB each once FatFs's buffers went, and read on every key and redraw: fast. What they show
  moves: the editor's text (by path, §3.3) and the pager's window.

A job with an admission check counts only its SRAM part (`heap_bulk_sram()`), as 2a's did for
zlib's window. In order: mail (#1166, PR #1378, 2026-12-16); the file commands, tar's jobs and
the drafts block (#1168, PR #1428, 2026-12-18); the editor's text and the pager's window (#1167,
with what #1162 left, PR #1429, 2026-12-18).

**Phase 5: raised limits**, one decision at a time (§5's list), each with the user: Lua's PSRAM
limit (#1169, 2 MB, PR #1430), the directory tables' budget on the Plus (#1170, not planned),
tar's remembered paths (#1171); the editor's, the pager's and the mail caps follow their phase 3
moves. Judged for the last PR (2026-12-18), each measured on dev-3 before the user picked
(2026-12-19, §8.1):

- **tar's remembered paths** (#1171): the Plus 2 W gets a default of its own in `memlimit.h`
  (the Pico 2 W keeps 4,096, 32 KB of SRAM); its blocks are `HEAP_BULK`, in the pool. `extract.h`
  sizes its array of blocks for the board's default (a test build: for the ceiling, 65,536,
  128 pointers, 512 bytes of the job); a lookup searches every block, so the cost per entry
  grows with the count, which the measurement shows. Measured with a test build at 4,096,
  16,384 and 65,536, archives of that many files (`~/slop/psram-m2/p1171_tar.py`). *The user's
  pick:* **16,384** on the Plus 2 W (128 KB of PSRAM; no cost in time against 4,096). Past it the
  card is the limit, not tar: SOS's ext4 has an inode per 256 KB (`fs/ext4_format.c`), about
  30,000 files on an 8 GB card, and 65,536 empty files didn't fit on dev-3's.
- **The editor's text** (128 KB, `EDITOR_MAX_TEXT`): worth raising on the Plus 2 W, where a
  file's text is in the pool (#1167). Now a tunable limit, `mem limit edit` (16 KB to 2 MB) in a
  test build. The limit caps the largest file the editor accepts (and what is typed into it):
  an open takes the file's size plus at most 32 KB of typing room (fsedit.c), and the quit wipes
  that much, so a larger limit costs only when a larger file is opened. What grows with the file
  is the open, the find and the wipe: PR B measured +11 % on a 96 KB file's open and 14 ms on
  its quit. Measured with files of about 3/4 of 128 KB, 512 KB, 1 MB and 2 MB, and a protected
  file (in SRAM, `~/slop/psram-m2/p_editcap.py`). A mail reply's quote (96 KB) stays sized for
  128 KB.
  *The user's pick:* **128 KB**, as before. A save of a large file holds the main loop: it took
  0.8 s for 384 KB and 3.1 s for 1.5 MB, and from 768 KB the longest pass was the save's (1.7 s,
  3.1 s), the board frozen for it. A larger cap needs saves done in steps first. `mem limit edit` stays in test builds for that work.
- **The pager's window** (16 KB): not raised. It caps no file's size (the pager reads any size
  through it); a larger window makes each refill (G, g, a search) longer, and those already cost
  23-78 % in the pool (§8.1, phase 4).
- **The mail caps:** not raised here. A folder's cap is already the account's choice, 1 to 2,000
  (`MAIL_STATE_MAX`, P1); on the Plus 2 W the sync's SRAM ask no longer grows with it (phase 4),
  so 2,000 costs the pool only. Past 2,000 is a mail design question (the state file's size, a
  sync's batches), not a memory one.

Static data (`__uninitialized_psram`) is not planned: SOS's large static blocks are lwIP's pools
and driver state, which stay in SRAM.

## 8. Phase 0 measurements

Run on dev-3 (it has a card and an RTC since 2026-12-06), a Release image built with
`-DSOS_TEST_COMMANDS=ON`, the board reserved through the Reviewer. Each result recorded here with
the image's commit. Each measurement has a stop condition: on it, the run stops, the figures so
far are recorded, and nothing builds on them until the Reviewer and the user have seen them.

**The tool:** a test-build command (`-DSOS_TEST_COMMANDS=ON`, `plus2` only), `psram test
<m1|m2|m3|m4|all>`, that runs on the USB console and prints one line per figure. It lives in
SOS, not in a separate image like `tools/hwcheck/`, because M2 needs the SD driver and FatFs as
SOS configures them, M3 needs `flashop_run()` and the real stores, and M4 needs SSH and the main
loop. Its test build (`-DSOS_PSRAM_TEST=ON`) was the first image to link `hardware_psram`; since
phase 1a every `plus2` image does (§2), and the option only adds the command.

**M1. Speed.** Sequential read and write (memcpy SRAM→PSRAM, PSRAM→SRAM, PSRAM→PSRAM, 64 KB to
1 MB), random 4-byte reads over 1 MB and over 8 MB, through the cached and the uncached window;
SRAM's figures beside them. *Stop:* errors in a pattern check over the whole 8 MB.

**M2. DMA from the card**, on a **plain (unencrypted) card**, since an encrypted card's writes
never DMA from the caller's buffer (§3.2). Through files only, never raw sectors (raw writes would
corrupt the volume): a scratch file on the card, written and read in whole, sector-aligned
`f_write`/`f_read` calls so FatFs transfers straight to and from the buffer (1 to 64 sectors per
call), with the buffer in PSRAM against the same in SRAM, at the card's working clock. Then the
same with core 1 streaming PSRAM (a cache-thrashing loop) during the transfers. Count CRC errors,
timeouts, retries and the driver's DMA error reports; check the data read back against a pattern;
compare speeds. `sd rbench` (read-only, test builds) gives the SRAM baseline for reads.
*Stop:* any data mismatch, or a driver error that a retry doesn't clear. *Result decides §3.2:*
no errors under load and a speed within a few percent → DMA targets may be `HEAP_BULK`; any error
→ they stay `HEAP_INTERNAL`, and phase 4 splits them out (superseded: §7).

**M3. Flash writes.** Timed by the tool around each call (the JEDEC read isn't in `uptime`'s
figures, §3.1), 20 runs of each:
- a history page program (an NTS-floor-style record);
- a configuration save of a harmless setting (`hostname`, set to its own value);
- a history sector erase, forced by a test hook (the test build's `history_fill()` fills the
  sector, so the next record erases it);
- the JEDEC read (`flash_do_cmd()`, as board-plus2w.md §7 asks).

Each (a) with the cache clean, (b) right after writing at least 32 KB of PSRAM (twice the cache,
so most lines are dirty; the cache is shared with code fetches, so the dirty count is approximate),
(c) with core 1 writing PSRAM in a loop when the flash operation stops it. Then, after each: the
PSRAM pattern intact (core 1's writes included), the PSRAM set up again (a read and a write
after), the time the PSRAM's setup adds (the operation timed with and without `hardware_psram`
linked, on the same image otherwise), and a core-0 benchmark's speed in the 100 ms after a write
against before (the cache refilling). The tool also times `psram_reinitialize()` alone under the
same lockout, but that is all of `flash_start_xip()` and then chip select 1: an upper bound only,
about a flash command's fixed cost, not what the PSRAM adds. *Stop:* any PSRAM corruption or
failed setup, or the longest interrupts-off time growing by more than a few milliseconds.

**M4. The shared cache.** Core 0 benchmarks (a SHA-256 over an SRAM buffer, an SSH transfer's
throughput, `load`'s longest main-loop pass) alone, then with core 1 streaming PSRAM, then with
core 1 chasing pointers over 1 MB of PSRAM. *Stop:* `load`'s longest main-loop pass over
1 s, or the SSH session dropping. *Result:* how much a PSRAM-heavy script costs the rest of the
system; feeds §6.

**M5. Lua.** A benchmark set (string building, table inserts and lookups, a JSON round trip, a
GC-heavy allocation loop) with the state in SRAM and in PSRAM. Needs phase 1's allocator; run at
the start of phase 2, before Lua's move is merged. *Result:* Lua's PSRAM limit and whether the
split of §6 is needed. Since M4 (§8.1), M5 also measures core 0 meanwhile: M4's SHA-256 and SSH
echo figures while each benchmark runs, with the state in SRAM and then in PSRAM. Lua's code
is fetched from flash through the same cache in both, so the difference between the two is what
moving the state costs core 0. Run for 2c on 2026-12-08; results in §8.1.

### 8.1 Results (dev-3, 2026-12-07)

Image `638bda5a` (#1113; SOS v0.1.0-440-g638bda5a2d2f), Release with `-DSOS_TEST_COMMANDS=ON
-DSOS_PSRAM_TEST=ON`, dev-3 (RP2350B A4, 150 MHz, PSRAM timing `0x60242202`), console only. No
stop condition was met. Each measurement ran once; the figures are one board's, not averages
over boards.

**M1. Speed.** The pattern over all 8 MB checked: write 7,986 KB/s, read and check 16,309 KB/s.
Copies, the same at 64 KB, 256 KB and 1 MB to within 7 % (the 1 MB figure here):

| Copy | Cached | Uncached |
|---|---|---|
| SRAM → PSRAM | 9,247 KB/s | 31,327 KB/s |
| PSRAM → SRAM | 27,796 KB/s | 26,694 KB/s |
| PSRAM → PSRAM | 4,582 KB/s | 6,539 KB/s |
| SRAM → SRAM (for scale) | 251,720 KB/s | |

Random 4-byte reads: SRAM 186.7 ns; PSRAM cached 622.8 ns over 1 MB and 624.2 ns over 8 MB,
uncached 519.1 and 513.6 ns. What this means:

- PSRAM reads stream at about 27 MB/s either way, a ninth of SRAM.
- **Writes through the cached window are a third of the uncached speed.** The likely cause: a
  write miss fills the line from PSRAM first, and each line written goes back to PSRAM later.
  The memory of core 1's programs and scripts is cleared past it for that reason (`src/core/core1_clear.c`).
- A random read misses the cache either way, so it costs more cached (a whole line) than uncached
  (one word).
- For phase 1, the pool could hand out its blocks through the uncached window (`0x15000000`)
  for buffers that are written once and read in order: the cache would then hold only code.
  Phase 1 didn't measure it; #1172 did, with phase 4's file jobs: not worth it (§8.1, phase 4).

**M2. DMA from the card: stopped at the first 64-sector write from PSRAM.** Run 2026-12-07 on
dev-3's own card (SK64G, serial 0x89948154), formatted plain for the run (§10.2, answer 7), with
image `48991570` (Release, `-DSOS_TEST_COMMANDS=ON -DSOS_PSRAM_TEST=ON`). One run, one card. A
256 KB file written and read back per row, core 1 idle:

| Buffer | Sectors a call | Write | Read | Data | Driver errors |
|---|---|---|---|---|---|
| SRAM | 1 | 393 KB/s | 1,067 KB/s (last to first) | ok | none |
| SRAM | 8 | 2,209 KB/s | 2,056 KB/s | ok | none |
| SRAM | 64 | 2,272 KB/s | 2,370 KB/s | ok | none |
| PSRAM | 1 | 393 KB/s | 1,024 KB/s (last to first) | ok | none |
| PSRAM | 8 | 2,208 KB/s | 2,034 KB/s | ok | none |
| PSRAM | 64 | failed | not run | not checked | 16 command errors, 3 failed writes |

- **The first 64-sector (32 KB) write from a PSRAM buffer failed** after the driver's retries
  ("sd: writing 64 sectors at 13568 failed"). The single-sector writes after it failed too, and
  the card stopped answering and was unmounted. The tool stopped (*Stop:* a driver error that a
  retry doesn't clear); nothing was retried. The rows with core 1 streaming didn't run.
- **The card stayed unresponsive across a software reboot** ("could not put SD card in to SPI
  idle state"). It came back only after the user power-cycled the board, then read and formatted
  without errors. That a failed transfer can take the card down until a power cycle is a finding
  of its own, for the SD driver, apart from PSRAM: it doesn't show the card is faulty.
- 1 and 8 sectors a call from PSRAM matched SRAM's speed with no errors. **That was the size of
  the sample, not safety** (the second run, below): 512 block transfers a row, from a buffer
  core 0 had just filled, so most of it cached. In that state a transfer fails about once in
  several thousand; the 64-sector buffer is twice the cache, so it failed first.
- **Result for §3.2: DMA targets stay `HEAP_INTERNAL`.** Phase 4 is the split: each job's `FIL`
  and DMA buffer in a fast block, the rest in PSRAM. (Superseded: §7. Under ext4 the jobs move
  whole.)
- The card was re-encrypted afterwards (a new card id; its key kept offline) and its man pages,
  time zones and dev-3's trusted root restored. The format took the Gmail account and its synced
  mail on the card, as the user accepted (§10.2). **The card was plain for about an hour**
  (07:24-08:21 PST, most of it waiting for the power cycle). The log lines written then, and
  M2's test pattern, stay on the card's raw sectors until overwritten: `sd format` had no erase
  option then (#1116 added it).

**M2, the second run (#1173): a write from PSRAM fails at every size; reads into PSRAM didn't
fail once.** Run 2026-12-10 on dev-3 and the same card (SK64G, serial 0x89948154), formatted
plain for it on the user's word (no data on the board): exFAT, 128 KB clusters, SPI clock
25 MHz. Image: main at `2b3133c5` plus a test command, `psram row`, that is not merged (the
image reports `-dirty`), Release, `-DSOS_TEST_COMMANDS=ON -DSOS_PSRAM_TEST=ON`. `psram row`
runs one row of M2 at a chosen size and length, and counts the driver's block transfers by
wrapping its `spi_transfer_start()` and `spi_transfer_wait_complete()`: the driver reports a
transfer that didn't complete nowhere (`my_spi.c`'s debug lines aren't compiled in). One board,
one card, each row once. A block transfer is 512 bytes, one DMA.

*Writes on the card, core 1 idle, 1 MB a row.* SRAM, 1 and 8 sectors a call: written and read
back, 2,048 block transfers each, none failed. The first PSRAM row (1 sector a call, the buffer
just filled by core 0) failed at its 1,186th block transfer: "sd: writing 1 sectors at 15265
failed", the SPI's receive-overrun flag set, 3.5 ms against a mean of 0.2 ms. The on-card writes
stopped there (M2's stop condition). The card stayed mounted and answered afterwards: this was a
single-block write (CMD24), not the first run's CMD25 (#1118).

*The same transfers without the card* (`ptx`, `prx`: the driver's block transfer with the card's
chip select left high, so a failure can't reach the card). Transmit from the buffer, transfers
not completed of those tried:

| Core 1 | Buffer's state | SRAM, 8 sectors | PSRAM, 1 | PSRAM, 8 | PSRAM, 64 |
|---|---|---|---|---|---|
| Idle | just filled (cached) | 0 of 32,768 | 5 of 32,768 | 7 of 32,768 | 612 of 32,768 |
| Idle | cold | 0 of 8,192 | 6,606 of 8,192 | 1,304 of 8,192 | 165 of 8,192 |
| Streaming PSRAM | just filled | 0 of 32,768 | 22,585 of 32,768 | 31,539 of 32,768 | 31,978 of 32,768 |
| Streaming PSRAM | cold | not run | not run | 7,992 of 8,192 | not run |

"Cold": before each call core 0 writes 64 KB of other PSRAM, so none of the buffer is cached and
every cached line is dirty. Every transfer that didn't complete had the receive-overrun flag set
(SSPRIS 0x9), the TX channel finished and the RX channel 1 to 9 or more bytes short, sampled
2 ms after the start, before the driver's abort. Receive into a PSRAM buffer, the same rows
(1, 8 and 64 sectors; idle, cold and streaming): **0 of 270,336 not completed**, every sector
read 0xFF as an idle bus should.

*Reads on the card*, after a second format: a 32 MB file written from SRAM (2,306 KB/s) and
checked from SRAM, then read into the buffer and checked against the pattern:

| Core 1 | Sectors a call | Read | SRAM | PSRAM | PSRAM against SRAM | Block transfers into PSRAM, failed |
|---|---|---|---|---|---|---|
| Streaming PSRAM | 1 | 8 MB | 406 KB/s | 397 KB/s | -2 % | 16,384, 0 |
| Streaming PSRAM | 8 | 32 MB | 969 KB/s | 861 KB/s | -11 % | 65,536, 0 |
| Streaming PSRAM | 16 | 32 MB | 1,130 KB/s | 954 KB/s | -16 % | 65,536, 0 |
| Streaming PSRAM | 32 | 32 MB | 1,249 KB/s | 1,023 KB/s | -18 % | 65,536, 0 |
| Streaming PSRAM | 64 | 32 MB | 1,321 KB/s | 1,066 KB/s | -19 % | 65,536, 0 |
| Idle | 16 | 32 MB | 2,198 KB/s | 2,072 KB/s | -6 % | 65,536, 0 |
| Idle | 32 | 32 MB | 2,298 KB/s | 2,131 KB/s | -7 % | 65,536, 0 |
| Idle | 64 | 32 MB | 2,350 KB/s | 2,223 KB/s | -5 % | 65,536, 0 |
| Idle, cold | 8 | 8 MB | 1,536 KB/s | 1,445 KB/s | -6 % | 16,384, 0 |

Every row: data ok, no driver errors, no overrun. **491,520 block transfers (240 MB) into PSRAM,
none failed.**

- **The first run explained.** It was never the size. A TX DMA that reads PSRAM fails whenever
  its read misses the cache for long enough (§3.2 has the mechanism); a 32 KB buffer misses in
  every call, a cached 512-byte one rarely. The first run's 64-sector failure was this inside
  CMD25, and the card's lockup is what the driver did next (#1118; it now ends the abandoned
  block and stops the write, `lib/sdcard/SOS-CHANGES.md`).
- **Result for §3.2:** nothing a write can DMA from is in PSRAM, at any size: no bound on the
  transfer makes it safe. Phase 4's split stands (superseded: §7, the jobs move whole under
  ext4). A buffer that is only read into passed; whether
  it may be `HEAP_BULK` is for the user (§3.2).
- **What reading into PSRAM costs:** 5 to 7 % with core 1 idle, 2 to 19 % with core 1 streaming
  PSRAM, more at more sectors a call.
- **Not run:** a lower SPI clock (#1173 asked for one step down); writes from PSRAM on the card
  beyond the first failure, CMD25 included; 8 sectors cold with core 1 streaming on the card
  (without the card: 0 of 16,384); an encrypted card, whose multi-sector reads decrypt in the
  caller's buffer.
- **The volume was damaged after the first session, cause not established.** After the probes,
  `sd check` found the root directory without its allocation bitmap and up-case table entries,
  and `sd mount` failed ("no valid FAT volume"). What is known: the volume showed 60,899 MB free
  when formatted, 60,898 MB right after the failed write, and 60,876 MB after the next boot,
  before any probe ran, with no file in `/sys/tmp`. Candidates: the aftermath of the failed
  write (the driver sends a status command into a block it abandoned), or probe bytes reaching
  the card despite its chip select. The format for the second session took the evidence. That
  session (reads only, no probes, no writes from PSRAM) ended with `sd check` clean.
- The card is plain after the run and holds nothing: its man pages, time zones and trusted root
  went with the format.

**M3. Flash writes.** Each operation's longest interrupts-off time in a run, in microseconds,
over 20 runs (min / average / max). Case (a) cache clean, (b) 32 KB of PSRAM just written before
every flash operation, (c) core 1 writing PSRAM throughout:

| Operation | (a) clean | (b) dirty | (c) core 1 writing |
|---|---|---|---|
| History page program | 550 / 550 / 554 | 1,059 / 1,106 / 1,116 | 895 / 916 / 954 |
| Configuration save (one erase and program) | 44,648 / 46,910 / 48,977 | 46,930 / 47,939 / 49,810 | 46,658 / 48,062 / 50,564 |
| History erase (20 operations a run) | 41,813 / 43,808 / 45,679 | 43,594 / 45,110 / 45,834 | 43,313 / 44,787 / 46,494 |
| JEDEC read | 304 / 305 / 305 | 864 / 870 / 877 | 718 / 772 / 794 |
| PSRAM setup alone (upper bound) | 321 / 322 / 322 | 884 / 889 / 893 | 799 / 805 / 816 |

- The PSRAM held its data after every operation, core 1's writes included. The JEDEC ID read
  `ef4018` every time.
- **Dirty PSRAM lines cost about 0.55 ms, once per operation**: the clean at its start. Core 1's
  writes cost about 0.4 ms. Against a 44-50 ms erase that is within the run-to-run spread.
- The longest window is the erase, about 50 ms (`uptime` after the run: 50.5 ms). §3.1's "up to
  about 400 ms" stays as the worst case; dev-3's erases ran at about a tenth of it.
- The PSRAM's setup after each operation costs at most 0.32 ms, all of the XIP setup included.
  So the comparison with and without `hardware_psram` linked wasn't run: it could only show
  less.
- A 4 KB SHA-256 just after an operation took about 10 % longer than before it (1.81 → 2.00 ms),
  the cache refilling.

**M4. The shared cache.**

| Core 1 | Core 0 SHA-256 | SSH echo p50 / p99 / max | Echoes over 50 ms | Longest main-loop pass |
|---|---|---|---|---|
| Idle | 2,228 KB/s | 18.8 / 37 / 37 ms | 0 of 60 | 49 ms |
| Streaming 1 MB of PSRAM | 236 KB/s | 24.7 / 232 / 232 ms | 1 of 60 | 303 ms |
| Chasing pointers over 1 MB | 274 KB/s | 23.4 / 428 / 428 ms | 9 of 60 | 259 ms |

- No pass reached 1 s and no session dropped.
- **Core 0's flash-resident code runs about 10× slower while core 1 misses in PSRAM
  continuously.** Every miss either core makes waits behind the other's in the one cache and on
  the one QMI bus.
- These loads are the worst case: core 1 does nothing but PSRAM accesses.
- **AES slowed the same way** (measured 2026-12-30 on dev-4, chip A2, a Release image with the same loads
  and a decryption added to `psram test m4`, which isn't in the tree). Core 0 decrypting 16 KB from SRAM
  to SRAM, average of 8, and SHA-256 of 16 KB in the same run; 1 KB is 1,024 bytes:

  | Core 1 | AES-128-GCM | AES-256-GCM | SHA-256 |
  |---|---|---|---|
  | Idle | 2,530 KB/s | 2,140 KB/s | 3,161 KB/s |
  | Streaming 1 MB of PSRAM | 227 KB/s | 191 KB/s | 325 KB/s |
  | Chasing pointers over 1 MB | 216 KB/s | 182 KB/s | 322 KB/s |

  So AES took 11 to 12 times as long. Its code and its tables were both in flash. Code there is enough for such a
  factor: SHA-256's table is in SRAM, and it slows by 10. **Since then the work of
  GCM and XTS for each block runs from SRAM** on the Plus 2 W, and these loads no longer slow GCM's
  decryption and XTS over 16 KB: [code-placement.md](code-placement.md), section 2.
- The SSH throughput figure wasn't taken: no file on dev-3's card could be fetched without
  writing one, and the card holds the user's mail.

**What M4 means for Lua in PSRAM** (§6, §11):

- A script whose state is in PSRAM spends its garbage collection chasing pointers there. While it
  runs, core 0 slows by up to the M4 factor: SSH typing stays usable, but bulk work (TLS, zlib,
  transfers) slows with it.
- A real script interleaves PSRAM accesses with computation, so it should cost less than M4's
  loop. How much less, M5 measured: below.
- With these figures the user chose **SRAM as Lua's default** and a PSRAM mode with higher
  limits for the scripts that need them (§10.2, answer 8; §6). M5 measured what PSRAM mode costs.

**M5. Lua** (run 2026-12-08 for 2c, #1131, at head `567d7e0e`, Release images; dev-3, with dev-1
as the control; medians of 7 runs). The benchmark set with the state in SRAM and with `lua -p`:

| Benchmark | SRAM | PSRAM (`lua -p`) | |
|---|---|---|---|
| String building | 3.154 s | 4.966 s | 1.6× |
| Table inserts and lookups | 6.805 s | 12.186 s | 1.8× |
| JSON round trip | 1.875 s | 4.289 s | 2.3× |
| Allocation-heavy loop | 3.152 s | 6.253 s | 2.0× |

Core 0 meanwhile: `sha256sum` of a 1 MB file beside a looping script on core 1 (medians of 3):

| | dev-3 main | dev-3 2c | dev-1 main | dev-1 2c |
|---|---|---|---|---|
| Alone | 1.049 s | 1.045 s | 1.059 s | 1.052 s |
| Beside an SRAM script | 3.930 s | 3.576 s | 3.414 s | 2.719 s |
| Beside a `-p` script | | 5.296 s | | refused |

- Scripts run 1.6 to 2.3× slower with their state in PSRAM. The pointer-heavy work (tables, the
  JSON round trip) costs most, as §3.4 expected.
- Any busy script already slows core 0 about 3.5× on main; 2c doesn't change that. A `-p` script
  slows it about 1.5× more, about 5× against core 0 alone: well under M4's 10×, since a real
  script computes between its PSRAM accesses.
- Not taken: SSH echo and transfer beside each benchmark, and `load`'s longest pass. #1169 took
  the echo and the pass at each step of the limit (below).
- Four benchmarks back to back reach the 128 KB limit: lauxlib's buffer growth calls the
  allocator with no emergency collection (stock Lua 5.4); the benchmark's background loop
  collected between them. Nothing to do with the pool.
- **Decision (user, 2026-12-08):** merge `lua -p` as opt-in, SRAM the default (§10.2, answer 8,
  confirmed). The limit stayed 128 KB until #1169 measured larger ones (below): 2 MB since.

**The phase 2 scenario** (run 2026-12-10 for #1159; dev-3, Release images, over SSH only). §5's
`tar x` scenario: three SSH sessions open, one extracting a gzipped archive of 2,000 64-byte
files into one directory on the encrypted card, a second reading `mem` every 1.5 s, the third
asking for a TLS connection (`http head https://letsencrypt.org/`) and starting a Lua script
that makes one (`sos.http.get`) 20 s and 90 s in. Before: main at `ff7ecec1`, the commit before
2a (built against Lua 5.4.9, its own). After: main at `5a850e9a` (phase 2 and #1160 merged). One
run before, two after (the same in every figure but the peak, which depends on when a sample
falls); the figures are the samples' extremes, so a peak between two samples is missed. KB =
1024 bytes:

| | Before (`ff7ecec1`) | After (`5a850e9a`) |
|---|---|---|
| Three idle sessions, in use / largest free block | 168 KB / 204 KB | 168 KB / 208 KB |
| During the extraction alone, in use / largest free at its lowest | 256 KB / 88 KB | 196 KB / 107 KB |
| What the extraction added, SRAM | 88 KB: job 21, paths 16, zlib 39, directory tables 12 | 28 KB: job 21, zlib's state 7 |
| In PSRAM | 0 | 32 KB rising to 60 KB: window 32, paths up to 16, directory tables 12 |
| Largest free block / free in all, as the checks found them | 108 / 145 KB at 20 s; 88 / 126 KB and 54 / 93 KB at 90 s | 140 / 183 KB and 132 / 151 KB at 20 s |
| Peak with the TLS request and the script, in use / largest free / free in all | 338 / 36 / 42 KB | 283 / 76 / 96 KB |
| `http head` (TLS) at 20 s and 90 s | admitted, admitted | admitted (the extraction was over by 90 s) |
| Lua `sos.http.get` at 20 s and 90 s | admitted, admitted | admitted |
| Free beside the extraction alone, against `mail sync`'s check (171 KB at the default cap, 160 KB at the test account's 250) | 124 KB: would be refused | 183 KB: admitted, run with the account |
| Bulk requests that fell back to SRAM | | 0 |
| `tar x`, 2,000 files | 136 s | 82 s (not a speed figure: see below) |

- **60 KB of SRAM moved:** inflate's window, tar's paths and the directory tables, as 2a and 2b
  intended. The §5 estimate of 93 KB counted tar's job too, which waited for phase 4 (#1168).
- **Admission:** on this card and this archive the TLS request and the script were admitted on
  both images. The before image's second round found 88 KB and then 54 KB in one block, and at
  its peak 36 KB in one block and 42 KB free in all: below the 64 KB another connection needs
  (docs/system.md's table), so a third request then would have been refused. dev-1's 8,400-file
  run (#687) refused them. `mail sync` wasn't run (no account on dev-3): its row is arithmetic
  on the measured free figure.
- **The extraction times aren't comparable:** the before run's second probe round (a script on
  core 1, which slows core 0 about 3.5×, M5) fell inside its extraction; the after image's
  extraction was over before it. 2a measured the window's move at +2 % on a whole `tar x`.
- **The forced history erase during a `lua -p` script** (the same day, a test build of this
  commit): `health history-fill` on the console (221 test records), then a script that builds and
  checks 800 strings in a loop with its state in PSRAM (`mem`: lua 38 KB in SRAM, 102 KB in
  PSRAM), then `timectl set` on the console, whose history record erases the sector. `uptime`'s
  longest interrupts-off time went from 0.5 ms to 45.0 ms, within M3's range for an erase
  (41.8-46.5 ms); the script ran on to the end with every check passing (246 rounds), and
  `health run psram` found the pattern and the lists intact. M3's case (c) holds with the real
  users.
- **`mail sync` during the extraction** (the same day, the after image, once `tls roots add` on
  the console had approved the test server's root, GlobalSign Root CA, and the test account
  added with 250 messages kept, so its check is 160 KB): asked for at 20 s, it was admitted and
  downloaded the 250 messages while the extraction ran on. The heap peaked at 287 KB in use with
  49 KB in one block at its lowest; the mail row reached 72 KB, all SRAM (phase 3, #1161, moves
  33 KB of it). A sync of the same folder alone afterwards took 4 s. Before phase 2 the same sync
  would have been refused (124 KB free beside the extraction against 160 KB): arithmetic, the
  before image wasn't run with the account. The Lua benchmark is M5 above.
- **Aside:** a first attempt extracted 8,400 files, as dev-1's run did. On this card file
  creation and removal in a directory that large run at 1-3 files a second (a directory scan per
  name): the extraction was stopped after 40 min and the archive cut to 2,000 files, which
  extract at 24 a second (14 beside a running script).

**Phase 4 (#1168, 2026-12-18): the file jobs moved whole.** Release images, main `38e0d0b7`
against the branch `7c456ece` (every file job in the pool), over SSH with
`~/slop/psram-m2/p4a_perf.py`: 6 rounds of each command, medians in seconds. dev-3 ran main, the
branch and main again in one session, back to back (runs in separate sessions drifted up to
14 %, even on `rm -r`, which no change touched); main's figure is the two runs' mean. No bulk
request fell back to SRAM, and the heap's tag sums matched every round.

| Command | dev-3 main | dev-3 branch | dev-1 main | dev-1 branch |
|---|---|---|---|---|
| `tar x`, 300 small files (gzipped) | 12.92 | 13.78 (+6.6 %) | 98.10 | 98.14 |
| `tar c`, 300 files | 11.15 | 11.01 (−1.2 %) | 54.43 | 54.42 |
| `tar cz`, 300 files | 8.69 | 8.71 (+0.2 %) | 55.55 | 55.63 |
| `rm -r`, 300 files (control) | 5.79 | 5.70 (−1.6 %) | 43.85 | 43.85 |
| `cp`, 2 MB | 8.25 | 8.68 (+5.2 %) | 5.88 | 5.89 |
| `sha256sum`, 2 MB | 2.49 | **2.75 (+10.3 %)** | 2.30 | 2.30 |
| `cat \| sha256sum`, 2 MB | 4.24 | 4.54 (+7.1 %) | 3.62 | 3.65 |
| gzip, 256 KB | 1.45 | 1.58 (+8.5 %) | 1.41 | 1.45 |
| `zcat \| sha256sum`, 256 KB | 0.46 | **0.57 (+22.4 %)** | 0.41 | 0.41 |

dev-1 (Pico 2 W, no pool) is the control: the same as main within 3 %. On dev-3 the two
commands over the 10 % line hash or decode every byte with their job's state in the pool, so the
checksums' and gzip's jobs went back to SRAM (§3.4, §5); the rest stayed moved (the user,
2026-12-18).

*As merged* (`ebc4c2a6`, those two jobs in SRAM), dev-3 again in one session (main, the branch,
main), the same commands and rounds; smoke 114/114 on the branch and on main after:

| Command | dev-3 main | dev-3 branch |
|---|---|---|
| `tar x`, 300 small files (gzipped) | 12.91 | 13.84 (+7.2 %) |
| `tar c`, 300 files | 10.91 | 11.77 (+7.9 %) |
| `tar cz`, 300 files | 8.41 | 8.75 (+4.0 %) |
| `rm -r`, 300 files (control) | 5.89 | 6.07 (+3.0 %) |
| `cp`, 2 MB | 8.25 | 8.67 (+5.1 %) |
| `sha256sum`, 2 MB | 2.48 | 2.53 (+1.9 %) |
| `cat \| sha256sum`, 2 MB | 4.24 | 4.26 (+0.4 %) |
| gzip, 256 KB | 1.45 | 1.45 (−0.3 %) |
| `zcat \| sha256sum`, 256 KB | 0.46 | 0.46 (+0.2 %) |

Every command within 10 % of main: merged as PR #1428 (`10906e55`). The moved jobs cost up to
8 % on dev-3 (`tar c`), for up to 25 KB of SRAM each while they run.

*The uncached window (#1172)*, measured on the same branch with a test-only switch that handed
the files tag's pool blocks out through the uncached window (`0x15000000`), dev-3, 6 rounds, one
image with the window off and on:

| Command | off (cached) | on (uncached) |
|---|---|---|
| `tar x` | 12.85 | 12.83 |
| `tar c` | 10.31 | 10.46 |
| `cp`, 2 MB | 7.53 | 7.39 |
| `sha256sum`, 2 MB | 2.60 | 2.56 |
| `cat \| sha256sum`, 2 MB | 4.44 | 4.30 |
| gzip, 256 KB | 1.44 | 1.43 |
| `zcat \| sha256sum`, 256 KB | 0.55 | 0.63 |

Within 3 % but for `zcat | sha256sum`, 14 % slower uncached: the window mends nothing the moves
cost, so #1172 is closed as not worth it. A finding for any later use of it: a block must have its
cache lines cleaned and invalidated (`xip_cache_clean_range()`, `xip_cache_invalidate_range()`)
before it is used through the uncached window, or a dirty line left by the cached view (the
allocator's zeroing, the block's earlier owner) is written back later over what went straight to
the chip. The first try lacked it: `sha256sum` read a corrupted name, and dev-3 stopped
answering until it was flashed again.

**Phase 4 (#1167, 2026-12-18): the editor's text and the pager's window.** Release images, main
`10906e55` against the branch `86c64514` (the editor's text by path and every file's pager window
in the pool, but a protected file's), over SSH with `~/slop/psram-m2/p4b_edit.py`: dev-3 ran main,
the branch and main again in one session, 6 rounds, medians in seconds (main's figure the two
runs' mean). The editor on a 96 KB file in `/tmp`; the pager (`more`) on a 2 MB file.

| Operation | dev-3 main | dev-3 branch |
|---|---|---|
| `edit`: open, 96 KB | 0.260 | 0.289 (+11.4 %) |
| page down / page up | 0.151 / 0.150 | 0.156 / 0.155 (+3 %) |
| find, to the last line | 0.176 | 0.198 (+12.2 %) |
| Ctrl-L (redraw) | 0.151 | 0.158 (+4.7 %) |
| save, 96 KB | 0.313 | 0.330 (+5.2 %) |
| quit, 96 KB (the text wiped) | 0.006 | 0.020 (+14 ms) |
| `/var/conf` file (protected, SRAM on both): open / save / quit | 0.122 / 0.185 / 0.021 | 0.123 / 0.178 / 0.021 |
| `more`: open, 2 MB | 0.164 | 0.169 (+2.9 %) |
| `more`: `G` (the end) | 0.071 | 0.088 (+23 %) |
| `more`: `g` (the start) | 0.055 | 0.098 (+78 %) |
| `more`: search | 0.055 | 0.098 (+78 %) |
| `more`: space (a page) | 0.0043 | 0.0044 (+1.7 %) |
| `load`'s longest pass | ~314 ms | ~329 ms |

`mem`'s edit row while the 96 KB file is open: main 137,220 B of SRAM; the branch 6,152 B of
SRAM and 131,068 B of PSRAM (the 96 KB file plus its 32 KB of typing room, not the cap), so
about 128 KB of SRAM is free while a large file is edited. A
`/var/conf` file: 41,844 B of SRAM on both. dev-1 (Pico 2 W, no pool) as the control: the same
as main within 5 %. Smoke 114/114 on both boards. The page-at-a-time keys cost 2-5 %; what reads
the whole window (the editor's open and find, the pager's jumps and search, which refill its
16 KB window) costs 11-78 %, and the quit's wipe 14 ms. *The user's decision* (2026-12-18): merged
as it is, over the 10 % line, an explicit exception; the user watches the editor and pager in use
and reverts if it becomes an issue. Merged as PR #1429 (`8079471f`).

**Phase 5: `lua -p`'s default limit (#1169, 2026-12-18).** A Release image of PR #1430 (`ffdefe7d`,
`lua -m` built), dev-3 in one session with `~/slop/psram-m2/p1169_limit.py`:

- Each script fills half its limit with live 1 KB strings, then does a fixed amount of work
  (strings, tables, JSON, garbage) with a full collection after each part. The "once" form was
  run 4 rounds in alternating order; times are medians.
- Then, beside the same script looping in the background: core 0's `sha256sum` of 1 MB (3 runs),
  SSH echo (60 characters), `load`'s longest pass over the last whole minute, and `health run
  psram-march`.
- The pool before the run: 147,888 B in use of 8,388,600 B.

| | none | SRAM 128K (`lua`) | `-p -m 128K` | `-p -m 512K` | `-p -m 2M` | `-p -m 8M` |
|---|---|---|---|---|---|---|
| script, fixed work (s) | | 36.4 | 67.2 | 53.3 | 52.5 | 56.9 |
| live set / peak (KB) | | 45 / 127 | 47 / 127 | 193 / 511 | 755 / 1,840 | 3,425 / 4,741 |
| core 0 `sha256sum` 1 MB (s) | 1.26 | 4.78 | 5.72 | 6.07 | 6.01 | 5.99 |
| SSH echo p50 / p90 (ms) | 16.6 / 28.2 | 21.7 / 33.4 | 23.0 / 31.1 | 27.4 / 45.5 | 23.4 / 58.4 | 22.8 / 64.3 |
| `load`'s longest pass (ms) | 51 | 152 | 270 | 268 | 225 | 227 |
| `psram-march` | | PASS, 49.4 s | PASS, 53.5 s | PASS, 51.6 s | PASS, 4,428 of 7,258 KB, 37.2 s | SKIP, "3653 KB free, all kept for a Lua script's limit (8192 KB)" |

- **Script time:** at 128 KB a PSRAM script spends its time collecting garbage near its limit;
  from 512 KB up it takes 52-57 s.
- **Core 0 beside it:** the same at every PSRAM limit.
- **SSH echo:** p90 rose with the limit, but each figure is a single 60-character run.
- **What grows with the limit:** the PSRAM one script may hold. At 8 MB, while the script runs,
  the march tests nothing.
- **Checks:** no bulk request fell back to SRAM; heap-sum and the PSRAM walk passed. Smoke
  passed 114/114 on dev-3, and on dev-1 (no PSRAM) as the control, with its option checks.
- **Two faults in the measurement script, not the firmware:**
  - its "script outlived the march" check failed for the shorter limits: the 150 s loop ended
    normally during the 37-53 s march, and its log line shows it finished whole;
  - its `load` pattern missed the pass figure ("N ms max"), which was read from the transcript
    and the pattern fixed.

*The user's pick* (2026-12-18): **2 MB** as `lua -p`'s default (`MEMLIMIT_LUA_PSRAM_DEFAULT`, §10.3
answer 14). While no script runs, `psram-march` now keeps that 2 MB free and tests the rest.

**Phase 5: tar's remembered paths and the editor's text (#1171, PR #1432, 2026-12-19).** dev-3, a
Plus 2 W Release test build of PR #1432 (`f99ea1b3`, `-DSOS_TEST_COMMANDS=ON`: `mem limit tar`,
`mem limit edit`), its encrypted 7.7 GB ext4 card.

tar (`~/slop/psram-m2/p1171_tar.py`): `tar xzf` of an archive of N empty files in directories of
256, whose last entry repeats the one before; `mem`'s files row and `load` read over SSH every
60 s; `rm -r` of the tree after each.

| Entries, `mem limit tar` | `tar x` | files/s | longest pass | tar's PSRAM (files row) | `rm -r` |
|---|---|---|---|---|---|
| 4,096, 4,096 | 45.9 s | 89.3 | (under a minute: not read) | | 62 s |
| 16,384, 16,384 | 197.3 s | 83.1 | 824 ms | 148 KB | 271 s |
| 16,384, 4,096 (control) | 200.4 s | 81.8 | 799 ms | 58 KB | 268 s |
| 65,536, 65,536 | stopped at about 30,400 files: "the card is full" | | | 283 KB peak | 503 s (30,352 files) |

- **16,384 paths cost no time:** the same archive took 197 s remembering them all and 200 s
  remembering 4,096; the longest pass is the same. They cost 96 KB more of the pool (24 more
  4 KB blocks); the table's figures are `mem` readings taken every 60 s, so they show 90 KB of it.
- **The card is the ceiling:** SOS's ext4 has an inode per 256 KB (`fs/ext4_format.c`), 30,816 on
  dev-3's card, so 65,536 files can't be made, whatever tar remembers. A path costs 8 bytes; the
  card's file count is reached long before the pool matters.
- "too many names" came where expected in the 4,096 run and both 16,384 runs (at the limit
  itself, the directories tar makes are paths too, so the archive's end is past it); the 65,536
  run stopped at the card's file count before its limit. No bulk request fell back to SRAM;
  heap-sum passed.

The editor (`~/slop/psram-m2/p_editcap.py`; the opens timed again by `p_editopen.py`, to the
editor's status line): a file of 3/4 of each limit, in the pool; 3 rounds, medians.

| `mem limit edit`, file | open | find to the last line | save | quit (the wipe) | page down | `mem`'s editor row (PSRAM) | longest pass |
|---|---|---|---|---|---|---|---|
| 128 KB, 96 KB | 0.78 s | 0.19 s | 0.25 s | 21 ms | 158 ms | 131 KB | 662 ms |
| 512 KB, 384 KB | 1.14 s | 0.35 s | 0.79 s | 63 ms | 176 ms | 426 KB | 662 ms |
| 1 MB, 768 KB | 1.60 s | 0.56 s | 1.42 s | 118 ms | 200 ms | 819 KB | 1,735 ms |
| 2 MB, 1,536 KB | 2.53 s | 0.74 s | 3.08 s | 283 ms | 99 ms | 1,606 KB | 3,134 ms |

- A raised limit costs nothing for a small file: the open takes the file and its room, never the
  limit. A protected 96 KB file (in SRAM) was the same under every limit (open 0.26 s, save
  0.24 s).
- **The save is the cost:** 0.25 s for 96 KB, 0.8 s for 384 KB, 3.1 s for 1.5 MB. From 768 KB
  the longest pass is the save's (1.7 s, 3.1 s): SSH, the console and everything else wait that
  long. At 384 KB the longest pass stayed at the run's 662 ms.
- *The user's pick* (2026-12-19): **128 KB** stays; a larger cap needs the save done in steps.

**SFTP's large buffers (2026-12-24).** dev-3, Release images, main `7279891c` and the branch
`2ce58475`, flashed in turn twice; its encrypted ext4 card. A file of 1 MB and 333 bytes, put and
got back by an ordinary user, each compared. Speeds and "ssh work" (from `ssh`) are medians of 6
transfers with nothing else going on; the memory is from 4 more, with `mem` read over a second
session while they ran (KB = 1024 bytes):

| | main | in PSRAM |
|---|---|---|
| SRAM a session holds while it transfers | 70.9 KB | 22.8 KB |
| PSRAM it holds | 0 | 48.0 KB |
| ssh work, put | 1,975 ms | 2,487 ms (+26 %) |
| ssh work, get | 1,773 ms | 2,145 ms (+21 %) |
| Put | 359 KB/s | 318 KB/s |
| Get | 297 KB/s | 279 KB/s (within the spread between runs) |

- Beside a Lua script that keeps allocating in its PSRAM arena, one run each: put 134 and 126 KB/s,
  get 142 and 124 KB/s; ssh work 6.3 and 7.2 s, 5.5 and 6.2 s. A script slows both images far more
  than the move does. Beside five card copies: put 168 and 178 KB/s, get 84 and 79 KB/s.
- Clients killed 2.5 s into a put and 3.2 s into a get: SRAM and PSRAM back to where they were before.
- `mem` counted no bulk request that went to SRAM since the start, read once at the end of the
  branch's second round; `sd info`'s error counters stayed at zero throughout.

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
6. **Lua scripts' secrets in PSRAM** (§3.3, §6; raised in review, 2026-12-07): moving a script's
   state to PSRAM moves whatever secrets the script holds (tokens it builds into headers,
   passwords it reads). Accept that, as for card plaintext (answer 1); or keep a script's state in
   SRAM (then Lua gains nothing from PSRAM); or let a script choose (for example an option to
   `lua` that keeps it in SRAM)?
7. **A plain scratch card for M2** (§8.1, raised 2026-12-07): M2 needs an unencrypted card in
   dev-3 and was skipped on its encrypted one. Put in a scratch card for one run (and put dev-3's
   own card back after), or leave M2 for later? Until it runs, DMA targets stay in SRAM.
8. **Lua's default pool after M5** (§6, §8.1, raised 2026-12-07): M4 measured core 0 about 10×
   slower with core 1 missing in PSRAM continuously. When M5 has measured what real scripts cost,
   keep PSRAM as the default (answer 6), or make SRAM the default and PSRAM the option? Asked
   again with M5's figures (§8.1): SRAM stays the default (§10.2).

### 10.1 Answers (user, 2026-12-06)

1. Plaintext from encrypted cards in PSRAM: **accepted** (§3.3). PSRAM can't be encrypted.
2. The PSRAM allocator: **TLSF** (§4.6).
3. Limits: **by experiment**, for every program: each starts in PSRAM at today's figure and is
   raised in steps, measuring the cost at each (§5, §6).
4. The PSRAM reserve: **none**; per-program limits and SRAM's reserve on fallback cover it (§4.3).
5. Order: **phase 0 alone first**, with a small tool that runs the tests and prints the results on
   the console (§7, §8).
6. Lua scripts' secrets: the user's words, "I like the idea of letting a lua script being able
   to to run in ram", and then "Default to PSRAM and choose SRAM when invoking lua". So a
   script's state is in **PSRAM by default**, and **SRAM when `lua` is invoked to ask for it**
   (`lua -s`, §6). Replaced by answer 8.

### 10.2 Answers (user, 2026-12-07, after phase 0)

7. A plain card for M2: "I don't have an extra card but you are allowed to format the existing
   card in order to do it." So M2 runs on dev-3's own card, formatted plain for the run, and it is
   formatted encrypted again afterwards (§8.1).
8. Lua's default pool: "given that slow down i think sram as the default is best with a psram
   mode that offers higher memory limits for tasks that really need it." So a script's state is in
   **SRAM by default**, and **in PSRAM when `lua` is invoked in PSRAM mode** (`lua -p`, §6), with
   the higher PSRAM limit. This replaces answer 6. Confirmed after M5 (2026-12-08, §8.1): `lua -p`
   merged as opt-in, its limit 128 KB until #1169 (2 MB since, answer 14).

### 10.3 Answers (user, 2026-12-18, finishing the effort)

9. **Phase 4's hold** (2026-12-11, until ext4): lifted. FatFs is gone (#1351), so the jobs move
   whole (§7); #1165 (the split) was closed into #1168. `sd format`'s work block (the card job's)
   stays `HEAP_INTERNAL`: the driver's DMA transmits from it to raw sectors (§3.2). `fetch`'s job
   stays too: its URL may carry a token (§3.3).
10. **Drafts:** not a secret. `mail drafts`' work block goes to the pool and keeps its wipe (§3.3).
11. **A script's limit in a release image** (#1137): per run only, `lua -m <size>` (with `K` or
    `M`, 16 KB to 8 MB, with or without `-p`), which any user may pass; no saved setting;
    `/var/lua/autorun.lua` keeps the default. Cron entries are to take `lua -m` (and `-p`) too:
    cron accepted only `lua <file>` (`cron.c`'s `lua_line`), so #1137's change widened it to
    `lua [-p] [-m <size>] <file>` (§6). So #1169 picks only a sensible default for `lua -p`,
    from its figures.
12. **The uncached window** (#1172): measured with phase 4's file jobs, whose copy buffers are
    written once and read once; taken (for those buffers only) only if a move is clearly slower
    than main and the uncached window mends it, else closed with the figures (§8.1). *Outcome:*
    two moves were over 10 % slower (the checksums' and gzip's jobs) and the window didn't mend
    them: those jobs stay in SRAM (the user's choice) and #1172 is closed (§8.1, phase 4).
13. **The ext4 soak** (#1329), planned "after the PSRAM work": run overnight 2026-12-18/19 on
    dev-3, on PR #1432's test image; its result is ext4.md §9's (#1329).
14. **`lua -p`'s default limit** (#1169), from §8.1's figures: **2 MB** (2026-12-18). As fast as
    512 KB and 8 MB on every measure, 16 times the old room, and about 5 MB of the pool left for
    the rest and for `psram-march` to test.
15. **tar's remembered paths on the Plus 2 W** (#1171), from §8.1's figures: **16,384**
    (2026-12-19). No cost in time against 4,096, 128 KB of the pool; past it the card's file
    count is the limit.
16. **The editor's text** (PR #1432), from §8.1's figures: **128 KB stays** (2026-12-19). A save
    of a large file holds the main loop: 0.8 s for 384 KB, 3.1 s for 1.5 MB (the longest pass
    from 768 KB); a larger cap needs saves done in steps first.

## 11. Risks

- **A card write from a PSRAM buffer fails** (M2, §8.1: at any size, the SPI's receive FIFO
  overrunning while the DMA waits on PSRAM; inside a multi-block write it took the card down
  until a power cycle, #1118): file buffers stay in SRAM; phase 4 is a split of every file job.
  The gain from phases 2-3 doesn't depend on it. Reads into PSRAM passed (§3.2), which nothing
  relies on yet.
- **PSRAM slows the whole system** through the shared cache. M4 (§8.1) measured it: core 0's
  code about 10× slower while core 1 misses in PSRAM continuously, and SSH echo up to 428 ms.
  Bulk use is kept to streams. Lua's state is in SRAM by default (§10.2, answer 8); only PSRAM
  mode (`lua -p`) pays this cost: M5 (§8.1) measured scripts 1.6 to 2.3× slower and core 0 about
  1.5× slower beside one. #1169 sets that mode's limit.
- **A longer interrupts-off window at flash writes** (M3): about 50 ms for an erase on dev-3
  (§8.1; §3.1's "up to about 400 ms" is the worst case). Dirty lines added about 0.55 ms
  (§8.1), so the clean by address outside the window isn't needed now.
- **Two allocators to keep correct**: the second is host-tested and fuzzed through the same API
  the firmware uses, and walked by `health heap-walk`.
- **A secret slipping into a bulk buffer**: `HEAP_INTERNAL` at every secret's allocation, the
  `HEAP_NET` refusal of `HEAP_BULK` (§4.1), and the Reviewer's check of each migration PR against
  §3.3.
