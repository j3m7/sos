# Settings storage: design note

Status: decided by the user on 2026-12-24 (§8). Steps 1 to 4 of §7 are built, and the three
development boards run it since that day. Of step 5 the filter's rules are saved; the routes are next.

The user allows a break of the stored format and prefers a clean store to compatibility while only
development boards exist. This note replaces the storage part of
[config-format.md](config-format.md) and [wireguard.md](wireguard.md) §5.5.

**In short:** three records in the six flash sectors used today: whose board it is, how it is set
up, what the network may do. Each is stored as two identical copies. One table describes every
setting, and there is one way to save.

Words used here: a record is **sealed** when it is encrypted and protected against change with a key
of this board. The **owner secret** is a random number made at the first setup; host key, encrypted
cards and mail passwords depend on it. New firmware is **on trial** until it has shown that it works
([ota.md](ota.md)).

## 1. What there is today

Nine sectors of 4 KB at the end of flash:

| Sectors | Store | Written |
|---|---|---|
| 2 | configuration, the new state and the one before | with each saved setting |
| 2 | feature record, the same way | WireGuard's settings, `httpd on` |
| 2 | SSH host key, two copies | when it is made |
| 3 | root secret; wrong console passwords; reset history | not settings: they stay as they are |

**The configuration** takes up to 4,020 of its 4,032 bytes:

| What | Bytes |
|---|---|
| 8 trusted keys with their users | 1,520 |
| 7 users, 8 groups | 424 |
| 5 Wi-Fi networks, country, power saving | 515 |
| time zone, time server, fixed address, DNS, host name | 252 |
| owner secret (**secret**) | 36 |
| console password, in a form that can only be checked (**secret**) | 64 |
| the same as provisioned, in an unsealed record only | 68 |
| approved TLS roots, clocks, card, log, detector, calibrations | 117 |
| held free for fields of newer firmware | 1,024 |

**The feature record** has WireGuard (205, two keys **secret**) and the web server (5). Coming: the
console on the UART (5), the filter (208: 16 rules, 4 policies), routes with the tunnel's addresses
and DNS (120), perhaps more peers (about 170 each).

**On the card**, and staying there, as each is of no use without it: mail accounts, scheduled tasks,
TLS roots, scripts, the web server's rules (#1548).

## 2. What is wrong with it

1. **It is full.** 12 bytes are left.
2. **Damage looks like "never saved", or like an older state.** A damaged copy counts as empty and
   the one before it is used. That can bring back a removed key or an old password. The filter can't
   work with it at all: damaged rules must close the network, no rules must not.
3. **Three formats and three sets of code** for the same job.
4. **Each command saves in its own way** and changes the settings in use first. On trial, six kinds
   of command had to be refused one by one.
5. **What can't be replaced is rewritten all the time:** the owner secret goes through every save of
   a host name.

## 3. The options

| | A. One record of two sectors | **B. Several records of one sector** | C. A log of single values |
|---|---|---|---|
| Room | about 8 KB for all | about 4 KB each | grows by the sector |
| Static memory (Pico 2 W) | **8 KB more** | about 1 KB less than today | about as today |
| After a power cut | simple | simple | hard: old values are moved to make room |
| Damage | takes everything | takes one record | takes one value, **which then looks never set** |
| New code | little | little | the most |

**B.** config-format.md chose one record when it had one user and about 500 bytes. Now the network's
rules need their own answer to damage, and WireGuard's keys shouldn't lie among the settings
everyone reads. C is how ESP-IDF and Zephyr do it, for many small values that change often. SOS has
few that change rarely, and nothing planned needs more than 4 KB.

## 4. The three records

| Record | Holds | Longest | Left of 4,036 |
|---|---|---|---|
| **identity** | owner secret, console password, SSH host key, the WireGuard key the board made | 356 | 3,680 |
| **system** | the rest of the configuration, `httpd on`, the console on the UART, whether code is copied to flash, the Wi-Fi chip's tries of a frame, the Wi-Fi networks' stored keys | 3,420 | 616 |
| **network** | filter, routes, the tunnel's peer, addresses and DNS, an imported key, the board's own Wi-Fi network | 664 (4 peers: about 1,180) | 3,372 |

