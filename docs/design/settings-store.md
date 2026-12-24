# Settings storage: design note

Status (2026-12-24): proposed, nothing built. The decisions wanted are in §9.

The user allows a break of the stored format and prefers a clean store to compatibility while only
development boards exist. This note replaces the storage part of
[config-format.md](config-format.md) and [wireguard.md](wireguard.md) §5.5.

**In short:** three records instead of two and a key sector, in the same six sectors: who the board
is, how it is set up, what the network may do. Each is stored as two identical copies. One table
describes every setting, and there is one way to save.

## 1. What is there today

Nine sectors at the end of flash, 4 KB each (`src/core/flashlayout.h`):

| Sectors | Store | Written |
|---|---|---|
| 2 | configuration, slots A and B | each saved setting, to the other slot |
| 2 | feature record, slots A and B | WireGuard's settings, `httpd on` |
| 2 | SSH host key, two copies | when it is made |
| 1 | root secret (open boards) | once |
| 1 | wrong console passwords | each wrong one |
| 1 | reset history, clock | each boot, each time sync |

The last three aren't settings and stay as they are.

**Configuration**, longest form in bytes, each field with its 4-byte header:

| What | Bytes | Read | Provisioned |
|---|---|---|---|
| 8 trusted keys, with their users | 1,520 | when SSH starts | yes |
| 5 Wi-Fi networks, country, power saving | 515 | before Wi-Fi | yes |
| 8 groups | 264 | login, card | no |
| 7 users, next uid | 160 | login, card | no |
| time zone | 110 | when shown | yes |
| time server, sync interval | 73 | time sync | yes |
| console password's verifier (**secret**) | 64 | console login | as a password |
| host name | 36 | before Wi-Fi | yes |
| owner secret (**secret**) | 36 | host key, card, mail | no: made by the board |
| hash of the approved TLS roots | 36 | first TLS use | yes |
| fixed address, DNS | 33 | before Wi-Fi | yes |
| write grouping | 22 | mounting the card | no |
| clocks (system, PSRAM, Wi-Fi, card) | 21 | right after the settings | no |
| glitch detector, two calibrations, card detect | 21 | early in the boot | yes |
| log rotation, `cron off` | 17 | later | no |
| fields of newer firmware, kept | 1,024 | never | no |

With the provisioned password (68, plain records only) that is 4,020 of 4,032 bytes. The Wi-Fi
passwords are sealed with the rest, but not marked secret.

**Feature record:** WireGuard 205 (two keys **secret**), the web server 5. Coming: the console on
the UART 5, the filter 208 (16 rules, 4 policies), routes with the tunnel's addresses and DNS 120,
perhaps more peers at about 170 each.

**On the card:** mail accounts, scheduled tasks, TLS roots, the web server's rules (#1548), scripts.
Each needs the card anyway, so they stay there.

**What depends on what:** root secret → configuration → owner secret → host key, feature record, the
keys of encrypted cards and of mail passwords, and the id in a card's `/sys/owners`.

## 2. What is wrong with it

1. **Full.** 12 bytes are left, and a quarter of the record is held for fields of newer firmware.
2. **Damage looks like "nothing saved" or like an older state.** A damaged slot counts as empty, and
   the slot before it is used. That can bring back a removed key or an old password, and the filter
   can't work with it: it has to be closed when its rules are damaged, and open when there never
   were any.
3. **Four formats** for the same job: configuration, feature record, host key, plain provisioning.
4. **Every command saves in its own way**, and changes the live settings first. On an update's
   trial, six kinds of command had to be refused one by one (ota.md §6).
5. **What can't be replaced is rewritten all the time.** The owner secret goes through every save of
   a host name.

## 3. The options

| | A. One record, two sectors a slot | B. Several records of one sector | C. A key-value log |
|---|---|---|---|
| Room | about 8 KB for all | about 4 KB each | grows by the sector |
| Flash | 4 sectors, host key 2 more | 2 per record | 3 or more, one always empty |
| Static RAM on the Pico 2 W | **+8 KB** (two buffers) | none more: one record at a time | about as today |
| A power cut | easy to reason about | the same, per record | cleaning up moves live entries: the hard part |
| One part damaged or newer | everything is lost | the others work | one entry is missing, **which looks like "never set"** |
| Settings saved together | always | within a record | needs a commit of its own |
| New code | little | little | most, and the largest to fuzz |

**B.** What has changed since config-format.md §4 chose one record with a tag list: it was written
for one consumer and expected about 500 bytes. Now the network's rules need an answer of their own
when they can't be read, and keys of one feature shouldn't sit in the settings everyone reads. The
tag list itself has worked well and stays. C's reasons don't apply: saves are rare, and nothing
planned needs more than 4 KB.

