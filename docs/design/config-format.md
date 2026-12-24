# Config record format and migration: design note

> **Replaced** by [settings-store.md](settings-store.md) (step 4, 2026-12): nothing reads or writes
> this format any more. The note stays for its reasons.

Decision (the user, 2026-11-29): **option C, in the stages of §5**, with the recommendations of
§7 for D1-D6. D7 changed the same day: **the legacy format 1/2 reader is removed once dev-1 has
migrated** (stage 5). Work is tracked in #351.

Status (2026-11-29): stages 0 to 5 done, tracked in #351: stage 0, golden fixtures (#354);
stage 1, the format 3 header, migration chain and downgrade guard (#358); stage 2, schema 11,
the tag-length-value payload of §4.1 (`src/core/config_tlv.c`), min_schema honoured, unknown
fields carried, per-field repair (D6) (#366); stage 3, schema 12, `wifi[]` in memory and
`ssh_user` retired (#370); stage 4, the dev-1 runs, done in each of those PRs; stage 5, the
format 1/2 reader (`src/core/config_legacy.c`) and the schema 10 reader removed, as §6.1 says
(the user decided on 2026-11-29 that schema 10 goes too; PR #418). Stage 1
notes: a raw-struct reader keeps any newer schema whatever its `min_schema`, and checks unknown
flag bits only on its own schemas; the D3 re-save at boot is skipped when it would go in place
(Reviewer, #358).

## 1. What is stored today

The configuration is one record ([src/core/config.c](../../src/core/config.c),
[config.h](../../src/core/config.h)) kept in two alternating flash slots, sectors -3 and -2 from
the end of flash ([flashlayout.h](../../src/core/flashlayout.h)). Each save goes to the other slot
with a higher sequence number. Load picks the valid record with the highest number, except that a
plain record comes before a sealed one.

```
record_header_t (16 B)                       payload
+-------+---------+--------+-----+-----+     +-------------------------------------------+
| magic | version | length | seq | crc |     | first `length` bytes of sos_config_t       |
| SOSC  | 1 plain |        |     |     |     |   plain: as is                             |
|       | 2 sealed|        |     |     |     |   sealed: nonce | AES-GCM ciphertext | tag   |
+-------+---------+--------+-----+-----+     +-------------------------------------------+
          AAD for the seal = magic..seq; CRC over magic..seq + payload as stored
```

- `version` says how the payload is stored (plain or sealed). It says nothing about which fields
  the payload has.
- **The payload length stands in for the schema version.** `record_lengths[]` lists the ten
  lengths releases have written (1540, 1606, ... 2188, 2292). A record must have one of them.
  Fields a shorter record lacks load as 0.
- The payload is the raw bytes of `sos_config_t` as the compiler laid it out: padding, alignment
  and little-endian byte order are part of the format. `tools/host/mkconfig.c` builds records
  with the same code, so host and board agree because both are little-endian and lay the struct
  out the same way.
- Size: 2292 B of payload + 16 B header + 28 B seal overhead = 2336 B of a 4096 B slot. That
  leaves 1760 B. The fixed arrays use space whether or not they hold anything: the 8 key entries
  take 1368 B even when no key is set.

## 2. The problems

1. **No real metadata.** A record doesn't say which schema it follows, which firmware wrote it,
   when, or which firmware is needed to read it. `config` health checks and `health state-dump`
   can only show the kind, version (plain/sealed), length and sequence number.
2. **Append-only, so nothing is ever removed or reshaped.** `ssh_user` is dead but has to stay
   ("so older firmware still has one to match"). `wifi_ssid`/`wifi_password` can't become entry
   0 of `wifi_extra[]`. A field can't grow (`CONFIG_KEY_BLOB_MAX` 128 rules out RSA keys for
   good). A field can't change units or meaning.
3. **0 has to mean "default".** A shorter record's missing fields read as 0, so every new field
   is forced into that encoding. For example, `glitch_detector` stores 0 = default, 1..4 armed,
   5..8 watching, 9 = off, and `config_glitch_mode()` has to translate it.
4. **Padding bytes get reused, with fix-ups.** `rtc_offset`, `glitch_detector` and `temp_offset`
   sit in former padding bytes. Because older records may hold junk there, `config_load_repaired()`
   resets each one to the default when it's out of range. Each new use of padding adds another
   special case like this.
5. **There is no migration step.** Load copies bytes and validates them. Nowhere in the code can
   "schema N means X; turn it into Y" be written, so a change of meaning isn't possible at all.
6. **Downgrades lose the configuration, and can destroy the newer record.** Older firmware doesn't
   know the newer length, so it reports `BAD_HEADER`, treats that as no record, and boots
   unconfigured: no Wi-Fi, no keys, and no owner secret, so the encrypted card won't mount.
   `config_save()` writes to `s.newest == 0 ? 1 : 0` (config.c:472), so what its first save
   destroys depends on what it can read:
   - **Neither slot readable** (the usual case after an upgrade and one save, when both slots
     hold newer lengths): `newest = -1`, so the save overwrites slot 0, which holds a newer
     record.
   - **One slot still holds a record it can read**: it loads that one, older and missing the
     changes made since, and overwrites the *other* slot, which is the newer record.

   The `config-downgrade` backup routine for dev-1 exists because of
   this. Today one board runs SOS, but dev-1 is often flashed with branches based on an older
   main, so this happens regularly.
7. **One bad field invalidates the whole record.** `contents_valid()` is all-or-nothing
   (config.c:116-166). Only `hostname`, `ssh_user` and the three padding fields of §2.4 get
   repaired (`config_load_repaired()`). Any other out-of-range field (a bad `wifi_country`,
   say) makes the record `INVALID`, and the board starts with nothing.
8. **Growth is limited.** The email work ([email.md](email.md) §9.3) leans toward putting account
   passwords in this record, and accounts are a list. At 1760 B of headroom with fixed-size
   arrays, a few accounts fit once and then the next feature runs out of room.

Rules that any design must keep (from #64, #85, #88 and the current code):

- The owner secret and the console verifier (`console_iterations`, `console_salt`,
  `console_verifier`) exist only in sealed records. `console_password`
  exists only in plain ones (provisioning). These rules are enforced on both load and save.
- Sealed with AES-256-GCM. The header is bound in as AAD, so a payload can't be moved under
  another sequence number.
- A/B slots: a power cut during a save leaves the previous record in place.
- A plain record is accepted only on open boards, and is sealed and scrubbed at once.
- `mkconfig` builds records with the board's code, from the text provisioning file.
- The code is pure C and testable on the host, and `fuzz_config` covers the decoder.

## 3. Applies to every option

Whichever option is picked, these come with it.

**3.1 A metadata header (header format 3).** It has a new header layout, recognised by the
`version` field (3), so current firmware reports it as `BAD_HEADER`, which is what it does today
with an unknown length:

| Field | Size | Meaning |
|---|---|---|
| magic | 4 | `SOSC`, unchanged |
| format | 2 | 3: this header (1/2 are the legacy plain/sealed headers) |
| flags | 2 | bit 0 sealed; rest 0 |
| seq | 4 | as today |
| schema | 2 | the payload's schema version: what the fields mean |
| min_schema | 2 | the oldest schema a reader must understand to use this record safely (see 3.3) |
| payload_len | 4 | stored bytes after the header (not a lookup table) |
| writer | 8 | first 8 bytes of the writing firmware's `sos_version` (short git hash) |
| saved_at | 4 | UTC seconds when saved if the clock was set, else 0 |
| crc | 4 | CRC-32 over everything before it and the payload |

That is 36 B. Everything before `crc` is the AAD, `writer` and `saved_at` included, so they are
tamper-evident in sealed records only. In a plain record they are as trustworthy as the CRC: they
catch accidents, not tampering.

**3.2 A migration chain.** `static bool (*const migrate[])(sos_config_t *)`: entry N turns a
schema-N configuration into schema N+1. Load decodes, then runs the chain up to the current
schema, then validates. Each step is a few lines with its own test.

**3.3 Downgrade guard.** If a firmware finds an intact record (CRC right; for a sealed record, it
opens) whose `min_schema` is above what it understands, it does **not** treat it as "no record":

- it starts unconfigured, and logs `config: saved by newer firmware (<writer>, schema N); not
  loaded and kept; flash newer firmware or run 'config reset'`;
- it never writes into that slot by itself. Only `config reset` (explicit, and console-only
  like every other config change) erases it.

Saves while a guarded record is present:

- `config_save()` writes only into a slot that isn't guarded. Normally that is the slot not
  holding the current record, as today. If the only unguarded slot holds the record in use, the
  save overwrites it in place. That save loses the A/B protection against power cuts, but the
  newer record survives whatever happens.
- **Both slots guarded:** the save is refused with `config: not saved: both slots hold a
  configuration from newer firmware; flash newer firmware or run 'config reset'`. That includes
  `setup`, with the reason `settings_change()` returns, so nothing is dropped silently.
- `next_seq` is taken above the guarded record's sequence number too, so after an upgrade back
  the newest save wins: the changes made on the older firmware.
- **The plain-before-sealed rule** in `scan()` applies only among records this firmware can read.
  A guarded record is never `newest`. A new plain provisioning record next to a guarded sealed
  one loads, and gets sealed into its own slot (in place, by the rule above). The guarded record
  stays. The step that blanks the plain record in the other slot doesn't apply, because the
  sealed copy replaced it.

This fixes the "first save destroys the newer record" half of §2.6, but only for firmware built
with the guard. Firmware already on main can't be changed after the fact (§6).

**3.4 Free rollback, until the next change.** After a migration, the migrated record goes to
the other slot and the old record stays in its slot. Older firmware flashed right after the
upgrade finds the old record and loads it. Changes made since the upgrade are lost, but the board
keeps its Wi-Fi, keys and owner secret. Two limits:

- It lasts only until the first config save on the new firmware. That save targets the slot
  holding the old record, since the migrated record is now `newest`.
- It holds for **sealed** records only. If the pre-migration record is plain (an open board,
  older firmware or provisioning), `config_save()` blanks it after sealing (config.c:481-487), so
  no rollback copy is left. That blanking is deliberate: a plain record may hold a password.

**3.5 Golden fixtures.** Commit real record bytes for each historic format: the ten lengths,
plain, plus sealed under a fixed test key, in `tests/fixtures/config/`, with the values each
should load to. Today's tests make "old" records by truncating the *current* struct
(`set_length()`). That only works while the struct still describes old records, which stops being
true as soon as any option below changes the layout.

**3.6 Visibility.** The `config` health check and `health state-dump` show format, schema,
min_schema, writer and saved_at for each slot. Load logs one line for each migration step it runs.

## 4. Options

All options keep `sos_config_t` as the **in-RAM** representation, so `settings()` callers
(Wi-Fi, SSH, time, glitch detector, ...) don't change. The options differ only in how that
struct is stored.

### Option A: metadata only (the §3 header on today's payload)

Keep the payload as the raw struct, append-only. Add the §3 header, the migration chain and the
guard. `schema` replaces the length table: the schema number maps to a payload length.

- Fixes: §2.1, §2.5 (semantic migrations become possible), half of §2.6 (newer records are
  kept, not overwritten).
- Doesn't fix: §2.2 to §2.4 (still append-only, 0 still means default, padding still reused),
  §2.6's "older firmware can't read it", §2.7, §2.8.
- Cost: small. About 150 lines changed in `config.c`, plus tests. One format break (§6).

### Option B: frozen layouts per schema

Like A, but the in-RAM struct is free to change. Each past schema's layout is frozen in
`config_legacy.h` (`config_v10_t`, ...) and has a converter to the next. Load reads the stored
layout and converts it up the chain. Save always writes the current layout.

- Fixes what A fixes, plus §2.2 to §2.4: fields can be removed, renamed, resized or re-encoded,
  and defaults are set by the converter, not forced to 0.
- Doesn't fix: older firmware still can't read newer records (§2.6), §2.7, §2.8, and the
  dependence on how the compiler lays out the struct.
- Cost: modest code. Each frozen struct takes code space only for its converter. Old layouts can
  be dropped when no board has them (the no-backward-compat rule allows that now).

### Option C: tag-length-value payload (**decided**)

The payload becomes a list of fields, each `tag (u16) | len (u16) | value`. A table in
`config.c` describes each tag: where it goes in `sos_config_t`, its type (string, u8/u16/u32,
signed, bytes) and its bounds. Lists (keys, Wi-Fi networks, later mail accounts) are repeated
tags. The value bytes are explicit little-endian, independent of how the compiler lays out the
struct.

Two flag bits in each tag make the security rules part of the format, instead of `memset`s
scattered through load and save:

- `SECRET` (bit 15): sealed records only. Dropped from a plain record on load, never written
  plain. Covers all four fields today's code zeroes from plain records (config.c:214-221 on load,
  461-466 on save): `owner_secret`, `console_iterations`, `console_salt` and `console_verifier`.
  Later it also covers mail passwords.
- `PROVISION` (bit 14): plain records only. Dropped from a sealed record on load, never sealed.
  Covers `console_password`.

The flags replace the `memset`s, which only drop fields. Turning the provisioned
`console_password` into the verifier when a record is sealed (`take_provisioned_password()` in
settings.c) stays code. `refuse_plain` (a secured board doesn't load plain records,
`CONFIG_SLOT_REFUSED`) is a store setting, independent of the tags, and stays as it is.

One new hazard: a secret field added **without** `SECRET` would be written plain on open boards.
A host test walks the tag table and fails if any field the table marks as key material (a
`KEY_MATERIAL` attribute next to the type, required for every bytes field) lacks `SECRET`. That
forces a decision for each new bytes field.

**Unknown tags are kept.** A firmware that finds a tag it doesn't know stores it as-is in a
RAM side buffer and writes it back unchanged on save. The flag bits tell it how: an unknown
`SECRET` tag is kept only while the record is sealed. So adding a field needs **no** schema bump,
and firmware that is older but has C reads newer records and passes the new fields through.
`schema` / `min_schema` (§3) are bumped only when the *meaning* of an existing tag changes, so
older firmware knows when it must refuse the record.

**Invalid fields are dropped one at a time.** A field outside its bounds goes back to its default
and load reports it (generalising `CONFIG_REPAIRED_*`). The rest of the record loads. Only a bad
CRC, a seal that doesn't open, or a malformed TLV structure invalidates the whole record.

- Fixes: §2.1 to §2.7. §2.8 mostly: a typical record (one network, two keys) is about 500 B
  instead of 2292, so lists can grow.
- New: "full" becomes a possible error. A build-time `_Static_assert` checks that the
  worst-case encoding (every list full, every string at its maximum) fits the slot, and the
  `config_*_add()` functions refuse rather than produce a record that can't be saved. If mail
  accounts push the worst case past 4 KB, each slot can become two sectors (a flash layout change
  that only affects the config slots) without changing the encoding.
- Cost: about 300 lines of encoder, decoder and table, replacing `contents_valid()`, the
  `HAS_FIELD` logic and the padding fix-ups. `fuzz_config` moves to the new decoder (in a TLV
  parser, the length fields are the risky part). A legacy reader for format 1/2 headers stays
  for the one-time upgrade (§6) and is removed in stage 5 (D7).

#### 4.1 Schemas 11 to 13 as built (stages 2 and 3, and users, `src/core/config_tlv.c`)

The payload of a schema 11 record (format 3 header, §3.1) is a list of fields, each
`tag (u16) | length (u16) | value`, all little-endian, in any order. A field at its default (0,
empty string, all-zero bytes) is left out, and a missing field loads as its default. The tag's
low 14 bits are the field's id; bit 15 is `SECRET` (sealed records only), bit 14 `PROVISION`
(plain records only). These numbers are the format: never reuse or renumber one.

| Id | Flags | Field | Value |
|---|---|---|---|
| 1 | | `wifi_ssid` | string, 1..32 bytes |
| 2 | | `wifi_password` | string, ..63 |
| 3 | | `hostname` | string, ..32 |
| 4 | | `ssh_user` | **retired in schema 12**: ignored when read, never written |
| 5 | | a trusted key, before users | **retired in schema 13**: counted and dropped when read (the boot log says how many; more than 8 is a malformed list), never written, not carried. A key then had no user (users.md §4.4). Blob length (u8, 1..128), blob, comment (..40, no NUL) |
| 6 | | `ntp_sync_hours` | u16 |
| 7 | | `ntp_server` | string, ..63 |
| 8 | | `certs_hash` | 32 bytes (not key material) |
| 9 | | `wifi_powersave` | u8 |
| 10 | | `rtc_offset` | i8 |
| 11 | | `wifi_country` | string, ..3 |
| 12 | SECRET | `owner_secret` | 32 bytes (key material) |
| 13 | SECRET | `console_iterations` | u32 |
| 14 | SECRET | `console_salt` | 16 bytes (not key material) |
| 15 | SECRET | `console_verifier` | 32 bytes (key material) |
| 16 | PROVISION | `console_password` | string, ..64 |
| 17 | | `glitch_detector` | u8 |
| 18 | | `temp_offset` | i16 |
| 19 | | another Wi-Fi network (repeated, ≤ 4, in order, after tags 1 and 2) | SSID length (u8, 1..32), SSID, passphrase (..63) |
| 20 | | `log_rotate_days` | u16 |
| 21 | | `log_rotate_minute` | u16 |
| 22 | | `tz_name` | string, ..39 |
| 23 | | `tz_rule` | string, ..63 |
| 24 | | `sd_card_detect` | u8, 0..30: the card-detect GPIO plus one, 0 = not wired (#191; added without a schema bump: older readers carry it) |
| 25 | | `dns_servers` | bytes, 8: two IPv4 resolvers, four bytes each in order, zero = unset (#610; added without a schema bump: older readers carry it) |
| 26 | | `ip_addr` | bytes, 4: the static IPv4 address, zero = DHCP (#610; added without a schema bump: older readers carry it) |
| 27 | | `ip_prefix` | u8, 0 or 8..30: its prefix length, 0 = DHCP (#610; added without a schema bump: older readers carry it) |
| 28 | | `ip_gateway` | bytes, 4: the static gateway (#610; added without a schema bump: older readers carry it) |
| 29 | | `cron_off` | u8: `cron off` (1), kept across reboots (#673; added without a schema bump: older readers carry it) |
| 30 | | `ext4_group_mode` | u8, 0..3: write grouping over ext4 (`sd group`, [ext4.md](ext4.md) §16): 0 = the default (3), 1 = off, 2 = grouped and a close commits, 3 = grouped and a close doesn't (#1324; added without a schema bump: older readers carry it) |
| 31 | | `ext4_group_kb` | u16, 0 or 16..4096: a group's size limit in KB of file data, 0 = the default, 256 (#1324; added without a schema bump: older readers carry it) |
| 32 | | `ext4_group_ms` | u16, 0 or 100..30000: a group's age limit in ms, 0 = the default, 1000 (#1324; added without a schema bump: older readers carry it) |
| 33 | | `ext4_group_blocks` | u8, 0 or 4..64: the changed blocks a group may hold, 0 = the board's default, 16 on the Plus 2 W and 8 on the Pico 2 W (#1324; added without a schema bump: older readers carry it) |
| 34 | | a user (repeated, ≤ 7) | uid (u16, 1000..65533), name (1..16 bytes: a lowercase letter, then lowercase letters, digits, `_` or `-`; not `root`, `console`, `cron`, `lua`, `ssh` and digits, or `ssh-` and anything) (schema 13; root is uid 0 and is not stored) |
| 35 | | `next_uid` | u16: the uid (or, for a group, the gid) the next user gets, never lower than 1000 or a stored user's uid or group's gid plus one; 65534 means none are left (schema 13; 0 or absent: 1000) |
| 36 | | a trusted key (repeated, ≤ 8) | blob length (u8, 1..128), blob, comment length (u8, ..40, no NUL), comment, then its users' uids (u16 each, 1..8, each a stored user or 0 for root, none twice) (schema 13) |
| 37 | | a group (repeated, ≤ 8) | gid (u16, 1000..65533, below `next_uid`, never a user's uid), name length (u8, 1..12), name (as a user's, 1..12 bytes, and not `nobody` or a user's name), then its members' uids (u16 each, 0..7, each a stored user, none twice) ([groups.md](groups.md) §4; added without a schema bump: older readers carry it) |
| 38 | | *(retired)* | the web server's start at boot, in test images of 2026-12-23 only; it is in the feature record ([httpd.md](httpd.md) §8). Never reuse it |
| 39 | | `sd_clock` | u16, 0 or 10..750: the most the SD card's SPI clock may be, in tenths of a MHz (`clocks sd`, [clocks.md](clocks.md) §8), 0 = the default, 25 MHz (added without a schema bump: older readers carry it). |
| 40 | | `sys_clock` | u8: the system clock. Low half: its place in `core/clocks.c`'s list (1 = 200 MHz, 2 = 218); high half: 0 = just set, 1 = a trial began, 2 = it passed ([clocks.md](clocks.md) §7). 0 or absent = 150 MHz (added without a schema bump: older readers carry it) |
| 41 | | `psram_clock` | u8, 0 or 32..109: the most the PSRAM's bus may run at, in MHz, 0 = the default, 109 (the same) |
| 42 | | `wifi_clock` | u8, 0 or 5..50: the most the Wi-Fi chip's bus may run at, in MHz, 0 = the default, 40 (the same) |

Strings are stored without a terminator and must not contain NUL. Reading:

- **The whole record is refused** (`INVALID`) for a malformed list: a length past the end, bytes
  left over that can't hold a tag and a length, a known id twice (lists aside) or under other
  flags than the table's, more keys, users, groups, networks or retired keys than there is room for.
- **One field is set back to its default** (D6, `CONFIG_REPAIRED_FIELDS`, logged at boot) when
  its value has the wrong size, a string is too long or holds a NUL, a list entry doesn't parse,
  or a value is out of the range `config_check_*` and the limits allow. A network with no first
  network is dropped. A user entry or a key entry that doesn't parse, or breaks a rule of the
  tables above, is dropped by itself (the other users and keys stay): a name that breaks the rule or
  is there twice, a uid that is out of range or there twice; a key with a bad blob, a bad comment,
  no uid left or the same blob as an earlier key, or a uid that no user has (that uid only is
  dropped from the key's list). A group entry is dropped by itself the same way (counted in
  `bad_groups`): a name that breaks the rule, is a user's or another group's, or is `nobody`; a
  gid that is out of range or a user's or another group's; a member that no user has or that is
  there twice goes from the group alone (`bad_group_members`). A user that older firmware added
  with a group's name keeps it, and the group goes. A gid raises `next_uid` above it. A `next_uid` that is out of range or lower than it may be is set
  to the lowest value that is allowed.
- **A field of the wrong kind is dropped**: `SECRET` in a plain record, `PROVISION` in a sealed
  one. This replaces the `memset`s of the raw schemas (§4, option C).
- **The console verifier comes whole or not at all**: iterations (13), salt (14) and verifier (15)
  must be all absent, or all present with the iterations in range. Any other combination,
  including one left by dropping a field of the wrong size, refuses the record (`INVALID`, or
  `NEWER` for a newer schema). Repairing them one at a time would leave an unlocked console
  (iterations dropped) or one locked for good (salt or verifier dropped). `config_save()`
  refuses such a configuration too.
- **A newer schema's record is taken exactly or not at all**: when its min_schema lets this
  firmware load it, any of the failures above (a malformed list, which includes more keys or
  networks than this firmware has room for) and any repair (a field longer than this firmware's,
  a value outside its range) keeps it as `NEWER` instead. Loading it repaired would write the
  change back under the newer schema, and refusing it would let a save overwrite it and roll
  back to the older slot (Reviewer, #366). So newer firmware may grow a list or a field without
  raising min_schema, and older firmware keeps that record.
- **Unknown ids are carried** (D5) in `sos_config_t.carry` (1 KB), under the same flag rules, and
  written back after the known fields. A record whose unknown fields don't fit is kept as
  `NEWER` if its schema is newer, else refused.

**Schema 12 (stage 3, D2).** In memory the networks are one list, `wifi[5]` (`wifi[0]` the first),
and the SSH user name is gone. On the wire nothing moves: tags 1 and 2 still hold the first
network and tag 19 the others, so min_schema stays 11 and a schema 11 reader (stage 2) loads a
schema 12 record as it is. The one change is tag 4: no longer written, and ignored when read
(not carried). A stage 2 board loading a schema 12 record fills the missing user name with its
default at load (an absent field is not a repair, so the record isn't kept as newer), and writes
tag 4 back if it saves; this firmware drops it again at its next save. Until it saves, stage 2
logs "the stored SSH user name is empty or invalid" at every boot (its load-time default). Until
stage 5, the raw layouts (legacy, schema 10) were frozen as `config_raw_t` in `config_priv.h` and
converted into today's struct; stage 5 removed them (§6.1).

**Schema 13 (users, docs/design/users.md §4).** A trusted key is now listed for users, so its
meaning changed from "may log in" to "may log in as these users", and a firmware that doesn't know
users must not use the record: the header gets schema 13 and min_schema 13, and an older firmware
keeps the record and starts unconfigured, as for any newer one. The new fields are tags 34 to 36
(tags 30 to 33 were taken by ext4); tag 5 is retired. In memory the users are `users[7]` with
`user_count` and `next_uid`; each key holds its `uids`. Two things about the numbers: the
worst-case payload grows from 3,439 to 3,735 bytes of the 4,032 a sealed slot holds
(`CONFIG_TLV_WORST_CASE`, checked at build time; groups, tag 37, added without a schema bump
after this, make it 3,999: 8 entries of 33 bytes, [groups.md](groups.md) §4), and the test build `SOS_TEST_CONFIG_SCHEMA_BUMP`
writes schema 14 with min_schema 14 (it was 13). A record saved from a schema 12 one goes through
the migration chain (case 12, no change in memory): its tag-5 keys are dropped when read, with
the count in the boot log, and the next save writes the record as schema 13. A record that carries a
newer firmware's fields is written with a min_schema of at least 13.

Writing: `config_save()` refuses contents out of range before writing anything, encodes the known
fields in table order, then the carried ones. The header gets this firmware's schema and
min_schema (13 and 13), or, when fields are carried, the record's own newer schema and the higher
of its min_schema and 13, so newer firmware finds its record as it left it. Schema 10 (stage 1's raw struct) still loads, and migrates to 11 with
no change in memory (the step only changes the encoding). The longest possible payload
(`config_tlv_worst_case()`, every list full, carry full) fits a sealed slot: `CONFIG_TLV_WORST_CASE`
is checked at compile time, and a host test keeps the two equal.

### Option D: key-value log across several sectors

Replace the A/B record with a store like ESP-IDF's NVS or Zephyr's settings. Each setting is an
entry appended to a log spread over N sectors, and live entries are compacted into a fresh sector
when the log fills. Each entry is sealed on its own (28 B of overhead each), or entries are
sealed in batches.

- Fixes everything C fixes. Size is no longer a concern, and each setting is written on its own
  (only the changed key is appended).
- Costs a lot: new crash-safety arguments for compaction (today's A/B scheme is very simple to
  reason about), a much larger fuzz surface, more flash sectors below the history sector (by the
  `flashlayout.h` rule), and the most code of any option. Wear isn't a problem SOS has: a config
  save is rare.
- Only worth it if the configuration has to grow past a few KB. C with two-sector slots covers
  growth up to about 8 KB.

### Option E: C's design with a ready-made encoding (nanopb or CBOR)

The same as C, but with a library encoding instead of our own TLV: protobuf through nanopb (a
`.proto` file and a code generator), or CBOR through a small decoder.

- Protobuf gives unknown-field pass-through and version tolerance by design. It adds a generator
  step to the build and a dependency under `third_party/`.
- Our own TLV is about 300 lines we fully control, fuzz, and can show on the board. A library is
  more code to review than what it replaces, for a record of about 30 field types. It's worth
  considering only if other subsystems (mail, Lua state) end up wanting the same serialisation.

### Rejected: non-secret settings in a file on the card

The configuration has to work before a card is mounted. Wi-Fi, keys and time come up without one,
and the card's key depends on the owner secret, which is stored in the configuration. Splitting
the settings in two would add a second source of truth and a second migration problem.

## 5. Recommendation

**Option C, in stages.** Each stage can be merged and is useful by itself:

| Stage | Work | Useful alone |
|---|---|---|
| 0 | Golden fixtures for the ten current formats (§3.5) | Yes: guards the legacy reader through stages 1-4; negative tests after stage 5 |
| 1 | Format-3 header, migration chain, downgrade guard, health/state-dump fields (§3). Payload still the raw struct. **This is option A.** | Yes: metadata, semantic migrations, newer records kept on downgrade |
| 2 | TLV payload with the tag table, `SECRET`/`PROVISION` flags, unknown-tag pass-through, field-level repair. `fuzz_config` moved to the new decoder | Yes: removes the append-only rules, makes room for mail accounts |
| 3 | First real migrations: fold `wifi_ssid`/`wifi_password` into the networks list and drop `ssh_user` (needs D2) | Cleanup |
| 4 | dev-1 board run: upgrade from its current record, a downgrade/upgrade cycle (§3.4), a guard refusal, health output | Required before merging stage 2 |
| 5 | Remove the legacy reader once dev-1 is on format 3 (D7, §6.1) | Less code: one format to read |

Why C rather than B: B fixes the layout problems but still leaves older firmware unable to use
newer records. On a board that is flashed with older branches several times a day, being able to
read newer records is what actually removes the backup ritual. Why C rather than D: C keeps the
A/B scheme, which is simple and already proven, and grows enough for what is planned.

## 6. The one-time break

Whatever is chosen, firmware built before stage 1 can't read a format-3 record. It reports
`BAD_HEADER` and its first save may overwrite the newer record (both cases of §2.6), exactly as
it does today when the length changes. That is acceptable under the no-backward-compat rule.
Firmware with stage 1 reads every legacy record (format 1/2 and all ten lengths), migrates it,
and from then on downgrades are guarded (§3.3). Until all branches flashed to dev-1 include stage
1, keep backing up the config sectors before flashing (the dev-1 queue enforces this).

### 6.1 Removing the legacy reader (stage 5)

Done (#351 stage 5): `config_legacy.c`, `config_raw_t` and its helpers, and the schema 10 path
are gone; the first schema read is 11. Legacy and schema 10 records are bad headers, never
loaded or guarded, while a legacy *plain* header is still recognised so the scrub and the erase
after sealing remove it (it may hold the Wi-Fi password). The tests keep a frozen copy of the
raw layout (`tests/config_fixtures.h`) to build such records, and the fixtures are negative
tests now. The plan as it was written:

The format 1/2 reader lives only as long as the one board with a legacy record needs it
(D7). To make its removal a clean delete:

- In stages 1-4 it stays **isolated**: its own file, `src/core/config_legacy.c`, behind one
  entry point (`config_legacy_inspect()`: a format 1/2 slot in, a `sos_config_t` and the
  slot kind out). Neither the format-3 code nor the migration chain calls into its internals,
  and the shared helpers it uses (CRC, field checks) live outside it.
- Stage 5 deletes that file and its call. After that, a format 1/2 header is
  `CONFIG_SLOT_BAD_HEADER`: not a record. It isn't guarded either (§3.3 guards only records
  newer than the reader), so the next save may overwrite it.
- **The golden fixtures stay, as negative tests.** Each format 1/2 fixture must then be refused
  cleanly: kind `BAD_HEADER`, defaults loaded, nothing read past the header, no crash under the
  sanitizers. That checks the refusal path, which is what an old record now meets.
- **The consequence:** after stage 5, a record from an image built before stage 1 can't be
  read. A board coming back from such an image (or flashed with one, then upgraded again)
  starts unconfigured: no Wi-Fi, no keys, no owner secret, so its encrypted card won't mount
  until it is set up again and the card is opened with the key shown when it was formatted.
  This is acceptable under the no-backward-compat rule. Stage 5 waits until no branch flashed to
  dev-1 predates stage 1.

## 7. Decisions

All decided by the user on 2026-11-29: D1-D6 as recommended; D7 first as recommended, then
changed the same day (below). The other choices are kept for the record.

- **D1 Option:** C in stages (**decided**), A only, B, or D.
- **D2 Removing dead fields:** may stage 3 drop `ssh_user` and fold `wifi_ssid`/`wifi_password`
  into the networks list? **Decided: yes.** Only firmware from before #65 uses `ssh_user`, and
  it can't read newer records anyway.
- **D3 When a migrated record is saved:** at boot right after loading (as plain→sealed does
  today), or at the next config change. **Decided: at boot.** §3.4 already keeps the pre-migration
  record in the other slot, so saving at once costs no rollback.
- **D4 Downgrade guard:** keep newer records untouched until `config reset` (**decided**), or let
  older firmware overwrite them as today.
- **D5 Unknown tags (C):** keep and write back (**decided**), or drop on the next save.
- **D6 Invalid fields (C):** reset that field to its default and warn (**decided**), or reject
  the whole record as today.
- **D7 Legacy reader lifetime:** keep the format 1/2 reader permanently (about 100 lines, and it
  lets a board come back from any old image), or remove it once dev-1 has migrated
  (**decided**, the user, 2026-11-29: "Lets remove the old reader after dev-1 is migrated").
  Stage 5, §6.1.