- **The identity** is sealed with the root secret, the other two with the root secret and the owner
  secret. Without the identity nothing else opens, and it is written only when one of its parts is
  made or the password changes.
- **The console password belongs to it.** Otherwise someone at the USB port could erase the system
  record alone, set the board up again and own its encrypted card. As it is, a lost system record
  still asks for the password.
- **The system record** also takes the small switches of features. One with a list of its own gets
  its own record: two more sectors.
- **The network record** is read before Wi-Fi starts.

The build fails if less than 512 bytes would be left in a record at its longest, for what newer
firmware adds.

**Where they are:** in the six sectors that hold today's settings and host key, counted from the end
of flash (`SETREC_SECTOR_FROM_END` in `src/core/setrecords.h`). Final, as the format is.

| Sector from the end | Holds |
|---|---|
| 1, 2, 3 | copy 1 of network, system, identity |
| 4, 5, 6 | the root secret, the count of wrong passwords, the reset history: as today |
| 7, 8, 9 | copy 2 of network, system, identity |

- The two copies of a record are far apart, so no erase that goes a sector too far takes both.
- An RP2350 A2 that is flashed with a `.uf2` erases the last sector of a 16 MB flash (RP2350-E10):
  that is one copy of the network record, and the boot writes it again from the other.

**Changes that touch two records.** Each is made so that a power cut in between does no harm:

| Change | Order | After a cut in between |
|---|---|---|
| `setup` | identity, system | the new password counts, the settings don't yet: run it again |
| first `wg setup` | identity, network | a key without a peer: run it again, the key stays |
| provisioning | below | starts again by itself |
| `config reset` | identity, then the others | without the identity the others don't open. Cut before the identity is gone, nothing was reset: run it again |

All else is one save: a user goes together with their keys and group memberships; rules, policies
and routes change together.

**Provisioning over USB:** the tool erases all six sectors and writes one unsealed system record, as
copy 1, in one load (`tools/host/mkconfig.c`). At boot an open board that finds one makes a new
identity, seals the settings into the *other* copy first, and only then writes over the unsealed
one. Until that is done the unsealed record counts before all others, and is never copied. A
console-only board ignores it, as today, but its settings are gone by then: provisioning wipes one.

## 5. How a record is stored

**A header** says which record it is, its format, number, length, writer and checksum, and is never
encrypted. Its layout stays the same for good, so that any firmware can tell "newer" from "damaged".
After it comes a list of fields, as today.

**How a copy is known to be good.** By two checks, the same as in today's configuration:

- **A checksum** (CRC-32) in each copy, over the header and the contents as they are stored. It
  finds damage: a torn write, a worn sector, a flipped bit. It needs no key, so even a board that
  can't open a record can tell whether it is whole. It doesn't stop anyone who changes the record on
  purpose.
- **The seal** (AES-GCM: a 16-byte tag, and 12 bytes that differ each time) covers the same bytes
  and can only be made with this board's key. It finds a changed record, one from another board, and
  one put in another record's place. A provisioned record is unsealed until its first boot, so until
  then it has the checksum only.

From now on both are checked on both copies at boot, before a copy is used to repair the other, and
in `health`, which names the bad one. Each copy is also **read back and checked right after it is
written**, before the other is touched:

| The check after writing fails for | Then |
|---|---|
| the copy written first | the other is not touched and the save fails. If the other holds the old state, the first is written again from it |
| the copy written second | the save counts, `health` warns, and the next boot repairs it |

If a sector stays bad, `health` shows an error and later saves are refused: writing over the only
good copy would risk everything at a power cut. `config reset` is not refused: it erases what it
can, and says if a sector would not erase, as what it holds may come back.

Provisioning differs: nothing is ever copied from the unsealed record. If that one can't be written
over, the save fails, `health` shows an error, and nothing else is made under the new owner.

**Two identical copies.** A save writes copy 1, then copy 2, in the same call. If one is bad or
older than the other, that one goes first, so that a cut never leaves only the older state.