**Elsewhere.** ESP-IDF's
[NVS](https://docs.espressif.com/projects/esp-idf/en/latest/esp32s2/api-reference/storage/nvs_flash.html)
and Zephyr's [settings over NVS or
ZMS](https://docs.zephyrproject.org/latest/services/storage/settings/index.html) are logs: general
libraries for many small values that change often, with a sector kept free for cleaning up. U-Boot's
[redundant environment](https://lists.denx.de/pipermail/u-boot/2017-January/279357.html) is two
whole copies with a checksum and a counter, close to what SOS does. SOS has few values and rare
changes, so it is on U-Boot's side.

## 4. The three records

| Record | Sectors | Holds | Longest | Left of 4,036 |
|---|---|---|---|---|
| **identity** | -1, -7 | owner secret, SSH host key, WireGuard private key: what the board made itself and can't get back | 292 | 3,744 |
| **system** | -3, -2 | the rest of today's configuration, `httpd on`, the console on the UART | 2,902 | 1,134 |
| **network** | -9, -8 | the filter, routes, the tunnel's peer, addresses and DNS | 497 (4 peers: about 1,010) | 3,539 |

- **identity** is written when something in it is made: about three times in a board's life. It is
  sealed under a key from the root secret. The other two are sealed under a key from the root secret
  and the owner secret, so erasing the identity makes them unreadable.
- **system** is what a board needs to start and let someone in. The small switches of features go
  here, not into a fourth record: with the 1,024 bytes for newer fields gone (§5), 49 bytes don't
  matter. A feature with a list of its own gets a record of its own: a table and two sectors.
- **network** is read before Wi-Fi starts. Its keys are given to WireGuard only, as today.
- Nothing here needs a card. The limits stay: 16 rules, 8 routes, 8 keys, 7 users, 8 groups, 5
  networks.

The build fails if a record's longest form leaves less than 512 bytes: room for what newer firmware
adds, which older firmware has to carry.

**RAM on the Pico 2 W:** the two 4 KB buffers stay and serve all three. The settings in memory
shrink by about 1 KB, and the 4 to 8 KB taken from the heap at each use of the feature record are
gone.

**Changes that touch two records**, and a power cut between the two saves:

| Change | Order | After a cut |
|---|---|---|
| first `setup` | identity, system | an owner and no settings: run it again, the identity is kept |
| provisioning | the tool writes a plain system record; at boot: erase network, new identity, seal system | the plain record is still there: done again from the start |
| first `wg setup` | identity (the key), network | a key without a peer: run it again, the key is kept |
| `config reset` | identity, system, network | without the identity the others don't open; the next boot erases them |

Everything else is in one record: deleting a user takes their keys and group memberships along in
the same save, and rules and policies are saved at once. For a tunnel as the default route, the
filter's policy and the route could even be one save.

## 5. How a record is stored

**The header** (32 bytes, never sealed): magic, format, which record, sealed or plain, number of the
save, length, writing firmware, time, checksum over all of it. Its layout is the same in every
format to come, so any firmware can tell "newer" from "damaged". The header is covered by the seal,
so a record can't be passed off as another one.

**The contents** are a list of fields as today (tag, length, value). A field at its default isn't
stored.

- A field this firmware doesn't know is copied from the stored record at each save, not held in RAM.
- A tag never changes its meaning or length. Something new gets a new tag. So `schema`, `min_schema`
  and the chain of migrations go away; `format` is raised only when the list itself changes.
- A value out of its bounds goes back to its default and is reported, in system. In network the
  record counts as damaged: a rule that is dropped silently is a hole.

**Two identical copies.** A save writes the first copy, then the second, with the same bytes (if one
is known to be bad, that one first). Today's alternating slots hold the new state and the one
before.

| Power is cut | What is there | At the next boot |
|---|---|---|
| while the first copy is written | first damaged, second old | the old state |
| between the two | first new, second old | the new state: the higher number wins |
| while the second is written | first new, second damaged | the new state |

At boot a copy that is damaged or older is written again from the good one, byte for byte. After
that:

- **One damaged sector loses nothing**, and never brings back an older state: a removed key stays
  removed.
- **"Never saved" is told from "damaged"** without a mark elsewhere. A first save writes copy 1,
  then copy 2, and erasing goes the other way round. So if neither copy is whole: with copy 2 empty
  nothing was ever saved, otherwise it is damage.
- **The cost:** two erases for each save instead of one, about 45 ms each on our boards (400 ms at
  worst by the datasheet), with a pass of the main loop in between. Settings are saved a few times a
  day at most; a sector stands about 100,000 erases.
- **What is given up:** the state before the last save, which older firmware could sometimes go back
  to (§7).

What a record that can't be used means:

| | Never saved | Damaged | Newer format |
|---|---|---|---|
| identity | a new board: anything left in the other two is erased | the board starts closed and without settings; `config reset` at the console starts over | the same, nothing is written over |
| system | not set up | not set up, and says why; `setup` replaces it and keeps the identity, so cards still open | not set up, nothing is written over |
| network | the defaults | **closed**, no routes, no tunnel, until `fw reset` at the console | closed, until newer firmware or `config reset` |

`fw reset` clears the filter's settings alone if the record is good, and the whole record if it is
damaged. The tunnel's private key survives either. Beside `setup`, `fw reset` and `config reset`,
nothing is saved over a damaged record, and nothing but `config reset` over a newer one, so no other
feature can turn "damaged" into "never saved".

**Not protected against:** someone who can write the flash can put back an older pair of copies, or
erase one. That is so today, and only a counter in hardware would change it.

## 6. One table, one way to save

**The table** has a row for each setting: record, tag, type, place in memory, bounds or a check
function, default, secret or not, provisioned or not, and for lists the most entries. From it follow
loading, saving, the bounds, the longest form (checked at build time), what the provisioning tool
accepts, and the list in the documentation. It extends `config_tlv_fields[]`. A field of bytes must
say whether it is a key, as today.

**The save** is one call for all: `settings_change(record, fn, arg)`.

1. **May this record be saved now?** Refused on an update's trial, while a health check forbids
   sealing, without a root secret, and over a damaged or newer record. Nothing has changed yet.
2. `fn` changes the settings in memory; the bounds and the size are checked.
3. Both copies are written.
4. If 2 or 3 fails, the settings in memory are read back from flash, so what runs is what is stored.

The caller gets a reason to print. Today a failed save leaves the change in place "until a reboot".

**The flag for commands.** Some commands do more than save: `user add` makes a home on the card,
`group add` gives out a gid that files then carry. They must be refused before that, so the table of
settings isn't enough. Command words that save get a flag, `SHELL_SAVES`, beside `SHELL_ROOT`, and
the shell asks question 1 before it runs them. A host test fails if a command that reaches
`settings_change()` hasn't got the flag and isn't on a short list of exceptions with their reasons
(`wg off` and `httpd off` still stop what runs). That replaces OTA's list of commands. It also
refuses harmless ones on trial, such as `hostname`, which today hold until the restart (decision 4).

Underneath, `flashop_run()` goes on refusing the stores by their id on trial, as the last line. What
the boot itself wants to write on trial (a repaired copy, a sealed provisioning record) waits until
the image is kept.

## 7. Getting there

**A clean break: each board is provisioned again over USB**, and no code reads the old formats. A
converter would keep about 2,000 lines of old readers alive for three boards.

| | At the change |
|---|---|
| root secret, wrong-password count, history | stay |
| Wi-Fi, host name, trusted keys, time zone, console password | from the board's settings file, as at any provisioning |
| users, groups, clocks, other settings | typed again. Users in the order of their uids, or their files belong to someone else |
| SSH host key | new: `ssh-keygen -R` on each computer |
| WireGuard | set up again, and the new public key given to the peer (dev-1, dev-3) |
| a plain card | keeps its files; `sd adopt` once |
| **an encrypted card** | **can't be opened any more.** Copy off what is wanted first; formatting it is the user's to do or approve then. `sd info` shows which cards those are; dev-1's was one on 2026-12-17 |
| mail accounts | their passwords are sealed with the old owner secret: add the accounts again. The mail stays |

- **An update over the network can't cross it.** The new image finds no settings where there were
  some, isn't well, and the board goes back after 5 minutes with nothing written. So dev-3 gets this
  one over USB.
- **Going back** to older firmware means provisioning again: it takes the new records for none.
- **Later changes** don't need any of this: new tags are added, older firmware carries them, and
  `update back` works.

**Deleted:** the record code of `config.c`, `featrec.c`, `featstore.c`, `keysector.c`,
`hostkey_record.c`, the schema numbers and migrations, the test build that writes a newer schema,
the retired key page.

**Final once a production board exists:** the header, the six sectors, the tags, the labels the keys
are derived with. From then on a change of format needs a reader for the old one.

## 8. Steps

One PR each, with an independent review.

1. **One way to save:** `settings_change()` and `SHELL_SAVES` over today's stores. No change of
   format. Test: every command that saves has the flag or a reason; a refused save leaves settings,
   card and memory as they were.
2. **The record:** `src/core/record.c`, pure C, used by nothing yet. Tests: power cut at every byte
   of every write and at every erase, in a save, a first save, a repair and a reset; each byte of a
   copy damaged in turn. A fuzzer for the loader.
3. **The table**, for all three records, with the longest forms checked at build time. A fuzzer for
   the fields.
4. **The change-over:** the boards, the provisioning tool and `health` use the new store; the old
   code goes. This is the break. Board runs on dev-1, dev-2 and dev-3: provisioning, reboots,
   `config reset`, an update and back.
5. **The filter and the routes** are built on it (firewall.md, routing.md). Until step 4 they
   shouldn't save anything.

## 9. Decisions

| # | Question | Recommendation |
|---|---|---|
| 1 | One larger record, several, or a log | **Three records**, in the six sectors used today (§3, §4) |
| 2 | Two identical copies, or new and previous as today | **Identical**: no older state comes back, and damage can be told. It costs a second erase, about 45 ms, for each save (§5) |
| 3 | Move the owner secret, the host key and WireGuard's private key into a record of their own | **Yes**: what can't be replaced is no longer rewritten with every setting |
| 4 | On an update's trial, refuse every command that saves, or let harmless ones hold until the restart | **Refuse all**: one rule. `update keep` comes first |
| 5 | Provision the three boards again, or write a converter | **Provision again** (§7). It costs the host keys, the tunnels' keys, the mail passwords and any encrypted card's contents not copied off |
| 6 | When | **Before the filter and routes are built**, as they need §5's answer to damage |
