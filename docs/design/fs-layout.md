# SD card layout: /sys and /var — design note

> **Since [users.md](users.md) step 5:** "console only" in this note means *root's*: the
> serial console, or an SSH login as root. Only the six things of users.md §8.2 (`setup`,
> `config reset`, `passwd`, `rootsecret forget` and `burn`, `poweroff --halt`) are the serial
> console's alone. Where this note gives a reason that needed the console ("SSH can't
> ..."), read it for an ordinary user's SSH session.

Decision (the user, 2026-11-29): **data SOS keeps on the card moves into two trees. `/sys`
holds system data, which SOS manages: logs, manual pages, the time zone bundle. `/var` holds the
owner's settings and data: trusted roots, mail accounts, mail, Lua scripts.** Everything else on
the card is root's to hand out (permissions.md §5): each user has a home, `/home/<name>`.
Protection becomes three rules instead of a list of names. Each file is written in a staging
directory with the same protection as its target, below `/var` the stager's own (one per user),
then moved into place, and the staging directories are emptied at mount.

The flash stores (configuration, host key, root secret, wrong-password count, history) are not
in the file system and don't change here.

Status (2026-11-29): built and merged. Phase 1, this note (#414); phase 2, paths, the
protection rules, the console `--from` installs and the move of dev-1's card (#420); phase 3,
staged writes and the sweep at mount (#424); phase 4, the `sd format` skeleton (#425). The
layout and decisions D1-D4 were approved by the user. Reviewer reviewed the layout and the
phases, and Email Support the mail parts (their points are in §3, §4 and §7). Open, outside
this work: the Lua security model (#413, #415), and whether `config reset` should delete
`/var/conf` (§10). Where the code differs in detail from this note, the code and its comments
(src/core/cardpaths.h, src/files/path.h, src/files/stage.h) are the reference.

Since ext4 phase 4 (2026-12-17, [ext4.md](ext4.md) §17) the card is ext4 only: §3's name rules
and §4's replace below say what they are now, and what they were over FatFs.

## 1. What the card holds today

From a catalog of every datastore (main `7ae2e5a`, plus #400):

| Store | Path | Who may change it | Replace strategy |
|---|---|---|---|
| Logs | `/var/log/{syslog,kern,auth,daemon,user}.log` + `.1`, `.rotated` | console only (`/var`, `/var/log`) | append; `.rotated` rewritten in place |
| Extra TLS roots | `/certs/roots.pem` | console only (`/certs`) | `.part` + `files_install_part()` (`.old` aside) |
| Time zone bundle | `/tz/zones.bundle` | **anyone** (SFTP, SSH, Lua) | `zones.~new`, old → `zones.~old`, rename |
| Manual pages | `/man/<topic>.txt` | **anyone** | `.~new`, **unlink the old page, then rename** |
| Lua modules | `/lib/?.lua`, `/lib/?/init.lua` | anyone | — |
| Autorun | `/autorun.lua` | anyone | — |
| `sd test` file | `/sos-test.txt` | console (`sd test`) | deleted unless `keep` |
| Mail accounts (#400) | `/mail/_accts/<name>` | console only (`/mail`, `/mail/_accts`) | write beside, rename |
| Mail, sync state (designed) | `/mail/<account>/…`, `…/.sos/<folder>.state` | anyone | `.part` + rename |

What this note fixes:
- **Protection is a hard-coded list of names.** `path_is_protected()` matches `/certs`,
  `/var` + `/var/log` and `/mail` + `/mail/_accts`, and `tests/fuzz/fat_model.h` repeats the
  list.
- **Files that change what the board does are writable from SSH:** the time zone bundle and the
  manual pages.
- **There are five ways to replace a file.** Two of them (man, Lua `rename_to`) delete the old
  file before renaming the new one in, so a power cut leaves neither.
- **Nothing sweeps leftovers.** Stray `.part`, `.~new` and `.~edit` files stay, and a stale
  `roots.pem.old` blocks `tls roots add` until someone removes it by hand.
- **Paths are scattered.** `"/certs"` appears in three files, `/var/log` is defined twice, and
  the tools repeat `/man` and `/tz`.

## 2. The layout

Every directory is root's, at the mode in brackets (permissions.md §5, from step 3 of its §15:
stored and shown, checked from step 7), but the users' own. `sd format` makes it with
`/sys/owners`, the configuration's id (permissions.md §6), and every mount of an adopted card
puts it right (`owners_mount()`, `src/files/owners.c`).

```
/                            [0755]
├── home/                    [0755]
│   └── <name>/              a user's home, theirs [0700]: made at `user add` and at mount
├── sys/                     system data: SOS manages it
│   ├── owners               the configuration's id (permissions.md §6)
│   ├── log/                 syslog, kern.log, auth.log, daemon.log, user.log (+ .1), .rotated [0700]
│   ├── man/                 <topic>.txt
│   ├── man.tgz              the last complete `man install`'s archive (#979, #991)
│   ├── tz/                  zones.bundle
│   └── tmp/                 staging for /sys [0700]
├── var/                     the owner's settings and data
│   ├── conf/                settings, console-only
│   │   ├── tls/roots.pem    extra trusted roots (approval hash still in the config record)
│   │   ├── mail/<name>      mail accounts (format and sealing as in #400) [0700]
│   │   ├── cron.tab         the scheduled entries, private [0600]
│   │   ├── httpd.conf       the web server's rules, if any (httpd.md §8)
│   │   └── tmp/             staging for /var/conf [0700]
│   ├── mail/
│   │   ├── <account>/       Maildir++: cur/ new/ tmp/, .<folder>/{cur,new,tmp}/, .Drafts/
│   │   ├── _state/<account>/<folder>.state   sync state, outside the Maildir tree
│   │   ├── _drafts/<account>/<draft>          drafts for mail send (email-send.md §2)
│   │   ├── _out/<account>/<message-id>.eml    a sent message's record until it's in Sent
│   │   └── _saved/<account>/<file>            parts written by mail save (email-mime.md §7)
│   ├── lua/
│   │   ├── lib/             modules (package.path)
│   │   └── autorun.lua
│   ├── man/                 the added manual pages, <topic>.txt (#979)
│   ├── www/                 root's pages for the web server (httpd.md); a user's are in ~/public_html
│   ├── inbox/               files uploaded for a console install (man.tgz, zones.bundle) [1777]
│   └── tmp/                 [0755]
│       └── <uid>/           a user's staging for /var/mail and /var/lua, theirs [0700]; root's 0
├── lost+found/              ext4's [0700]
└── everything else          root's to hand out
```

| Today | New |
|---|---|
| `/var/log/*` | `/sys/log/*` |
| `/man/*.txt` | `/sys/man/*.txt` |
| `/tz/zones.bundle` | `/sys/tz/zones.bundle` |
| `/sos-test.txt` | `/sys/tmp/sd-test` |
| `/certs/roots.pem` | `/var/conf/tls/roots.pem` |
| `/mail/_accts/<name>` | `/var/conf/mail/<name>` |
| `/mail/<account>/…` (designed) | `/var/mail/<account>/…` |
| `/mail/<account>/.sos/<folder>.state` (designed) | `/var/mail/_state/<account>/<folder>.state` |
| `/lib/…` | `/var/lua/lib/…` |
| `/autorun.lua` | `/var/lua/autorun.lua` |

Decided by the user, each as recommended:
- **D1: logs in `/sys/log`.** They are the system's own record. The usual Unix place is
  `/var/log`; this layout deliberately departs from it, to keep the split between system data
  and the owner's.
- **D2: trusted roots in `/var/conf/tls`.** Which roots to trust is the owner's choice, recorded
  by the approval hash in the config record. It is a setting, not system data.
- **D3: mail accounts in `/var/conf/mail/<name>`.** All settings sit in one protected tree, and
  the mail tree has no reserved `_accts` name. `_state` is reserved under `/var/mail` and can't
  be an account name (`[a-z0-9-]`, `src/mail/account.h:56`). Later, a default-account file
  under `/var/conf/mail` gets a name that can't be an account's either, such as `_default`
  (Email Support).
- **D4: `/var/lua` stays writable from SSH, as today.** Its protection is deliberately
  unchanged. The user, on #413: the Lua security model needs work of its own, and changing it
  here would be premature. This work moves the paths only. #413 stays open for that later
  design (§7).

Moving the sync state out of the Maildir tree also fixes a clash in the mail design: a server
folder named `sos` would have mapped onto the `.sos/` state directory, and PC Maildir readers
would list `.sos` as a folder.

## 3. Protection

Three rules replace the list:

| Rule | Covers | Who may change it |
|---|---|---|
| `/sys` and everything below | logs, pages, zones, `/sys/tmp` | SOS's own commands (§3.1); file commands only on the console |
| `/var` itself | renaming or removing `/var` | console only |
| `/var/conf` and everything below | roots, mail accounts, `/var/conf/tmp` | console only |

`/var/mail/**`, `/var/lua/**`, `/var/man/**` (the user's own pages, #979), `/var/inbox` and
`/var/tmp` stay writable from any shell, SFTP and Lua.
*(`files_write_allowed()` is gone since permissions.md step 7: the file layer tests owner and mode.)* `path_is_protected()` matches `sys` as the first
component, `var` with no second component, and `var` + `conf`, reading a name as the card does:
its bytes, so `/SYS`, `/sys.` and `/sys\x` are other names, and `..` can't get past it. (Over
FatFs the rules also read `\` as a separator and ignored case and trailing dots and spaces, with
`test_path_fatfs` and a fuzz model to check them; ext4 phase 4 removed them with FatFs, step 7.)

- **No aliases.** An ext4 entry has one name, compared by its bytes: no short alias or case fold
  can get past the check. (Over FatFs this needed exFAT-only cards,
  [exfat-only.md](exfat-only.md): FAT32's 8.3 aliases were the trap #400 hit with `.accounts` →
  `~1.ACC`.)
- **What reading allows:** anyone may read `/sys` and `/var`, as today. Mail accounts hold their
  password sealed; host, user and From are readable, and on a plain card readable on a PC too.

### 3.1 Writing `/sys` from a non-console shell

The logger, `man install` and `time zone install` write `/sys` whichever shell runs them, as they
write their directories today. They write directly, not through the check file commands use.

**The rule (Reviewer):** a command may write `/sys` from a non-console shell only when it can't
be made to write something the caller chose:
- **Installs** take their content from a fixed, trusted source the caller can't choose: a URL
  compiled into the firmware, fetched over TLS against the trust store. Neither install command
  takes an argument (`man install`, `time zone install`). Both URLs are the repository at the
  firmware's own commit (`repo_url()`, `src/core/repo_url.c`): `man/pages.tar.gz` and
  `tz/zones.bundle.gz`. Nothing else is tried: no fallback to `main` on a 404, and a firmware
  that isn't a commit (a changed tree) downloads nothing (#498). That makes the source fixed
  in content as well as in place. Since #991 the image also carries the SHA-256 of the page
  archive at its commit (`cmake/bundle_hashes.cmake`), and `man install` refuses a download
  that differs; since #994 the same holds for the zone bundle and `time zone install`.
- **The logger** writes caller-influenced text (`logger <msg>`) into files whose names the
  caller doesn't choose. That's fine: it is log content, not a file the caller names.
- **A `/sys` writer never takes a source the caller supplies** (a URL, a path, a card file) from
  a non-console shell. Reviews check this for every new one. The console may supply one: the
  host tools' offline route (§8) uses `man install --from <file>` and
  `time zone install --from <file>`, which are console-only, and take the file only from `/sys`
  or `/var/conf`, where only root writes (users.md §8.1). That refuses a file left in the
  user-writable inbox; it does not say whose file one that was moved in is, so the host tools'
  route checks the file's SHA-256 after the move (§8). *Since permissions.md §7 (step 7) the path
  rule is gone: the `--from` installs are root's and take a file from anywhere root can read.*

Content from anywhere else, a newer tzdata or pages for an unpushed build, comes in by the
console's `--from` route, where the person at the console names a file in `/sys` or
`/var/conf`.

## 4. Writing and replacing files

**Staging rule:** a file is first written in the staging directory with the same protection as
its target, then moved into place:

| Target | Stage in |
|---|---|
| `/sys/**` | `/sys/tmp` |
| `/var/conf/**` | `/var/conf/tmp` |
| `/var/mail/**`, `/var/lua/**` | `/var/tmp/<uid>`, the stager's own (root's and the system's `0`) |
| the user's own files | beside the file, as today (`.part`, `.~edit`) |

The staging directory must not be writable by anyone who can't write the target. Otherwise a
file staged for `/var/conf` in an SSH-writable `/var/tmp` could be swapped between the write and
the move (Email Support). Below `/var` each user stages in a directory of their own, so no user
guesses another's stage names or opens another's staged file (permissions.md §5). A rename moves a file between directories of one volume, so a staged
file is moved, not copied.

**One way to replace a file** (since ext4 phase 4, step 8, #1354):
1. Write `tmp/<n>.new` and close it.
2. Rename `tmp/<n>.new` over the target: `fs_rename()` with `FS_RENAME_REPLACE` when the target
   is there, a plain rename when it isn't (`stage_commit_new()` refuses a target that is there).

`<n>` is a short unique name (8 hex digits); `.new` is created only if new. The replace is one
journal transaction ([ext4.md](ext4.md) §5.2, patch 3): the new file takes the target's name and
the old file moves to the ext4 backend's removal directory, `/.removing`, which no path reaches.
The backend removes a short old file just after, in the same call, and a long one (past 1 MB) a
step at a time in `fs_background()`; whatever a reset leaves there, the next mount's background
work removes.

What a cut leaves:

| Cut | Target | Staging directory | Removal directory |
|---|---|---|---|
| during step 1 | the old file (or none) | `.new`, maybe part-written | — |
| before step 2's transaction commits | the old file (or none) | `.new`, or part of it (grouped) | maybe made, empty |
| after it, before the old file is removed | the new file | — | the old file |
| after the removal | the new file | — | — |

So the target is always the whole old file or the whole new one, and neither directory gathers
more than one stage's leftovers per cut. The host tests cut the power after every write of a
commit (below).

Until step 8 a replace went through a record (`tmp/<n>.dst`), the target moved aside to
`tmp/<n>.old`, and a sweep that read the records at mount to finish or undo a cut replace, since
FatFs's `f_rename` could neither replace its target nor be cut safely (#357). A card written by an
image from before step 8 can still hold those files; the sweep removes them with the rest and
acts on none (below).

**Writers are serialized by the main loop.** Step 1 may span many passes (a download), but step
2 runs in one call. Core 1 (Lua) writes the card only through core 0. So two replaces of the same
target never interleave: each has its own `<n>`, and the second commit replaces the first's
result (the last writer wins). No lock is needed. A store whose writers must not race at all keeps
one job at a time, as `man install` and `time zone install` already do. The logs don't use this
scheme: they append, and rotation renames to `.1`.

**The sweep at mount** empties `/sys/tmp`, `/var/conf/tmp` and the files at `/var/tmp`'s top, as
`FS_SYSTEM`, and each `/var/tmp/<uid>` as that user (`owners_mount()`): one whose number is no
user now as `FS_SYSTEM`, and one of a user with no credential record this boot not at all. It
runs on an adopted card only (permissions.md §6). What it finds there
is a `.new` a cut left, the `.new`, `.dst` and `.old` files of an image from before step 8, or
anything else someone put there. It removes every file and acts on
none: no record is read, no `.old` put back and no `.new` moved in, since a commit is one rename
and the target already holds the old file or the new one. Directories inside a staging directory
are left. It logs nothing for what it removes.

`tests/test_stage.c`'s ext4 twin (`test_stage_ext4`) cuts power on an ext4 RAM disk after each
write of a commit, with the layer's grouping off and in its default mode, and cuts each sweep
after each of its writes, then sweeps again. Each cut image must pass `e2fsck -fn`. After each
sweep the target must read as the whole old file or the whole new one, the staging directory must
be empty, a second sweep must change nothing, and the removal directory must hold at most the one
old file, gone once `fs_background()` has run. An old image's leftovers, with the sweep that
clears them cut after every write, leave every target as it was.

**Limits:**
- **The sweep's work per mount is bounded** (#555), so a staging directory full of files can't
  hold a mount near the watchdog. Per directory and mount it tries at most 16 files
  (`REMOVE_MAX`), each found by a scan that stops at the first file and reads at most 512 entries
  (`ENTRIES_MAX`); the rest wait for the next mount, so a flood shrinks by 16 a mount. A file it
  may not remove is passed over, so it doesn't hold the rest back at every mount; the card
  failing (`FS_IO`, `FS_ROFS`) ends that directory's sweep for the mount, and a read error does
  too, logged (`staging: <dir> can't be read; left for the next mount`).
- The user's own files keep their beside-the-file temporaries. The editor's `.~edit` recovery
  and the `.part` of `fetch`, `gzip` and `tar` stay as they are.

## 5. Creating the trees

- **`sd format`** creates the skeleton: `/sys/{log,man,tz,tmp}`,
  `/var/{conf/{tls,mail,tmp},mail,lua/lib,inbox,tmp}`. The `card` health check then doesn't warn about
  a missing log directory during the seconds after a format.
- **On an existing card,** each writer creates what it needs, as the logger creates `/var/log`
  today:
  - the logger creates `/sys/log`;
  - the installs create `/sys/man` and `/sys/tz`;
  - `tls roots add` creates `/var/conf/tls`;
  - `mail add` (console) creates `/var/conf/mail/<uid>/` and, at the first sync, the account's
    directories in `/var/mail/<uid>/` (permissions.md §9, step 6: per user; before it
    `/var/conf/mail`, `/var/mail/<name>/` and `/var/mail/_state/<name>/`);
  - the sweep creates a missing staging directory when it is first needed.
- **A `mail sync` from SSH that finds no `/var/mail/<name>/`** says to run `mail add` on the
  console. `/var` itself is console-only, so SSH can't create the tree (Email Support).

## 6. Moving an existing card

Only dev-1 runs SOS, and stored formats aren't kept backward compatible yet. So the move is done
once on dev-1's card, by hand from the console, inside a board slot:
1. `sd check` before.
2. `mv` for each old path.
3. `sd check` after.

No rename-at-mount code stays in the firmware (Reviewer). `mv` moves files and directories
within the card (`f_rename`). The phase 2 PR carries the exact commands as a runbook.

**Older images** (still above the board floor) look for `/certs/roots.pem`, `/man` and `/tz`.
After the move they lose added roots, manual pages and zones until those are reinstalled, and
they write logs to `/var/log` again. None of this locks the board, so the floor doesn't rise.
The PR that lands the move says so.

## 7. Security notes

- **`/var/lua` is writable from SSH (D4).** Any SSH login can leave code that runs at the next
  boot, about 3 s after it, with Lua's full `sos.*` capabilities. It is skipped after a fault or
  watchdog reset. This is as today; the layout only moves the files.
  - Protecting `autorun.lua` alone doesn't help, because it can `require` modules from a
    writable `lib/`.
  - Left unchanged on purpose, pending a Lua security design (#413, the user's decision). Lua
    security concerns are collected in #415, and Lua protection isn't changed piecemeal.
- **`/var/mail/**` is writable from SSH** (a user's own `/var/mail/<uid>`, permissions.md §9), so `mail sync` can run
  there. Deleting mail or state only causes downloads again. Changes made on the board (delete,
  move, flags) are recorded in the state and pushed to the server at the next sync (phase 2d),
  so someone who can write `_state` can queue server-side changes, deletions included. That
  gives nothing new: `mail delete` is usable from SSH anyway (D2 of the email design), and that
  is why SSH-writable state is acceptable (Email Support). The account files, which hold the
  server, user and password, are under `/var/conf`.
- **`/sys` from SSH (§3.1):** only installs from fixed sources, and the logger.
- **`config reset`:**
  - It leaves the card's files as they are.
  - Passwords sealed in `/var/conf/mail` stop opening, because the owner secret is gone.
  - The roots file is ignored, because the approval hash is gone.
  - With every setting under `/var/conf`, having `config reset` also delete `/var/conf` becomes
    a one-line decision. It is left open here (§10).

## 8. Code that changes

**Phase 2 (paths and rules):**
- `src/files/path.h` and `path.c`: the three rules replace `PATH_PROTECTED_DIR`,
  `PATH_LOG_*` and `PATH_MAIL_*`. Also `tests/fuzz/fat_model.h`, `tests/test_path.c` and
  `tests/test_path_fatfs.c`, which checks each protected directory by its 8.3 name on a real
  FAT32 image (since [exfat-only.md](exfat-only.md), on a real exFAT image, which has no 8.3
  names).
- **One header of card paths** (`src/files/cardpaths.h`, name open), used by:
  - `LOGFILE_DIR` (`core/logfile.h`);
  - `CERTSTORE_FILE` and the `"/certs"` strings in `tls/certadd.c` and `files/card_check.c`;
  - `TZZONE_DIR` (`time/tzzone.h`) and `MAN_DIR` (`man/man.c`);
  - `LUA_PATH_DEFAULT` (`lua/lua_port.h`) and `AUTORUN_PATH` (`script/script_host.c`);
  - `sd test`'s file (`files/sdcard.c`);
  - the mail paths: today `src/mail/account.h`'s comment; with Email Support's part 2,
    `src/mail/store.h`'s `MAIL_DIR` and `MAIL_ACCTS_DIR`. Whichever of the two PRs merges
    second rebases.
- `man install` and `time zone install` write `/sys` directly (§3.1).
- **Tools:**
  - **The host tools stay, through `/var/conf`.** `tools/man-install.sh` and
    `tools/tz-install.sh` serve boards without internet, or with a commit not yet pushed, so a
    route from the development machine stays useful. `/sys` refuses SFTP, and so does everyone
    but root: with a root login (`root@<host>`, users.md §8.1, built in step 5) the scripts
    upload the file into `/var/conf` over SFTP (`man/pages.tar.gz` → `/var/conf/man.tgz`,
    `tz/zones.bundle` → `/var/conf/zones.bundle`, written beside and renamed into place) and
    run `man install --from ...` (and `rm` of the file) or `timectl zone install --from ...`
    over `ssh -T`, checking what the board says. The inbox is writable by every shell, so
    `--from` refuses a file there. (Before step 5 the scripts went through `/var/inbox` and a
    hash compared by hand on the console; that workflow is gone.)

    The `--from` forms are root's (§3.1). They check the file exactly as a download is
    checked, install it through `/sys/tmp`, and delete the file (the `/var/conf` one). `/var/inbox` gets a
    line in §2's tree. Pages then always arrive as the one file (the gzipped tar since #991);
    `man-install.sh` no longer copies single `.txt` files. (Since #979 `man install --from`
    leaves its source file in place.)
  - `tools/board/smoke.py`.
- **Docs and man pages that name the paths:**
  - docs/files.md, docs/system.md (and its stale line 135: "nothing is stored under it yet"
    about the root secret), docs/tls.md, docs/time.md, docs/lua.md, docs/configuration.md and
    docs/feature-review.md;
  - the man pages for tls, time, man, lua, logger, log and sd, plus the echo, tee, fetch and tar
    pages where they mention `/mail`, and mail.txt once Email Support's part 2 brings it;
  - docs/design/email-sync.md §2 and §4, and src/mail/README.md.

**Phase 3 (staging):** a shared helper in `files/` (`files_stage_*`) that replaces
`files_install_part()`'s callers in the new trees, `man.c`'s unlink-then-rename and
`tzzone.c`'s `~new`/`~old`. Plus the sweep at mount (`sdcard.c`).

**Phase 4 (skeleton):** `sd format` and the `card` health check (`files/card_check.c`, which
looks for `/sys/log` and `/var/conf/tls`).

## 9. Phases

Each phase is reviewed by Reviewer, run on dev-1 in a slot (`tools/board/lock.sh take --expect`)
and merged after a pass. Board checks go in `tools/board/smoke.d/fs.py`, alongside `smoke.py`'s
own.
1. **This note:** review only.
2. **Paths and rules, and the move:** §8 phase 2. The board run moves dev-1's card (§6) and
   checks:
   - every store at its new path;
   - SFTP and an SSH shell refused under `/sys` and `/var/conf`, and allowed under `/var/mail`
     and `/var/lua`;
   - the 8.3 names on FAT32 and exFAT (since [exfat-only.md](exfat-only.md), exFAT only: no
     8.3 names).
3. **Staging and the sweep:** §4. Tests cut power at each step of the replace on the fake disk.
   The board run checks a replace under each tree, and the sweep after a reset in the middle of
   `man install`.
4. **Skeleton and health check:** §5. The board run checks `sd format` on a spare card (dev-1's
   card is formatted only if the user agrees in the slot).

## 10. Open and related

- **#413, #415:** the Lua security model (#415 collects the concerns), including whether `autorun.lua` and `lib/` should need the
  console. Out of scope here (the user); this work only moves the paths (D4).
- **Should `config reset` delete `/var/conf`?** For the user, later. Today it leaves files whose
  secrets no longer open.
- **Pinning the time zone source** (§3.1): optional.
- **Related, not part of this work:**
  - flash-store findings from the same catalog: #409 (plain device key left in the key sector),
    #410 (host key A/B), #411 (`config reset` across a power cut), #412 (build-time check of
    the image size);
  - FatFs's limits on big directories: #357;
  - mail: #374, docs/design/email-sync.md.