| Power is cut while | Left | At the next boot |
|---|---|---|
| the first is written | first damaged, second old | the old state |
| the second is written, or just before | first new, second damaged or old | the new state: the higher number counts |

The boot then writes the bad or older copy again from the good one. So:

- **One bad sector loses nothing, and no older state comes back.** A removed key stays removed.
- **"Never saved" can be told from "damaged":** never saved means that no copy is whole and copy 2
  is empty, every byte 0xff. The first save writes copy 1 first, a save over two bad copies too, and
  erasing starts with copy 2.
- **The price** is a second erase for each save. The main loop stands still for about 90 ms, not 45,
  and each sector is erased at every save, not every other one. They last about 100,000. So a value
  that is set again isn't written, if both copies are good. The state before the last save is no
  longer kept.

**What can't be used, and what happens then:**

| | Never saved | Damaged | Newer |
|---|---|---|---|
| **identity** | a new board | no settings, and no sealed data opens. Like a new board it has no password: whoever is at the console can set it up as a new owner | the same, but `setup` refuses: only newer firmware or `config reset` ends it |
| **system** | not set up | not set up; `setup` replaces it, cards still open | not set up |
| **network** | the defaults | **closed**: no filter opening, no routes, no tunnel, until root's `fw reset` or `route reset` | **closed**, until newer firmware or `config reset` |

- **Newer** is a higher format number in the header, whether the record opens or not, and whatever
  opens but which this firmware can't take exactly: an unknown field, a longer list, a value out of
  bounds, something in a place that has no use yet. So nothing is dropped silently, and nothing is
  written over it. A new field can be marked harmless to ignore; older firmware then uses the record
  and keeps the field. One thing is left out on loading: a Wi-Fi network's stored key (such a
  field, `src/net/README.md`, "The stored key") that has no network to go to. Older firmware keeps
  the keys as they are while it removes a network or makes it an open one; a second key for a
  network is left out the same way. Such a key stays in the sealed record until this firmware
  next saves it.
- **What no firmware writes is damage:** a wrong length, a field twice, an unsealed secret, one part
  of the password without the others; in the network record also an impossible address or port, and a
  route or an interface's policy twice.
- **So that an upgrade never reads an old record as newer:** the table and its bounds are the same
  in every build, bounds only ever widen, and retired field numbers stay in the table. What depends
  on the board, such as a pin that is taken, is checked where it is used.
- **A whole record that doesn't open** is damaged. If it **couldn't be tried** (no memory, a failed
  health check), the network stays closed, the console stays locked and the next start tries again:
  nothing is erased, repaired or offered for reset.
- **A boot erases nothing just because it can't use it.** What an earlier owner left is erased only
  right before a new identity is made, whatever makes it, and never the unsealed record. If a sector
  of the system or network record doesn't erase, the new identity is made all the same, provided that
  no copy is whole any more: nothing of it can come back. A worn network sector then costs the network
  settings, not `setup`.
- `fw reset` clears the filter alone, `route reset` the routes, and either the whole record if it is
  damaged; the command says so. The board's own WireGuard key survives.

**Not protected against:** someone who can write the flash can put back an older pair of copies, or
erase the network record alone, which gives its defaults. The first is so today, and only a counter
in hardware would change it.

## 6. One table, one way to save

**The table** has a row for each setting: field number, type, bounds, secret or not, in an unsealed
record only or not, longest list. Loading, saving, the bounds and the size check follow from it. A
setting at its default isn't stored: every default is zero, empty or off, and the host name's (`sos`)
is put in by whoever loads. The rows are in `src/core/setrecords.c` and `src/net/net_settings.c`.

**One call saves:** `settings_change(fn, arg)`, and the same for the network record. Commands don't
see which record a setting is in.

1. May this record be saved now? Not on trial, not if a health check forbids it, not over a damaged
   or newer record (`setup`, `fw reset` and `route reset` may replace a damaged one, only `config reset` a newer
   one).
2. `fn` changes a copy, taken from the heap for the moment (up to 2.8 KB), and the bounds are
   checked.
3. Both copies in flash are written and checked. Then the change takes effect.

