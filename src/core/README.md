# core: log, configuration, watchdog, stack monitor, heap

The services every other subsystem uses.

## Log (`log.c`)

`log_msg(priority, fmt, ...)` stores each message in a 4 KB RAM ring, which `dmesg` shows in any
shell. If the message is important enough it's also printed on the console. Levels are the
syslog ones (`SOS_LOG_ERR` … `SOS_LOG_DEBUG`), with separate thresholds for the console
(default notice) and the history (default info). Lines are cut at 160 characters.

- **Facilities:** the priority is a facility OR-ed with a level, as in syslog:
  `log_msg(SOS_LOG_AUTH | SOS_LOG_NOTICE, ...)`. The facility is which log the message belongs
  to (#104), and each message belongs to exactly one:

  | Facility | What |
  |---|---|
  | `SOS_LOG_KERN` | boot, resets, faults, glitch detector, root secret / OTP, key sector, heap |
  | `SOS_LOG_AUTH` | console and SSH logins and connections, passwords, **every configuration change** (anything a person sets: `config:` messages, `log` levels, Wi-Fi keepalive), host key |
  | `SOS_LOG_DAEMON` | Wi-Fi, SSH server, NTS / SNTP / RTC, HTTPS / TLS, SD card, chat |
  | `SOS_LOG_USER` | Lua scripts, `logger` |
  | `SOS_LOG_NONE` (0) | not tagged yet: the last resort, ideally never used |

  Every caller names one; the text prefix (`wifi:`, `sd:`) names the subsystem and stays. The
  ring keeps it in each entry's first byte (`0x80 | facility | level`: text is printable ASCII,
  so the byte can't be mistaken for text or a newline), `log_history_next()` returns it, and
  `dmesg -f` filters on it. pico-sshd marks its login and connection messages with syslog's
  `LOG_AUTH`, which `ssh/sshd.c` maps to `SOS_LOG_AUTH`; the rest of its messages are daemon.
- **Rate limit for outside text:** `log_quota_t` lets at most N messages a second through and
  counts the rest, for sources a loop can drive: Lua scripts (`sos.log` and background output
  share one) and `logger`.

- **Input-line redraw:** before printing, the log hides the console's input line, and redraws
  it afterwards (`log_hooks_t.hide_input`/`show_input`), so a message never mangles what's
  being typed.
- **Held console:** while a full-screen program (the editor) runs on the console,
  `log_hooks_t.hold` returns true and `log_flush()` prints nothing. Messages wait in the history
  and are printed once it ends; if they overflowed the history meanwhile, the console says some
  were dropped. `log_pending()` says how many messages are waiting, so the program can say so. It
  reads a count per level kept as messages are added, dropped and shown: the lock is the
  interrupt disable, so it doesn't walk the history under it.
- **Interrupt context:** a message logged from an interrupt (lwIP, CYW43) is only stored;
  `log_flush()` in the main loop prints it. What is done in the interrupt is kept small: a
  message above the history level returns before it is formatted, and the others are formatted
  once. `log_vmsg_prefixed()` is for a caller that tags messages it passes on (the SSH
  server's go in as "sshd: ..."), so it needs no buffer or formatting pass of its own.
- **Deferred mode**, turned on once the main loop runs: every message waits for
  `log_flush()`, so log lines never land in the middle of a command's output.
- **Pure C:** all platform access goes through `log_hooks_t`, so it's unit tested on the host.

## Log files (`logfile.c`, `logfile_board.c`)

The log's messages also go to the SD card, one file per facility in `/sys/log` (`kern.log`,
`auth.log`, `daemon.log`, `user.log`, and `syslog` for facility 0), each message to one file.

- **A third cursor:** `log.c` keeps `written` beside `start` and `printed`. `log_file_next()`
  hands the writer the next entry (priority, time since boot parsed back from the stored
  `[    1.234] ` prefix, and the text without the level's tag); `log_file_lost()` counts the
  entries the history dropped before the writer took them.
- **Buffers:** `logfile_poll()` (main loop) takes entries into a 1 KB buffer per file, while
  every buffer has room for one more line, so a busy file can't make another lose lines. A
  buffer is written when it's nearly full, holds a warning or an error, or its oldest line is
  5 s old; at most two files a pass. Each write opens the file for appending, writes and closes
  (closing syncs), making `/sys/log` (and `/sys`) first if needed. Nothing stays open, so `sd unmount` and
  `sd format` are never blocked.
- **Times:** converted to UTC when written: the clock now, less the entry's age. Before the
  clock is set, `+<seconds since boot>`.
- **No card, a failed write:** with no card mounted the entries wait in the history and the
  drops are counted; the next mount writes them, with a `[log: N messages lost ...]` line in
  every file. A failed write stops the writer (one line in the history, which can't loop since
  it's stopped) until `files_card_last()` says the card was mounted again. A failure the
  `temporary` hook calls passing (memory short, the file busy, the card full) is
  tried again after `LOGFILE_RETRY_TEMP_MS` (5 s) with no mount, and repeats aren't logged: one
  warning when it pauses, one notice when writing works again (#194).
- **Mounting:** `logfile_start()` mounts the card once at boot, after the configuration (so an
  encrypted card opens). With no card mounted, `logfile_poll()` tries again every minute
  through `sdcard_mount_retry()`, which logs nothing on failure (the library's messages
  included), so a card put back is written to without anyone typing a command. It doesn't
  after `sd unmount` (the card may be on its way out), and nothing else mounts it then either,
  until `sd mount` (#766). Any mount, by a file command, `sd`, SFTP or Lua, starts the files.
- **Level:** `logfile_set_level()` takes what's waiting under the old level first, so the
  record of `log file err` (logged just before) isn't filtered out by the change it records.
- **Rotation:** every `log_rotate_days` days (setting; default 7) at `log_rotate_minute` after
  midnight UTC (default 00:00), counted from the day of the last rotation. Each file becomes
  `<name>.1`, replacing the previous one, and the new file starts with a "rotated" marker.
  The time of the last rotation is kept on the card in `/sys/log/.rotated` (Unix seconds),
  read once per mount: a reboot keeps the count, a rotation missed while the board was off
  happens at the first chance, and another card has its own. The first mount with the clock
  set starts the count without rotating; a kept time more than a day ahead (saved while the
  clock was wrong) starts it again. Nothing rotates by itself without the clock. A scheduled
  rotation happens before new messages are taken, so they go to the new files; `log rotate`
  (by hand) takes everything logged so far into the old ones first. A failed rename stops the
  files like a failed write.
- **The card side** (`logfile_fat.c`: append, rotate, `.rotated`) goes through the file layer
  (`src/fs`) as `FS_SYSTEM`: SOS's own files at fixed paths in the protected `/sys/log`. Its
  results are worded by `fs_strerror()`. The layer never writes the log, so the
  writer never runs inside a layer call. The readers' rule is the layer's (`fs_table_yield()`,
  `src/fs/README.md`); FatFs's link-time wraps in `fs/fat/logreaders.c` kept it until the FatFs
  backend went (docs/design/ext4.md §17, step 5).
- **Host tested** with the real `log.c` and a fake card (`tests/test_logfile.c`), and through the
  layer over its card in memory and over ext4 (`tests/test_logfile_fs.c` and its twin).

## Heap (`heap.c`)

`heap_info()` gives the heap's size, what's allocated and malloc's high-water mark (`mem` shows
them); `heap_free()` what's left, which TLS checks before opening a connection. The SDK wraps
malloc, calloc, realloc and free in a mutex so the two cores never allocate at once, but not
`mallinfo()`, which walks malloc's free lists. So `heap.c` also defines newlib's
`__malloc_lock()`/`__malloc_unlock()` (no-ops by default) with a recursive mutex: reading the
figures on core 0 can't race a Lua script allocating on core 1.

`meter.c` (pure C, host tested) keeps what a `time <line>` used (#1014): core 0's time inside the
line's own code, which the shell brackets with `meter_enter()` and `meter_leave()`, and core 1's for
a task that code started (`core1_start()` notes the line; the 10 ms sampler in `main.c` counts), the
card's sectors across that code, and the bytes `tls.c` takes and queues in it (#1015), and what
`heaptag.c` allocates and frees for it on either core (#1016). The
meters are a table of four, known by numbers that go stale when a meter is dropped, so nothing
points at one that is gone.

`heaptag.c` (pure C, host tested) says what the heap is used for. Features allocate with
`heap_alloc(tag, n)`, `heap_zalloc()`, `heap_realloc()` and `heap_release(tag, p)` instead of
malloc and free, and each tag (`ssh/tls`, `lua`, `editor`, `files`, `http`, `time`) keeps what it
holds now and its peak; `mem` lists them. Notes:

- **No per-block cost:** a block counts at its `malloc_usable_size()`, so releasing needs no size
  and no header. The price is that a block must be released under the tag it was allocated with.
- **`ssh/tls` is one tag:** wolfSSL's allocator hooks (`tls.c`) don't say who is asking, so SSH
  sessions, TLS connections and every other wolfCrypt allocation share it.
- **`certs`** is the TLS roots' file and DER and `tls roots add`: public data, kept apart from
  `ssh/tls` so it can move to PSRAM (docs/design/psram.md §4.5).
- **Two pools on a Pico Plus 2 W** (docs/design/psram.md §4): a block is in the heap or the PSRAM
  pool (`core/psheap.c`, TLSF), told apart by the pool's bounds; each tag counts both, and `mem`
  shows them in two columns. `heap_alloc_in(tag, HEAP_BULK, n)` asks for PSRAM.
- **`other` in `mem`** is the heap in use minus the tags: code that calls malloc directly (the
  SDK, the SD card and Wi-Fi drivers) plus malloc's bookkeeping per block.
- **New code** should allocate through a tag, adding one to `heap_tag_t` if none fits.

## The core 1 runner (`core1.c`)

Core 1's one owner, whatever it runs (docs/design/card-jobs.md §3): Lua (`lua/lua_core1.c`'s
`lua_kind`) and `psram test` today, card jobs next. A task kind is a `core1_kind_t` (a name, an
entry that runs on core 1, the stack it needs, whether it may be reset); `core1_start()` launches
core 1 on its 32 KB stack (`HEAP_CORE1`) if it is parked, waits for it to accept flash lockouts,
and hands it the task. A task's memory is the runner's too (`core1_mem.c`): its client takes
core 1's stack first (`core1_stack_take()`), so that what it then asks of the heap is what is left,
and the memory with `core1_memory_take()`, both before the start (an SRAM block shared with core 0 and an arena, aligned for
the MPU), and `core1_end()` frees it. Core 1 runs the entry from the runner's loop; when it returns, the task is
`CORE1_DONE` and core 0's loop is woken; the client collects it and calls `core1_end()`. One task
at a time: `core1_start()` refuses with "core 1 is running <name>". The stop flag, the heartbeat
and the wait marks are `core1_task`'s, shared by every kind. `core1_poll()`, from the main loop,
parks core 1 (held in reset, the stack given back) 30 s after the last task ended. Core 1 is
reset only while idle in the runner's loop, or in a task whose kind says `resettable` (it holds
no lock): a reset elsewhere could leave malloc's or the SD driver's mutex held (§3.1). The
`core1` health check's reads are here too.

## Crypto heap (`cryptoheap.c`)

Every allocation wolfSSL, wolfCrypt and wolfSSH make goes through counting allocators
(`wolfSSL_SetAllocators()`), under `HEAP_NET`. Not only TLS's: sealing, the boot known-answer
tests, `sos.hash` and making the host key use them too, so `cryptoheap_init()` runs in every
build, in `main()` before `wolfCrypt_Init()` (moved out of `tls.c`, #286,
[docs/design/build-features.md](../../docs/design/build-features.md) §4.2).
`cryptoheap_in_use()` is what the libraries hold now, kept apart from `HEAP_NET`'s counter,
which also counts SOS's own SSH and TLS blocks (certificates are `HEAP_CERTS`'s). One watcher
(`cryptoheap_watch()`) is told the total after each allocation: `tls.c` keeps each
connection's peak with it.

## Configuration

Two layers:

- **`config.c`, the record format (pure C, host tested).** `sos_config_t` holds the
  settings: up to 5 Wi-Fi networks (`wifi[0]` first), hostname, the users (root, uid 0, is
  implicit; up to 7 others with uids from 1000 that are never reused, `next_uid`), up to 8
  groups (names, gids from the same counter, up to 7 members: `config_group_add()` and the
  others), up to 8 trusted keys each listed for one or more users, the NTS settings, the approved root-certificate hash, the console password's verifier, the time zone,
  the calibrations, and so on. It also has the checks and parsers for each field, such as
  `config_key_parse()` for an `authorized_keys` line, `config_user_add()`/`config_user_remove()`
  and `config_key_add()`/`config_key_remove_user()` for the users and the keys' lists of them,
  and `config_key_listed()` for "is this key listed for this user". A stored user or key that
  breaks a rule is dropped by itself (`config_load_dropped()` counts them for the boot log).
  - **A/B slots:** a record goes into one of two flash slots, with a sequence number and a CRC.
    Each save goes to the slot that doesn't hold the current record, so a power cut mid-save
    leaves the previous version.
  - **Format 3** (`config.c`; design in [docs/design/config-format.md](../../docs/design/config-format.md),
    #351): a 36-byte header (`record_header_t`: magic `SOSC`, format 3, flags (`FLAG_SEALED`),
    sequence number, `schema`, `min_schema`, payload length, `writer` (8 characters of the
    saving firmware's commit), `saved_at` (UTC seconds, 0 without a clock), CRC), then the
    payload. The header up to the CRC is the associated data of a sealed payload, so a payload
    can't be moved under another sequence number or schema. Every format keeps its number at
    offset 4 (`CONFIG_FORMAT_OFFSET`), which is how a reader tells format 3 from the legacy
    formats 1 (plain) and 2 (sealed). `_Static_assert`s pin the header's layout.
  - **Schemas:** `schema` says what the fields mean, `min_schema` the oldest schema a reader
    must understand to use the record. This firmware writes `CONFIG_SCHEMA` (12) with
    `CONFIG_SCHEMA_MIN_WRITE` (11). Schema 11 on, the payload is a list of
    `tag | length | value` fields (`config_tlv.c`, table `config_tlv_fields[]`; the tag numbers
    are part of the format and written down in the design note's §4.1). A tag's top bits say where it may be stored: `CONFIG_TAG_SECRET`
    only sealed, `CONFIG_TAG_PROVISION` only plain; a field of the wrong kind is dropped on
    load and never written. In a field record a value out of bounds loads as its default
    (`CONFIG_REPAIRED_FIELDS`) and the rest as stored.
  - **Older schemas** load through `migrate()`, one `case N:` per step from schema N to N + 1,
    and `settings.c` saves the record again at boot when `config_needs_upgrade()` says so,
    leaving the old record in the other slot (a plain one is erased once the configuration is
    stored sealed). The first schema read is 11: since stage 5 of #351 the raw records
    (format 3 schema 10, the struct's bytes, and the legacy formats 1 and 2) are bad headers,
    never loaded; the slot info still reports a legacy header's format, length and sequence
    number.
  - **Newer schemas, and the downgrade guard:** a record whose `schema` is above
    `CONFIG_SCHEMA` loads if its `min_schema` is at most `CONFIG_SCHEMA`; the fields this
    firmware has no entry for are kept in `sos_config_t.carry` and written back with every
    save. Otherwise (a higher `min_schema`, an unknown flag, a value this firmware would
    have to repair, a field list it can't hold, such as more keys or networks than it has room
    for, or unknown fields that don't fit in `carry[]`, 1 KB) the slot is `CONFIG_SLOT_NEWER`: not loaded, and never written over except
    by `config_erase()` (`config reset`). A save goes to the other slot, even over the record in
    use there, and with both slots newer it is refused (`config_newer_present()` says why).
    The upgrade save at boot is skipped when the other slot is newer, since it would replace
    the only copy older images can read. Test builds with `-DSOS_TEST_CONFIG_SCHEMA_BUMP=ON`
    write schema 14 (min 14), to put a board in this state without an older image (#372).
  - **Sealed or plain:** the header's `FLAG_SEALED`. A sealed payload is a nonce, the
    ciphertext and a tag. `config.c` seals through `sealer_t` (`sealer.h`) and has no
    cryptography in it: the device plugs in AES-256-GCM (`seal.c`), the tests a fake, the
    provisioning tool nothing (it writes plain records).
  - **`config_priv.h`** is what `config.c` and `config_tlv.c` share (magic, format numbers,
    the field table's types); other code uses `config.h`.
  - **A plain record on a board that seals** loads, and the next save (which `settings.c` does
    at once) stores it sealed and erases the slot that held it, checking that it reads blank.
    If power is lost in between, the next boot does it again.
  - **Plain before sealed:** a plain record comes before a sealed one whatever their sequence
    numbers. A plain record next to a sealed one was written after the sealing, by older
    firmware after a downgrade (which numbers from 1 again) or by provisioning, so it's the
    configuration the user set last. The sealed save that follows is numbered above both.
    `config_scrub_plain()` erases only what has a plain record's header and doesn't load
    (damaged), next to the sealed configuration; a plain record from newer firmware
    (`CONFIG_SLOT_NEWER`) is left alone, by it and by the erase after sealing. It recognises an
    old format 1 plain header too, which may hold a password, though such a record is never
    loaded.
  - **What each slot holds** (`config_slot_info()`, for the `config` health check and
    `health state-dump`): its kind (empty, junk, bad header, bad CRC, refused plain, doesn't
    open, out of bounds, plain, sealed, newer firmware), and from the header the format,
    sealed, length, schema and min_schema, writer, saved_at and sequence number, never its
    contents. Loading and slot info both go through `slot_inspect()`; `stored_kind()` maps a
    kind to `CONFIG_STORED_*`, and `config_in_use()` picks the slot loading takes by the same
    rule.
  - **A console-only board** (`refuse_plain`, set by `settings_init()` from `consoleonly.c`)
    doesn't see plain records at all: they take no part in choosing the newest record, so a planted one can't hide the sealed
    configuration.
  - **The owner secret** (`owner_secret`) ties the board's encrypted SD cards to this
    configuration (`files/cardkey.h`). It exists only in sealed records: its tag is
    `CONFIG_TAG_SECRET`, so decoding drops it from a plain record and the encoder never writes
    it in one, so a configuration that
    arrives plain (provisioning, older firmware) can't carry or plant one. `settings.c` saves
    through `config_save_new_owner()`, which makes one when the configuration has none and keeps
    it only once the record holding it is stored (#394): `cfg` never holds an owner secret that
    isn't saved. `config reset` destroys it.
  - **The console password** is stored as a verifier (`console_iterations`, `console_salt`,
    `console_verifier`; `pwverify.c`, pure C over wolfCrypt, host tested): PBKDF2-HMAC-SHA256
    of the password, then HMAC-SHA256 under `KEYPROV_CONSOLE_PASSWORD`. Like the owner secret
    it exists only in sealed records. The other way round, `console_password` exists only in a
    plain record: the provisioning tool puts the password to set there, `settings.c` turns it
    into the verifier before sealing, and it's never written sealed (its tag is
    `CONFIG_TAG_PROVISION`). In a field record the three verifier fields go together: if they
    don't match, the record is refused.
  - **A sealed record that doesn't open** (another root secret, or changed) counts as no
    record. It isn't erased automatically; the log says it's there
    (`config_sealed_unopened()`). Later saves take its slot in their turn.
  - **Storage interface:** flash is reached through `config_store_t`, which the tests replace
    with a fake flash that can fail or lose power mid-write.
- **`settings.c`, the live configuration on the device.** `settings()` returns it, to
  read. `settings_change()` is the one way to change it: a function edits a copy, which is checked
  and written to flash, and only then in use. If anything fails, nothing has changed.
  `settings_set(field, value)` is the short form for one field. `settings_take_away()` is for
  turning off and removing, which hold until the restart even if they can't be saved.
  - **Where it lives:** the two slots are the flash sectors just below the SSH host key:
    `… firmware … | root secret | slot A | slot B | key sector |` (end of flash).
  - **Nothing saved** (a new board, after `config reset`, records this firmware can't read,
    or a record from newer firmware, which logs its own error): the configuration is `config_defaults()`, with no network and no trusted keys. The
    firmware carries no configuration of its own.
  - **Provisioning:** `tools/provision.sh` (`ninja provision`) builds a record on the host
    with `config.c` itself (`tools/host/mkconfig.c`) and loads it into slot A with `picotool`,
    erasing slot B. The device validates it like any saved record when it boots, and seals it.
  - **The seal key** (`KEYPROV_CONFIG_SEAL`) is derived in `settings_init()`, before the key
    provider locks, and kept in RAM by `settings.c` while the board runs: every save needs it.
    Without a usable root secret a sealed configuration can't be read and nothing can be
    saved; the log says so.
  - **Flash writes** go through `flashop_run()` (see "Flash writes" below), which pauses
    core 1 (Lua) and holds interrupts off while flash is busy.

Only root may change the configuration (the console, or `ssh root@<host>`); see
`shell_require_root()` in `shell/rights.c`. What stays on the serial console whoever the user is:
`shell_require_console()`, `shell_refuse_console()`.

## Feature settings (`featrec.c`, `featstore.c`)

Settings of single features (WireGuard first), in a record of their own because the
configuration's is full ([wireguard.md](../../docs/design/wireguard.md) §5.5).

- **`featrec.c`, the format (pure C, host tested):** a list of `tag | length | value` fields,
  always sealed, in two slots, the eighth and ninth sectors from the end. A save goes to the slot
  not in use. A list with no field left is saved as one field without a value
  (`FEATREC_NOTHING`), which a load takes out. Every feature's tags are in `featrec.h`.
- **`featstore.c`, this board's side:** the key, made from the root secret and the owner secret, so
  `config reset` or a new owner ends it. A feature reads its fields with `featstore_read()` and
  changes them with `featstore_change()`, which keeps everyone else's and never saves over a
  record it couldn't read for want of memory. Both are in every build, so a build without a
  feature keeps its fields.
- **`flashslot.c`** rewrites one record's sector, for these and the configuration.

## The next settings record (`setrec.c`)

Not in use yet. How a settings record will be stored ([settings-store.md](../../docs/design/settings-store.md)
§5): a list of fields in two identical copies of a sector, sealed, with a CRC. A save checks each
copy after writing it, and writes the bad or older one first. `setrec_load()` tells "never saved",
"damaged", "from newer firmware" and "couldn't be tried now" apart; `setrec_repair()` brings the
copies together again. Pure C, host tested (`tests/test_setrec.c`, `tests/fuzz/fuzz_setrec.c`).

What a record holds is a table (`settab.c`): a row for each setting says where it is in memory, how
it is stored, its bounds, and whether it is secret. `setrecords.c` has the tables of the identity and
the system record, `src/net/net_settings.c` that of the network. A record that can't be taken exactly
is "newer" or "damaged"; nothing in it is left out or put right silently. To add a setting: a field
in the struct, a row with the next free tag, the new longest form, and the seeds.

## Root secret and key provider (`rootsecret.c`, `rootflash.c`, `keyprov.c`)

The base for protecting what the board stores (issue #64). The saved configuration and the SSH
host key are sealed under keys from it (`seal.c`: AES-256-GCM, a random nonce per seal, the
record's header as associated data). The key for encrypted SD cards comes from it too, together
with the configuration's owner secret (`files/cardkey.c`).

- **Root secret:** 32 random bytes, made from the TRNG at the first boot. Every other key is
  derived from it. On an open board (no secure boot) it's kept in flash, which protects nothing
  from someone who has the board; it's there so the same code and formats run as on a secured
  board, where it will be in OTP memory.
  - **Its own sector,** the fourth from the end of flash, below configuration slot A
    (`rootflash.c`). Not a page of the key sector: firmware from before the root secret rewrites
    that sector with only the pages it knows whenever it makes a host key, which would erase it.
    Flashing, provisioning and `config reset` don't touch the sector.
  - **The record** (`rootsecret.c`, pure C, host tested): magic `SOSR`, version 1, the secret,
    an FNV-1a check. The sector holds it twice, in its first two flash pages, so one damaged
    page doesn't lose everything derived from the secret; either valid copy is used, and a
    damaged one is reported (`rootsecret`, the log).
  - **Making it** programs page 1 and then page 0, without erasing: blank pages need no erase,
    and the rest of the sector is never touched. A secret is used only once page 0 holds it, so
    a first write cut off by a power loss (page 0 still blank) is finished or started over at
    the next boot, since nothing can have been stored under it.
  - **Never replaced automatically** otherwise: when page 0 isn't blank and there's no valid
    copy (damaged, or a record from newer firmware), or the two copies hold different secrets,
    the board has no keys, the log and `rootsecret` say so, and `rootsecret forget` on the
    console erases the sector. Only `rootflash.c` can read the secret out
    (`rootsecret_priv.h`).
- **Key provider** (`keyprov.c`, pure C over wolfCrypt, host tested):
  `keyprov_derive(purpose, out)` gives the 32-byte key for a purpose, HKDF-SHA256 of the root
  secret with a fixed label per purpose as the info and no salt. Callers never see the root
  secret, and can't supply any part of a label.
  - **Derive at boot, then lock:** `main.c` calls `keyprov_lock()` once boot is done, after
    which every derivation fails until reset. On an open board that's a flag; on a secured board
    the backend will also lock the OTP page. So a key can't depend on anything known only at
    run time: such a key is made by its user in a second step from a base key derived here.
  - **The labels are part of the stored formats.** The tests pin each purpose's key for a known
    root secret; changing a label would lock everything sealed under it.

## The root secret in OTP, and choosing its source (`roototp.c`, `rootsource.c`)

On a secured board the root secret is in one-time-programmable memory instead of flash. This
firmware reads it there; a separate image, used once per board, writes it.

- **Where:** OTP pages 4, 5 and 6, tried in order (page 3 holds SOS's own flags). In a page:
  the 32-byte secret in rows 0 to 15, a 4-byte check over it in rows 16 and 17
  (HMAC-SHA256 keyed with the secret), the marker 0xa55a in row 18, written last, and the
  complement of the secret's raw rows in rows 32 to 47 against imaging the chip.
- **What a page is:** blank; complete (the marker row reads 0xa55a); spent (something written,
  the marker row still blank: a burn that stopped, skipped for good); damaged (the marker row
  holds something else); or unreadable. The first page that isn't spent decides, and a
  damaged or unreadable one means no secret, not "try the next".
- **Locks:** a spent page holds 32 bytes and no marker. If the USB bootloader could write it,
  someone with a cable could add the check and the marker and make it the board's root
  secret, one they know. So every list page up to the secret's must be locked against the
  bootloader's writes (the burn image does it). The firmware reads those lock words at boot:
  an open board warns, a console-only board refuses the secret.
- **Reading it:** what a page holds is decided with reads that can't fault. The secret itself
  is read through the chip's guarded alias, which faults instead of returning a wrong value,
  and then verified against its check. A complete page that fails its check is not a secret
  and nothing replaces it.
- **Which source** (`roototp_choose`, in `rootsource_init()` at boot): OTP if a secret is
  there; otherwise **nothing on a console-only board**, whose flash is never read for a root
  secret nor given one (anyone with a cable could write a root secret there with a
  configuration sealed under it); otherwise the flash record of an open board, as before. An
  open board whose OTP pages can't be read or hold a damaged secret also gets nothing, said
  plainly, instead of quietly making a new flash secret.
- **Locked after boot:** with the secret in OTP, `keyprov_lock()` sets the chip's soft lock for
  the page (a register, until the next reset; not a write to OTP) and checks that the page
  then reads as unreadable.
- `roototp.c` has no hardware in it and is unit tested on the host. No board has a secret in
  OTP yet: on the board only the paths with blank pages have run.

## The burn image (`rootburn.c`, `rootburn_board.c`)

Writing a board's root secret into OTP is permanent and is not something everyday firmware can
do: the code is compiled only with `-DSOS_BURN_IMAGE=ON`, into an image flashed for that one
job (`docs/security/design.md`, "Writing it"). `rootburn_board.c` refuses to compile otherwise.

- **`rootsecret burn`** (console only): asks for the board's serial, then a typed word, then
  waits for the BOOTSEL button to be held. `rootsecret burn plan` says which page it would
  use and writes nothing. `rootsecret burn rehearse` stops on purpose before the secret is
  complete, spending one page, to try the interrupted case.
- **The order** (`rootburn_run`): lock earlier spent pages; take 32 random bytes; write them a
  row at a time with read-back; write the chaff; write the check; read everything back and
  verify; write the marker last; lock the page. A failure after something was written leaves
  a spent page with no marker, locked, and the next run uses the next page.
- **A page that still reads blank is never locked.** If the first write fails and nothing
  landed, the page stays blank and unlocked and is the next run's page. A locked blank page
  could be neither written nor passed over, and would block all three pages for good.
  (`roototp.c` passes over a blank page the firmware can't write, should one ever exist.)
- **Stopping:** a run that ends in an error (other than nobody holding the button) makes the
  image refuse further runs until a restart, and says to find the cause first. A run on a
  board that already has its secret only locks pages an earlier run couldn't.
- **Nothing resets the board mid-burn:** the watchdog is fed before every write and the
  software glitch detector is off for the duration.
- **The only place OTP is programmed** is `program()` in `rootburn_board.c`, and it refuses
  any row outside the root secret's three pages and their lock words.
- `rootburn.c` has no hardware in it and is tested on the host against a model of OTP whose
  bits can only be set: every single write failing, every write silently not taking, and
  power lost after every write. **It has never been run on a chip.**

## Wrong-password count (`failcount.c`, `failflash.c`)

The console delays the next password check after each wrong answer (`shell/login.c`). The
count behind that delay is kept in flash so that a reboot doesn't reset it.

- **Counted before, cleared after:** `failcount_attempt()` runs before a check starts and
  `failcount_clear()` after a right answer. A check that never finished (power pulled, reset,
  Ctrl-C) therefore stays counted.
- **Its own sector,** the fifth from the end, below the root secret's. Flashing, provisioning,
  `config reset` and `rootsecret forget` don't touch it.
- **No erase per answer:** flash bits can be cleared one at a time. One track has a bit cleared
  per check started; a second track is cleared up to the same point by a right answer; the
  count is the difference. The sector is erased once when first used, and again only when
  the first track is full, after 14336 checks; what is outstanding is carried over (capped
  at 64, far beyond the longest delay). A power cut during that one erase loses the count.
- **If flash can't be written** the count goes up in RAM until the next reboot, and the log
  says so once.
- **Limit:** someone with a cable and the USB bootloader can erase the sector. `failcount.c`
  has no hardware in it and is unit tested on the host.

## Key sector (`keysector.c`)

The last 4 KB flash sector holds keys, one 256-byte flash page each: page 0 the SSH host key
(`ssh/hostkey.c`). Page 1 held the SD cards' device key of firmware from before the owner
secret; nothing reads or writes it now, and it's left as it is. The sector is above the
configuration sectors, so `picotool load`, `config reset` and provisioning don't touch it.
`keysector_write()` replaces one page and keeps the others; it erases and rewrites the whole
sector, so a power cut during a write can lose what's in it. Writes happen only when the host
key is made or sealed.

## Flash writes (`flashop.c`)

Every erase or program of the flash the firmware runs from goes through `flashop_run()`: the
configuration (`settings.c`), the wrong-password count (`failflash.c`), the root secret record
(`rootflash.c`) and the key sector (`keysector.c`). It wraps the SDK's `flash_safe_execute()`,
which stops core 1 and turns interrupts off for as long as the write takes. For that long
nothing else is served: not the Wi-Fi driver, not USB. It is the longest time this firmware
spends with interrupts off, so `flashop_run()` times it, and `uptime` shows how many writes
there were, how long the last held interrupts off, and the longest.

Measured on dev-1 (Pico 2 W, RP2350 A2), 2026-11-26, issue #109:

| Write | Interrupts off |
|---|---|
| Saving the configuration: one 4 KB sector erased, then nine pages programmed | 39 to 43 ms (three saves) |
| One page programmed, no erase (the wrong-password count at a console login) | 0.5 ms |

An SSH session open across three configuration saves kept working: 40 ms is far below TCP's
retransmission time. The erase is nearly all of it, and the flash part's worst-case erase time
is several times the typical one, so a save should stay something a person asks for, not
something done on a timer. If a write ever has to be shorter, erase and program can be made
separate calls so interrupts run in between.

## Reading OTP and the boot key check (`otpread.c`, `bootkey.c`)

The RP2350's one-time-programmable memory holds the flags that secure a board (secure boot,
debug off) and the hashes of the keys its firmware must be signed with.

- **`otpread.c` only reads,** through the chip's memory-mapped read aliases, to which a write
  is a bus fault. It never calls the boot ROM's `otp_access`, the function that can program
  OTP: everyday firmware carries no code that writes it. Flag rows are stored several times
  and read by vote (three of eight for `CRIT1`, two of three for the boot flags).
- **Unreadable is not a state:** a row the code may not read comes back as all ones, which
  would look like every flag set. It is reported as unreadable. The secure boot and debug
  flags are taken from the chip's `CRITICAL` register (what it latched at reset and acts on),
  with the `CRIT1` rows as a cross-check.
- **`bootkey.c`** (no hardware, unit tested) finds the public key in the running image's
  signature block (the block format of datasheet section 5.9; the last image definition in
  the block loop is the one the boot ROM uses) and compares its SHA-256 with the boot key
  slots. A slot counts when it is marked valid and not marked invalid.
- **Shown by** `version` (secure boot, debug port) and `bootkey` (the verdict). The runbooks
  (`docs/security/README.md`) run `bootkey` before the bit that turns secure boot on.
- **Not for secrets:** these are the unguarded read aliases, which return all ones for a row
  that can't be read. Reading the root secret from OTP will need the guarded ones.

## Console-only setup (`consoleonly.c`, `consoleonly_board.c`)

An open board loads an unsealed configuration or host key from flash and seals it; that is how
`ninja provision` works. A console-only board refuses them: anyone with a cable can write the
flash, and an unsealed configuration naming their own SSH key would otherwise let them in.

- **The marker** is three OTP rows, 0x0c0 to 0x0c2 (the start of page 3, the first page the
  chip leaves to the user), each holding the raw value 0x5ea1ed, read by a two-of-three vote.
  It is not secure boot: a development board can have secure boot and stay provisionable.
- **It fails closed.** Blank rows mean no. The marker means yes. Rows that can't be read, or
  that are neither blank nor the marker, also mean yes, and the log and `version` say which.
  OTP bits can be set but not cleared, so the marker can be damaged but not removed.
- **What it changes:** `core/settings.c` and `ssh/hostkey.c` refuse unsealed records
  (`refuse_plain`); `rootsecret forget` is refused. An unsealed record that was refused is
  reported in the log and left in flash. If it replaced the sealed one, the board has no
  configuration and is set up on its console: an attacker with a cable can wipe a console-only
  board, as they can erase its flash, but can't give it a configuration.
- **The firmware only reads the rows.** Writing them is step 4.6a of
  `docs/security/production-runbook.md`, for production boards, done by hand with `picotool`.
- **`-DSOS_FORCE_CONSOLE_ONLY=ON`** builds an image that treats every board as console-only, to
  try the behaviour on a development board without touching its OTP. It can only add the
  restriction. `consoleonly_decide()` has no hardware in it and is unit tested on the host.

## Glitch detector (`glitchdet.c`)

The RP2350 has four detector circuits that reset the chip when its clock or core supply is
disturbed (datasheet section 10.9). A secured board would arm them for good with an OTP bit.
`glitchdet.c` arms them by software instead, from a setting, to find out in normal use
whether they ever reset a healthy board (`docs/security/decisions.md`, decision 5).

- **On by default:** armed at sensitivity 3, the highest, unless the setting says otherwise
  (`glitch off`, `glitch on <0-3>`, `glitch watch <0-3>`; `glitch default` goes back). A
  detector reset that nobody forced is a finding to report: see "Glitch detector resets" in
  [`docs/development.md`](../../docs/development.md).
- **Two modes:** *watching* (`glitch watch <0-3>`) runs the detectors at a sensitivity
  without arming them, and logs a trigger without resetting anything; *armed* (`glitch on`)
  resets the board on a trigger, as the OTP flag would.
- **Not protection:** it is armed after the configuration loads, software can disarm it, and
  the guard below disarms it after repeated resets, which is what deliberate glitching causes.
- **What survives a detector reset** is kept in POWMAN scratch registers 0 to 4 (that reset
  clears the watchdog's scratch registers, and so the fault record): the number of detector
  resets since power-on, how many came in a row soon after boot, the uptime, and the latest
  chip temperature and supply voltage (below). The uptime is rewritten about once a second,
  the readings at every pass of the main loop.
- **Reported at boot** (log, `uptime`, `glitch`): that the last reset was the detector's, which
  detectors fired, after how long, and the chip temperature and supply voltage (the last
  readings before it). Watching, each trigger's log line is followed by one with fresh readings.
- **The guard:** three detector resets in a row, each within three minutes of starting, and
  the next boot doesn't arm it, so the board stays reachable to turn the setting off.

## Chip temperature and supply voltage (`sensors.c`, `sensors_board.c`)

The board's own readings, for the week-long glitch detector test (issue #92), `temp` and
`power`: the chip's temperature from the RP2350's sensor (datasheet section 12.4.6), the supply
voltage VSYS through the Pico 2 W's divider on ADC 3, and whether USB power is present, from
the Wi-Fi chip's VBUS sense pin. Nothing else uses the ADC; each reading selects its own input.

- **A reading of each every 10 s** from the main loop: 64 conversions averaged (about 130 us),
  in tenths of a degree and millivolts. The lowest and highest since boot are kept with their
  uptimes, for `temp` and `power`.
- **VSYS shares its pin with the Wi-Fi chip's SPI clock.** The divider reaches the pin through
  a FET that conducts only while the Wi-Fi chip is deselected, so VSYS is read under the Wi-Fi
  driver's lock (`cyw43_thread_enter`), as the SDK's board header says. The pin is switched to
  the ADC for the reading; the driver gives it back to PIO at the start of its next transfer.
  The first conversions after the switch read low (on dev-1 the first by up to 15%, the second
  by 0.5%), so four are thrown away. Tried at 45 readings a second under heavy ping traffic:
  no more packets lost than without. VSYS can't be read before the Wi-Fi chip is running, so
  the main loop takes the first reading.
- **The first temperature reading waits 10 ms** after the sensor is switched on. Read at once it is about
  4 degrees high, settling within 2 ms (measured on dev-1). That first reading, taken before
  Wi-Fi starts, is kept for the glitch detector until the main loop's first, but isn't counted
  in the lowest and highest: on dev-1 it reads 0.6 to 0.8 degree above every reading after
  the Wi-Fi chip starts (most likely its load on the 3.3 V supply, the ADC's reference).
- **The log** gets one line with both readings: at boot; then whenever the temperature has
  moved a degree or the supply 0.2 V from the last line (at most one a minute); at once when
  USB power comes or goes; and at least one an hour: `chip temperature 26.2 C, supply 4.57 V,
  USB power (since boot: 26.2 C to 26.8 C, 4.56 V to 4.57 V)`. At notice level, so a serial
  logger on the console records the curve for a long test; the 4 KB history would not hold a
  week of it. The supply's step is above the dips a Wi-Fi transmission causes on USB power
  (about 0.13 V on dev-1), so traffic alone doesn't add lines.
- **For the glitch detector**, `glitchdet.c` copies the latest readings into POWMAN scratch
  registers 3 and 4, and takes fresh ones when a detector triggers while watching.
- **Limits**, stated by `temp` and `power`. The temperature is the chip's, not the room's
  (warmer than the air, more so under Wi-Fi load), and uncalibrated: the conversion assumes
  the ADC reference is exactly 3.3 V, and 1% off moves the reading by about 4 degrees; the
  sensor also varies from chip to chip. Good for change over time on one board, not for an
  absolute figure or for comparing boards. The supply is VSYS, the board's input: on USB power
  it's the USB voltage less a diode's drop (about 0.35 V). Measured through a 1% divider
  against the same reference, it's within a few percent. A reading taken during a Wi-Fi
  transmission catches its dip, so the lowest since boot can be a brief one.
- **Calibration** (`temp cal`): the configuration's `temp_offset`, tenths of a degree, is added
  to every temperature reading, so the log line, `temp` and the glitch detector's reports all
  carry it. `temp cal <degrees>` sets it to the reference minus a fresh uncalibrated reading.
  When it changes (or `config reset` clears it), `sensors_temp_offset_changed()` moves the
  lowest, highest and latest readings by the difference, so they stay comparable. It takes
  two bytes of the configuration record that were padding, so the record's length doesn't
  change. Offset only: the slope and the ADC reference stay as they are.
- `sensors.c` (the conversions, text, lowest and highest, when to log, the scratch register
  form) has no hardware in it and is unit tested on the host.

## Clocks (`clocks.c`, `clocks_board.c`)
`clocks` shows what every clock runs at, the most its chip is rated for, and what it is divided
from, and sets four of them, saved: `sys`, `psram` and `wifi` at the next boot, `sd` at once
(docs/design/clocks.md).

- `clocks.c` is the text, the arithmetic and what a boot does with the saved system clock
  (`clocks_boot_decide()`), tested on the host (`tests/test_clocks.c`), with the limits in `clocks.h`.
- **A new system clock is on trial for its first 3 minutes.** The setting says `tried` in flash
  before the switch, so any end of that run leaves it so and the next boot stays at 150 MHz.
  `clocks_poll()` marks it `good`; a crash soon after a later boot, seen by the marker in POWMAN
  scratch 6, takes that back.
- `clocks_boot()` switches right after `settings_init()`: before Wi-Fi, the card, core 1 and the
  glitch detector, with interrupts off and the PSRAM slowed first. What was set up at 150 MHz is set
  again: the RTC's bus, the PSRAM's timing (the UART console starts later, `console_uart_boot()`). Then `clocks`, `psram` and `trng`
  are checked again at the new clock. The TRNG samples at the same time apart as at 150 MHz, in more
  cycles (`trng_raw.c`): its entropy was measured there.
- `clocks_board.c` reads the hardware: `sys`, `peri`, `usb` and `adc` through the frequency counter;
  the flash's and the PSRAM's dividers from the QMI's timing registers, which the boot ROM and
  `hardware_psram` set; the card's from `sdcard_counters()`; Wi-Fi's divider is
  given to the driver before it starts (`CYW43_PIO_CLOCK_DIV_DYNAMIC`).
- The card's clock is set, and slowed after an error over 25 MHz, in `files/sdcard.c`
  (`sdcard_clock_set()`, `clock_judge()`): it has the bus.
- `ref` can't be measured: the counter counts against it.

## Pin owners (`pins.c`)

Who uses each GPIO pin (#442), in one place: `pin` (`shell/pin_cmd.c`) shows each pin's owner
and refuses to change an owned one, and a setting that names a pin (the SD card-detect pin, #191)
refuses SOS's own. `pins_reserved()` is a static table of SOS's fixed pins: the UART console
(GP0-1), the RTC's I2C (GP4-5), the SD card's SPI (GP16-19) and the board's own (GP23-25, GP29:
the Wi-Fi chip, and on the Pico 2 W VSYS sense on GP29 too; on the Pimoroni Pico Plus 2 W also
GPIO40-42, the header's GP26-28 through 1k, GPIO43 VSYS sense, GPIO45 the BOOTSEL button and
GPIO47 the PSRAM select, under `SOS_BOARD_PLUS2` from `cmake/board.cmake`).
`files/sdcard.c` and `time/rtc.c` take their pins from its `PINS_*` numbers, and
`shell/pin_board.c` checks the board's at build time against the SDK's board header.
`pins_claim()` is for pins taken at run time (the card-detect pin once it is set, Lua hardware
access, #40): a reserved pin or another owner's is refused. Pure C with no SDK, so host tools
(mkconfig) can use it; host tested (`tests/test_pin_cmd.c`).

## The LED (`ledpat.c`, `board.c`)

`ledpat.c` picks the LED's pattern from the board's state (card, network, clock, Lua), in
priority order from one table, and steps through it. It is pure C, tested on the host
(`tests/test_ledpat.c`). `main.c` gathers the state and calls `ledpat_step()` when a step is
due. `board.c`'s `board_led_set()` drives the LED: the Wi-Fi chip's pin, on both boards. The
patterns are in `docs/system.md`, "The LED" (#709).

## Watchdog (`wdog.c`)

`wdog_start()` runs early in `main()`: it records whether the last reset was a watchdog
timeout, then starts the hardware watchdog. The main loop calls `wdog_feed()` on every pass.
If a pass takes longer than `SOS_WATCHDOG_MS` (default 8000; `0` disables it), the chip
resets. After such a reset, `uptime` and the boot log say so.

`wdog_reboot()` (`reboot`, Lua's `sos.reboot()`) flushes the log files, commits what the card's
file system holds back (`fs_sync_for_reset()`: over ext4, the open group of writes) and resets.
`wdog_halt()` is `poweroff --halt`'s end: core 0 stays in it, feeding the watchdog and blinking
the LED five times a second, until a reset or a power cycle.

## Fault record (`fault.c`)

A hard fault or an SDK panic stores a record in the watchdog's scratch registers 0-3 (they
survive a watchdog reset; the SDK uses 4-7) and resets the chip at once with
`watchdog_reboot()`. `fault_boot()`, early in `main()`, reads and clears it; the boot log and
`uptime` show it.

- **Hard fault:** the record holds the core, the program counter and link register from the
  exception frame, and the fault status (CFSR). The handler switches to its own small stack
  and lifts the stack limit first, so it also works after a stack overflow (when there is no
  usable frame: the record then has no addresses). It is installed in the RAM vector table by
  `fault_boot()`, because the SD card library defines `isr_hardfault` itself (its handler stops
  at a breakpoint, which without a debugger hangs until the watchdog). Both cores share the
  table, so a fault on core 1 resets the device too, instead of leaving core 1 dead. The exception is a
  boxed task (a Lua script on the Plus 2 W, `core1_mpu.h`): its fault is recorded, and core 0
  resets core 1 and ends the task (`core1_collect_fault()`, docs/design/lua-arena.md §5.6).
- **Panic:** `PICO_PANIC_FUNCTION=sos_panic` (CMake). The record holds the caller's address and
  the address of the message, which the next boot prints if it is the same build.
- **Stack canary:** `__stack_chk_fail()`, which a function built with `-fstack-protector-strong`
  calls when its copy of the guard was overwritten (`stackguard.c` below). The record holds the
  core, the address just after the failed check and the stack pointer; the next boot's reason is
  `RESETWHY_STACK_SMASH` ("stack smashing"), with the record as its text.
- `crash fault|stack|panic|hang` (root) calls `fault_test()`; `crash canary` (test
  builds) calls `fault_test_canary()`.

## Stack guard (`stackguard.c`)

Defines `__stack_chk_guard` and seeds it from the TRNG in an SDK runtime initialiser (priority
`00510`, after the clocks, before `main()`); the lowest byte is always 0. Compiled without
`-fstack-protector`, since it runs while the guard changes. If the TRNG fails, the guard comes
from the ring oscillator and the timer, and `main()` logs a warning. See
docs/security/design.md, "Stack canaries" (#295).

## Random numbers (`random.c`, `trng_raw.c`, `rngmaster.c`, `rngmaster_board.c`, `rngkeys.c`)

`random_bytes()` fills a buffer from a fresh wolfCrypt DRBG. Every DRBG takes its seed from
the master DRBG (`rngmaster.c`, the rules; `rngmaster_board.c`, the WC_RNG, the sources and
`sos_rng_seed()`, wolfCrypt's `CUSTOM_RAND_GENERATE_SEED`), which is seeded from the TRNG's raw
samples (`trng_raw.c`, shared with the `trng` check), at boot by the `trng` check, then hourly and
before every key (`health_keys_ready()`, and the hourly step `rngkeys_poll()`: `rngkeys.c`, pure
and host-tested with the health framework). pico_rand seeds it only when `trng` fails at boot,
or when wolfCrypt gave it up and the TRNG can't make it again. Seeds asked for before that, or
off core 0's main thread, are refused. See
docs/design/health.md §9.11 (#936).

## Health checks (`health.c`, `health_board.c`, `hwtest.c`, `selftest.c`, `statecheck.c`, `bgcheck.c`, `fullcheck.c`, `countcheck.c`)

`health` (docs/design/health.md, #233): self-checks that report PASS, WARN or FAIL (or SKIP)
with a one-line reason. `health.c` is pure C and host tested (`tests/test_health.c`): the
registry, the results, the scheduling, the gates, the `health` table's text, the `sos.health()`
record, and the functions that judge the seed checks' numbers. It reads the clock through the
hook given to `health_init()`. `health_board.c` has the firmware's table and the steps that
gather the numbers. The boot tier's hardware and crypto checks keep their pure halves apart:
`hwtest.c` (the TRNG's startup tests and the judging of `trng`, `clocks` and `flash`;
`tests/test_hwtest.c`) and `selftest.c` (the crypto known answers over wolfCrypt, run against the
host's wolfCrypt by `tests/test_selftest.c`).

- **Tiers:** `health_boot()` runs the boot checks in `main()` right after `wolfCrypt_Init()`,
  before anything can make a key; each finishes in one call (a check that asks for a second is
  recorded as FAIL), and one log line sums the tier up with its time. `health_poll()`, after
  `sensors_poll()` in the main loop, does at most one step of one background check per pass,
  the most overdue first; a check with more work returns `HEALTH_MORE` and is stepped again on
  later passes. `health run` and `health full` are a shell job over `health_job_step()`, with a
  budget per call (20 ms); while it runs, `health_poll()` starts nothing, and starting it
  cancels a background check that was part-way through, so a check's state has one owner.
- **Results and logging:** the latest result counts. A change of status is logged at `kern`:
  FAIL at err, WARN at warning, back to PASS at notice (`(was FAIL 3 min ago)`). NONE to PASS
  or SKIP isn't logged, so a healthy board logs only the boot summary.
- **Gates:** `health_gate(HEALTH_GATE_KEYS | HEALTH_GATE_CRYPTO)` names the first FAILed check
  that holds the gate, or NULL. The callers that make keys or seal ask it first, refuse, and log
  the refusal with the check's name: the root secret (`rootflash.c`'s random source, so
  `rootsecret.c` stays pure), the burn image's secret (`rootburn_board.c`'s random source), the
  owner secret and the sealing of the configuration (`settings.c`; the reason
  `settings_change()` returns names the check), the console password's salt, the host key
  (`hostkey.c`, asked again once the gate opens), and an encrypted card format (`sdcard.c`,
  before anything is written). On a fresh board whose root secret was refused, the console's
  rescue state names the check (`rootflash_refused_by()`) and allows `health`. Reading what is
  stored is never gated.
- **Seed checks** (phase 1): `resets` (boot), `glitch`, `stack`, `heap` (with hysteresis:
  WARN under 64 KB, PASS again only above 96 KB), `chip-temp`, `supply` (the lowest VSYS since
  its last run, `sensors_vsys_min_take()`), each every 60 s. They read state only and hold no
  gate. The thresholds are in `health.h`.
- **Boot checks** (phase 2, docs/design/health.md §9.2), after `resets`: `clocks` (each running
  clock through FC0 against `clock_get_hz()`, WARN past 1 %, FAIL past 5 %; FC0 counts against
  the crystal, so only the LPOSC's wide band shows a crystal about 2x off), `flash` (the JEDEC
  ID through `flash_safe_execute()` and `flash_do_cmd()`; FAIL if smaller than
  `PICO_FLASH_SIZE_BYTES`), `trng` (holds KEYS: SP 800-90B repetition count and adaptive
  proportion over 3072 raw oscillator bits read from the TRNG block under pico_rand's spin lock,
  one sample per 256 cycles, the corrector and the block's autocorrelation test bypassed, its
  CRNGT on; H = 0.5, alpha = 2^-30; the block is reset before and after), `crypto` (holds KEYS
  and CRYPTO: the boot subset of `selftest.c`'s 17 known answers, SHA-256, SHA-512, HMAC,
  AES-GCM with a refusal test, XTS and the Ed25519 public key). The rest (Ed25519 signing,
  verifying with a refusal test, X25519: tens of ms each; with TLS, RSA-2048 and RSA-4096
  verify, each with a refusal test) is `crypto-ssh`, a background check 30 s after boot and
  then daily, holding the same gates. At boot `crypto` runs in one call; elsewhere both run one
  known answer per step. About 2 KB of heap while they run (2.6 KB with RSA). Their text
  gives the time per group, and a passing run is logged at info. Thresholds and cutoffs are in
  `hwtest.h`.
- **Checks of stored state** (phase 3, docs/design/health.md §9.3): `config`, `rootsecret`,
  `otp`, `failcount`, `hostkey` (hourly, first run 40 to 60 s after boot) and `card` (every 6
  hours, first at 90 s), background checks that hold no gate and read only. The judging is pure
  in `statecheck.c` (`tests/test_statecheck.c`); `statecheck_board.c` gathers what each reads
  (the `hostkey` and `card` reads are their subsystems': `ssh/hostkey_check.c`,
  `files/card_check.c`, docs/design/build-features.md §4.3):
  each config slot through `settings_config_slot()` (`config_slot_info()`: kind and sequence
  number, never contents, with the seal key `settings.c` already holds), what
  `rootsource_init()` recorded and the OTP page's soft-lock register, the named OTP rows only
  (CRIT1 0x040-0x047, BOOT_FLAGS1 0x04b-0x04d, the boot key slots 0x080-0x0bf; never the root
  secret's pages) with each boot key row's ECC recomputed from its raw bits and compared with the
  corrected alias, the failcount sector (`failcount_inspect()`), `hostkey.c`'s digest of the
  stored page against the page now (the record is never opened), and on the card `/sys/log`,
  `/var/conf/tls` and `/var/conf/tls/roots.pem` (2 KB per step, under `files_hold()`), yielding
  to a card job, a format, a card unmounted by hand and open files (`sdcard_health_state()`,
  `files_busy()`).
- **The background tier** (phase 4, docs/design/health.md §9.5), judged in `bgcheck.c`
  (`tests/test_bgcheck.c`) and read in `bgcheck_board.c` (`core1` in `core/core1.c`); none
  holds a gate:
  - `resets` (boot) uses `resetwhy.c`'s one decoding of the last reset (fault record, watchdog
    REASON, POWMAN CHIP_RESET: power-on, reboot, reset pin, brownout, watchdog timeout, fault,
    glitch detector, debugger), which `main.c`'s boot line, `uptime`, the log files' marker and
    `sos.health()` share; HAD_BOR beside HAD_POR is a power-on (a cold power-up trips the
    detector). It also judges the reset history (`history.c`, below): WARN on three short runs
    in a row (under 180 s, none a reboot asked for).
  - `supply` WARNs if the brownout detector's register isn't its default (on, 0.946 V).
  - `core1` (every 10 s): the heartbeat the task on core 1 keeps in the runner's `core1_task`
    (`core1.c`; Lua's hook and wait loops count, its requests, output and prompt set `waiting`).
    WARN after 30 s without a beat, FAIL 10 s after an ignored stop.
  - `heap-sum` (every 5 min): `heap_snapshot()` (mallinfo and sbrk(0) under the heap's lock)
    against the tags' sum, the arena and the stack guard (MSPLIM).
  - `rtc-drift` (every 10 min): `timesync_drift()`, what the last sync measured
    (`timeconv.c` has the arithmetic).
- **The full tier** (phase 5, docs/design/health.md §9.7), run only by `health full` or
  `health run <name>`, judged in `fullcheck.c` (`tests/test_fullcheck.c`) and run in
  `fullcheck_board.c`:
  - `ram`: `memtest.c`'s March C- over six data backgrounds (pure, `tests/test_memtest.c` over a
    simulated memory with faults), on 4 KB heap blocks allocated under `HEAP_HEALTH` while 96 KB
    stays free (interrupts on). It never works in place: the scratch banks are core 0's stack
    (#787). It tests nothing when the heap reaches the stack, and FAILs, without writing it, a
    block that lies on the stack. A wrong read is tested again: WARN once, FAIL twice at one
    address. Holds KEYS and CRYPTO.
  - `image`: the image's hash items (`bootkey_image_hash()`: LOAD_MAP, HASH_DEF, HASH_VALUE of
    the last image definition) copied at boot (`fullcheck_boot()` in `health_boot()`), then the
    flash hashed with wolfCrypt's SHA-256 through the uncached, no-allocate XIP alias, 16 KB a
    step, and compared: a changed hash item and a changed body are separate FAILs. Holds KEYS
    and CRYPTO. Every build is hashed (`pico_hash_binary`).
  - `sd-check` (images with the card): the last `sd check`'s result and its age, which
    `files/sd_check.c` leaves with `fullcheck_sd_set()`; a SKIP when there was none since boot,
    or since a format or the card being taken out. It reads nothing. No gate.
- **The counters** (phase 6, docs/design/health.md §9.9), background checks every 10 minutes,
  judged in `countcheck.c` (`tests/test_countcheck.c`) and read by their subsystems
  (`net/net_check.c`: `wifi`, `net-pools`; `files/card_check.c`: `sd-bus`); none
  holds a gate, none touches the Wi-Fi chip or the card. Errors are judged over a window of an
  hour (`countcheck_window()`: a sample at most every 10 minutes, eight kept, from the newest
  at least an hour old):
  - `wifi`: the CYW43 driver's errors as `net/wifistat.c` counts them (through the driver's own
    hooks, `config/cyw43_sos.h`), the link drops `net/wifi.c` records, its time down and the
    chip's firmware version.
  - `sd-bus`: `sdcard_counters()` since the card's last initialisation: failed reads and writes,
    the driver's retried errors and timeouts (its debug lines, counted by function), the clock.
  - `net-pools`: lwIP's packet pool, segment pool and heap failures.
  The libraries' functions they count by are listed once, in `countcheck_names.h`, which
  `CMakeLists.txt` checks against the libraries' sources at configure time.
- **The history sector** (`history.c`, pure, `tests/test_history.c`; `history_board.c`): the
  sixth sector from the end (`flashlayout.h`), 240 records of 16 bytes after a header with a
  format version: one per boot (`history_boot()` in `main()`, after `timesync_boot()`) and one
  per sync that set the RTC (the drift baseline, confirmed once the RTC took the time). Full,
  it is erased with the newest 16 boots and the newest confirmed RTC record copied back. A
  newer format is never written. `uptime history` lists it.
- **Test builds** (`-DSOS_TEST_COMMANDS=ON`): `health inject <name> fail|clear` sets a result by
  hand; `health inject gate keys|crypto` adds a test-only full-tier check holding that gate at
  FAIL, to see each refusal on the board (`health full` runs it, and it passes, which opens the
  gate again). `health crypto-times` times every known answer; `health trng-diag` runs the TRNG
  test under 12 setups (sample period, autocorrelation test, corrector) to compare with the
  check's. `health state-dump` prints what the checks of stored state read (each config slot's
  kind and sequence number with its read time, the root secret's source, the OTP rows and slots,
  the failcount tracks, the host key's state, the card's owners, and phase 4's: CHIP_RESET, the
  BOD register, the history records, the drift record, the heap's totals, core 1's heartbeat),
  wrapped at 79 columns (`statecheck_wrap()`); it only reads and works in any shell.
  `health heap-walk` walks newlib's chunks and free lists (`heapwalk.c`, pure,
  `tests/test_heapwalk.c`) under the allocator's lock, at most 8 ms, after a known answer;
  `health history-fill` fills the history sector with test records; `crash brownout` makes a real
  brownout reset (refused while files are open, the card is busy or a script runs); Lua gets
  `sos.spin(ms)`, a C loop without Lua instructions. `health fault ram once|twice` and
  `health fault image` arm a fault for the next run of that check (a flipped bit between a
  write and its read, a flipped byte of what is hashed). `health fault wifi timeout|bus <n>`
  counts n driver errors as the driver's hooks would; `wifi fault drop` drops the link behind
  `wifi.c`'s back (an ordinary link loss to it); `sd fault read <n>` fails a card read without
  reading the card. `health state-dump` adds phase 6's counters.
- **RAM:** about 100 bytes per registered check (the result and its text, scheduling); 32 at
  most.

## Stack monitor (`stackmon.c`)

`stackmon_paint()`, the first call in `main()`, fills the unused part of the core 0 stack with
a pattern. `stackmon_peak()` finds the deepest point that has been overwritten since, and `mem`
shows it. Interrupt handlers use the same 8 KB stack.

With `-DSOS_STACK_TRACE=ON` (test builds), the image is compiled with `-finstrument-functions`,
and the hooks here (`__cyg_profile_func_enter`/`_exit`) keep the list of calls open on core 0.
Whenever an entry is deeper than any before it, they copy the list. A second copy is kept for
entries made with no interrupt active (IPSR 0). `mem stack trace` prints both chains. The hooks are in RAM and call nothing, because they also run while flash is off. They do
nothing before `stackmon_paint()`, on core 1, or on another stack (the fault handler's).
GCC often calls the exit hook after the function's epilogue, where the stack pointer is the
caller's, so an exit pops the function's most recent entry at or below its stack pointer.
wolfSSL's Thumb-2 assembly files are built without the hooks: their assembly calls helpers that
must keep registers a hooked call doesn't.
See docs/development.md, "Test build: who reached the stack peak".