If anything fails, nothing has changed, neither in flash nor in use. **Except for turning off and
taking away:** `wg off`, `httpd off` and a removed key take effect at once even if they can't be
saved, and the command says that they come back with a restart. (`user del` also changes the card,
so it is refused.) What a failed write leaves is in §5.

**Commands that do more than save**, such as `user add` (a home on the card) or `group add` (a
number that files then carry), must ask question 1 before they start. They get a flag beside
`SHELL_ROOT`, and the shell asks for them. A test lists every command that saves without the flag,
with the reason. `rootsecret`, `poweroff --halt` and `update install` keep refusals of their own, as
they don't save settings. `sd format` asks only if there is no identity yet.

**On trial** nothing is saved, repaired or sealed until the new firmware is kept. A network record
that was usable before and isn't now counts as "not well", so the board goes back: otherwise it
could keep firmware that nobody can reach.

`update keep` refuses such firmware too, and any that finds no owner secret where the one before had
one: `update: not kept: this firmware can't read the settings the one before had; 'update back'
returns to it`. Missing Wi-Fi or keys alone don't refuse it. (`updrun_keep()`, with the test the
trial uses; a case beside `an_image_that_lost_the_settings` in `tests/test_updrun.c`.)

## 7. The change-over

**Each of the three boards is provisioned again over USB**, and no code reads the old formats. A
converter would keep all the old readers and their tests, for three boards.

| | |
|---|---|
| Wi-Fi, host name, keys, time zone, console password | from the settings file, as always |
| other settings, TLS roots approved on the board, groups | typed again |
| users | made again, but their numbers can differ, and files on the card go by number. A home stays with its user only if name and number are both the same; `sd adopt` gives every other to root |
| scheduled tasks | switched off by `sd adopt`: switch them on again |
| SSH host key | new: each computer refuses to connect until its old line is removed (`ssh-keygen -R`) |
| WireGuard (dev-1, dev-3) | set up again, and the peer needs the new public key |
| mail accounts, `irc setup` | type their passwords again: `mail add`, `irc setup`. The mail stays |
| **an encrypted card** | the board can't open it any more. A PC still can, with the key shown when it was formatted. **Without that key, copy off what is wanted first.** Formatting it is the user's to do. `sd info` tells: on 2026-12-24 dev-3's was encrypted, dev-1's plain, dev-2 had none. A plain card's files stay readable |

- **Not by an update over the network:** the new firmware would find no settings, count as not well,
  and the board would go back. dev-3 gets this one over USB.
- **Going back** to older firmware means provisioning again.
- **Later changes** only add fields and need none of this. Once a production board exists, the
  header, the sectors, the field numbers and the way keys are made are final, and a new format needs
  a reader for the old one.

**Steps**, one PR each, reviewed:

1. One way to save, over today's stores.
2. The record, used by nothing yet. Tests: a power cut at every byte and every erase of a save,
   first save, repair, reset and provisioning; each byte damaged. A fuzzer for reading it.
3. The table for the three records. A fuzzer for the fields.
4. The change-over: boards, provisioning tool, `health`, the trial's and `update keep`'s checks
   (§6). The old code is deleted. Runs on all three boards. Checked where they are used, not in the
   table: the tunnel's peer name and addresses (`wg_conf.c`), a pin that is taken. The filter loads
   on top of its own defaults; if its rules don't load, no saved policy is applied.
5. Then the filter and the routes are built on it.

## 8. Decisions

| # | Question | Decided (2026-12-24), as recommended |
|---|---|---|
| 1 | One larger record, several, or a log | **Three records** (§3, §4) |
| 2 | Two identical copies, or the new state and the one before | **Identical**: damage can be told, and nothing old comes back, for 45 ms more a save (§5) |
| 3 | The owner secret, console password, host key and WireGuard key in a record of their own | **Yes** (§4) |
| 4 | On trial, refuse every save, or let harmless settings hold until the restart, as now | **Refuse**: one rule, and `update keep` comes first (§6) |
| 5 | Provision the three boards again, or write a converter | **Provision again**, at the cost listed in §7 |
| 6 | When | **Before the filter and the routes** save anything: they need §5's answer to damage |
