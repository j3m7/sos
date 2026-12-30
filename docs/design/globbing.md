# Globbing: design note

Status (2026-12-16): phases 1 (#1020: the split's marks, the matcher, the `words_t` capacity)
and 2 (the expander and its wiring, §7.1, #1049) are built, after the multi-file change they
wait on (#986, PR #1026). The commands that change the card (§4.7) followed in #987 (PR
#1053). Issue #970, closed. The
user made the decisions in §8 on 2026-12-04 and 2026-12-05; every rule below that depends on one
is marked with its number. Nothing is open (§9).

*Since ext4 phase 4, step 7 (PR #1409, 2026-12-17):* names are their bytes. Matching no longer
folds case, and one pattern's matches are sorted in byte order: the user's choice of 2026-12-17,
which overtakes decision 3 (§8). The FatFs details below (`ff_wtoupper()`, `FILINFO`, 8.3
aliases, the `?` name, exFAT's timings) are the record of the design as built over FatFs.

*Since 2026-12-30 (the user's decision):* patterns are expanded in **every** bare word of a line, as a
Linux shell does, no longer only where a path is expected. This overtakes decision 1 (§8), whose
reason was that `fetch` URLs and `lua -e` code would need quotes: they do now. The user prefers one
rule, the one people know from Linux, over a second one that has to be learned; lines that behaved
almost as on Linux had to be typed twice. §3.1 has the rules as they are.

Goal: `cat /sys/log/*.log`, `rm *.tmp`, `sha256sum backup/*` and so on. The shell expands `*` and
`?` in a word into the names on the SD card that match. Today a word is only text
([shell-quoting.md](shell-quoting.md) §2, `src/shell/words.h`: "Nothing else is special: no
variables, globbing, ...").

Several files on one line are only useful to commands that take several files. Most take one
today (`path_args(..., 1, 1, ...)` in `src/files/files.c`). That multi-file work is a separate
change, and §7 orders the two.

## 1. What exists, and what the design builds on

| Piece | Where | What it means for globbing |
|---|---|---|
| `words_split()` removes quotes **in place**; `words_t` has a fixed `v[SHELL_WORDS_MAX + 1]` | `src/shell/words.c`, `words.h` | Once it returns, an unquoted `*` can't be told from `'*'`. Expansion can't happen in place, and can't produce more than `SHELL_WORDS_MAX` words without a bigger array. |
| A line runs from three places: the prompt (`run_line()`), `watch`'s capture (`shell_capture_start()`) and a script's or cron task's line (`shell_sub_start()`; cron runs its tasks through it, `cron.c:546`). The splits in `cron.c` (`add_check()`), `watch.c` (`check_line()`) and the inner-line check (`shell_sub_check_as()`) only check a line | `src/shell/shell_core.c`: `run_line()`, `shell_capture_start()`, `shell_sub_start()` | Expansion needs one helper called from each of the three, between `words_split()` and `fileform_rewrite()`. The checks don't expand (§5). |
| `SHELL_PATH`: "the words after it are paths": Tab completes them | `src/shell/shell.h:59` | Close to "these words may be globbed", but not exact. `fetch` (URLs with `?`), `lua` (`-e` code), `sh` (script arguments) and `grep` (its text word) carry it too. See §3.1. |
| `*` and `?` can't be in a FAT name | `path_name_check()`, `src/files/path.h` | **An unquoted wildcard can never be a file's literal name.** So a pattern passed on unexpanded (§3.4) can't name an existing file by accident. |
| FatFs `f_findfirst()`/`f_findnext()` (`FF_USE_FIND 1`) | `ff.c:4740-4742` (v3.6.2's, now `lib/fatfs/source/ff.c`) | **Not usable.** A name matches if either its long name or its 8.3 alias does, so `*.htm` matches `index.html` (alias `INDEX~1.HTM`), and `rm *.htm` would delete it. The design uses its own matcher over `f_readdir()`. Only FAT32 has aliases, and since [exfat-only.md](exfat-only.md) SOS mounts no FAT32 card, so this no longer applies; the matcher reads long names only anyway. |
| Tab reads a directory synchronously, capped at `TAB_DIR_MAX` entries ("it blocks the main loop") | `shell_list_dir()`, `src/files/files.c:750` | There is already a precedent for a bounded, blocking directory read while a line is handled. |
| Names are UTF-8 (`FF_LFN_UNICODE 2`); look-ups ignore case (`cat README` opens `readme`) | `lib/fatfs/source/ffconf.h` | `?` matches one character, not one byte. Matching ignores case (§8, 3). |
| `ls` lists in directory order (until 2026-12-23; it sorts now, `src/files/ls.c`); nothing in `src/files` sorts | `src/files/files.c` | Glob results are sorted by the expander itself. |
| Commands may keep pointers into the line's buffer (`shell_sub_t.line`'s comment) | `src/shell/shell.h:675` | Expanded words need to live as long as the line's buffer does: until the line ends, including when its job is sent to the background (§4.4). |

## 2. Goals and non-goals

Goals:
- `*` and `?` in path arguments, with the POSIX meaning, quoted with `'...'`, `"..."` or `\` to
  stay literal.
- Deleting or copying exactly the files the user sees in `ls` and nothing else: long names only,
  never 8.3 aliases.
- A refusal rather than a partial result when a limit is reached: no command ever runs on a
  truncated list.

Non-goals for this change:
- `[...]` character classes. `[` and `]` **are** valid in FAT names, so making them special
  would change what existing lines mean. Can be added later behind quoting rules of its own.
- `**`, `{a,b}`, variables. They have no meaning in the current grammar and stay literal. A bare `~`
  (#1771) is replaced before the patterns are expanded, so `~/*.txt` works.
- Expanding a glob in place with Tab, as zsh does. Tab on a word with a wildcard offers nothing,
  as now (no name contains `*`). This could be added later.
- Making expansion a job that runs in steps. It is synchronous and capped (§4.5).

## 3. The rules

### 3.1 Which words are expanded (§8, 1 and 14)

A word is a *pattern* when it has a `*` or `?` that is not quoted or escaped. Every pattern of the line
is expanded. What differs is what happens when it can't be looked up (no card, a directory that can't be
read, a limit of §6, no memory):

| Word | Card | Can't be looked up |
|---|---|---|
| Of a file command (`SHELL_GLOB`), a redirect, `tee`'s path | mounted for it, says why if it can't | the line is refused |
| Of a program, a script, `lua` and other commands that take a path among their words (`SHELL_PATH`); a command's own name | mounted quietly | stays as typed, the line runs |
| Of any other command (`echo`, `wall`, `chat`, `which`), or of a filter (`grep`'s text) | only one that is mounted already | stays as typed, the line runs |
| Of `watch` and `cron add` (`SHELL_KEEPS`) | none | never expanded here: kept as typed, expanded at each run |

- **A command's own name** (`./pl*`): the first match is the command, the others its first arguments, as
  in sh. The name is looked up as any typed name is: rights and "is it a program" are checked on the
  result. Built-ins aren't files, so a pattern never matches one by its name, but a file called `ls` in
  the working directory gives the name `ls`, and that runs the built-in, as in sh. `sudo ./pl*` logs the
  line as typed and then what the name came to. `?` alone is the help command.
- **A pattern that starts with `-`** (`-*`) isn't an option, as its matches get `./` in front. `tar`'s mode
  word may be a pattern too: then it and the word after it must each match one name.
- A pattern in a command's own name is looked up before the line's other words, with limits of its own (§6).
- **A command that takes one text** (`wall`, `chat`) gets the names joined with spaces, at most 256 bytes; more refuses
  the line. `echo` has no such limit.

Differences from sh: the `./` of §3.3 (`echo *` shows it too), the words below that must match one name,
the limits of §6, and a word with a quoted and a bare wildcard, which isn't expanded (§3.4).

For file commands:

- The arguments of a command whose table entry has the new flag **`SHELL_GLOB`**. The set
  phase 2 wires: `cat`, `cd`, `du`, `edit`, `head`, `ls`, `more`, `sha1sum`, `sha256sum`,
  `sha512sum`, `tail`, `tar`, `wc`, `zcat`, and `grep` except its text word (below).
  - `rm`, `cp`, `mv` and `mkdir` get `SHELL_GLOB` in #987, when they take several paths, not in
    phase 2 (§8, 7). Their one- and two-path forms already ran, so a wildcard given to them
    earlier would have acted on whatever one or two names matched: `rm x*` with one match
    deletes it, and `cp *.bak` with exactly two matches copies one over the other. §4.7 says
    how they take several.
  - `gzip` and `gunzip` get `SHELL_GLOB` in #987 too, with `rm`, `cp`, `mv` and `mkdir`
    (§8, 10): they delete each input once it is written, unless `-k` (`src/files/gzip.c`), so
    `gzip *` replaces every file. `zcat` only reads and is in phase 2's set.
  - `zcat` takes one file (`usage: zcat <file>`). A pattern with several matches gives it
    several words, and it prints its usage and fails, as `cd`, `edit` and `more` do
    (`path_args()` refuses the extra words).
- `grep`'s text word is expanded as a word of a text command is (above): `man grep` says to quote it.
- **Words that name one file** expand like any path word, but must come out as exactly one
  name. A pattern with several matches there refuses the line before anything runs; a pattern
  with one match gives that name; one with none is passed on as typed (§3.4). The words are:
  - the path of `| tee [-a] <path>` and of `> <path>` / `>> <path>`:
    `ambiguous redirect: <pattern>`;
  - `tar`'s archive word, the word after a mode word that has `f` (`tar xf *.tar`,
    `tar czf b*.tar.gz dir`): `ambiguous archive: <pattern>` (§8, 11). An archive being
    created usually doesn't exist yet, so its pattern matches nothing and reaches `tar` as typed,
    a name like any other;
  - from #987, the destination of `cp` and `mv`, their last path word, even when it is the only
    one: `ambiguous destination: <pattern>` (§8, 12). The table flag `SHELL_GLOB_DEST` marks
    it (`shell_tables_check()` requires `SHELL_GLOB` with it). Without it, `cp *.txt` with two
    matches copies one over the other, and `mv *` moves everything into the last directory. A
    pattern earlier on the line can have any number of matches, and `cp a* d` with `d` typed is
    unaffected.
  - `tar`'s `-C <dir>`: `ambiguous directory: <pattern>` (§8, 13). Without it,
    `tar cf a.tar -C d* x` would take the first match as the directory and put the others in
    the archive.

### 3.2 Matching

- Wildcards match within one path component. `*` matches any run of characters, including none;
  `?` matches one character (a UTF-8 code point). Neither matches `/`.
- Case is ignored, the way FatFs ignores it when it opens a name (`ff_wtoupper()`), so the
  matches are exactly the names that `cat <name>` would open. §8, 3. *Since ext4 phase 4
  (step 7):* a name is its bytes and case counts, which still gives exactly the names `cat`
  opens.
- Only long names are matched (`FILINFO.fname`), never `altname`.
- A name starting with `.` matches only a pattern component that starts with `.`, as in POSIX.
  `.` and `..` never match.
- Wildcards may appear in any component (`logs/*/today.txt`, `*/notes.txt`). Each directory a
  pattern has to read counts toward the scan limit (§6). §8, 4.
- A pattern ending in `/` matches only directories, and the `/` is kept (`ls */`).
- The name `?` is skipped. FatFs returns it for an exFAT entry whose name doesn't fit
  `FF_LFN_BUF` (`ff.c`, `get_fileinfo()`), and no command can open that name, so a pattern
  mustn't hand it on (#882 is the related cut-name issue).

### 3.3 The result

- Each match replaces the pattern word with the text as typed, with each wildcard component
  replaced by the matched name. Relative stays relative (`logs/*.txt` gives `logs/a.txt`, not
  `/home/logs/a.txt`). Components without wildcards are kept as typed, including `..` and case.
- The matches of one pattern are sorted by name, case folded, with ties broken by byte order.
  *Since ext4 phase 4 (step 7):* in byte order.
  Separate patterns stay in line order (`cat b* a*` lists the `b` files first).
- The resulting words are plain words, never patterns again. A matched name is passed as is,
  even if it contains spaces, quotes or `|`.
- **A relative match that could be read as an option or a count gets `./` in front** (§8, 8):
  when the expanded word starts with `-`, or is only digits, it is passed on as `./<word>`.
  Only the word's first characters matter, so a match under a directory (`logs/-r`) is already
  safe, and an absolute pattern's words start with `/`. Without it, a file named `-r` would turn
  `rm *` into `rm -r ...` (`run_rm()` reads every leading `-` word as options), and a first
  match `10` would be `head`'s count (`fileform.c`). No command changes. Host tests cover `-r`,
  `-` and an all-digit name.

### 3.4 No match, and errors (§8, 2)

- **A pattern that matches nothing is passed on unchanged, as a plain word, as POSIX `sh`
  does.** The rest of the line runs, and the command fails as it would for any name it can't open
  (`shell_job_failed()`): `cat *.log` says `cat: *.log: no such file`, and `cat a.txt *.log`
  prints `a.txt`, then the error for `*.log`. A redirect or `tee` path that matches nothing
  names a file as typed, as in `sh`: `*` and `?` are a name's bytes on ext4 (FatFs refused them).
- No SD card: the expander mounts it, as the file commands do (`sdcard_mount()` says why it
  can't). If the mount fails, the line fails. Nothing could be matched or opened anyway.
- A directory that doesn't exist or can't be read (`logs*/x` where `logs` is a file) gives no
  matches from that branch. If the whole pattern ends up with none, it is passed on as above.
- A word in a globbing position with both an unquoted wildcard and a quoted one (`"a*"*`)
  refuses the line: `mixes a quoted * or ? with a wildcard: <word>`. After the in-place split
  (§4.1) the two can't be told apart, and the quoted one could only match a literal `*`, which
  no name contains. Elsewhere such a word is plain text, as today (`echo "*"*` prints `**`), so
  the split itself never refuses it.
- Reaching a limit (§6) refuses the whole line, naming the limit and the pattern:
  `too many matches: /sys/log/* (more than GLOB_WORDS_MAX words)`. So does running out of memory
  for the expansion (§6).

## 4. Mechanism

### 4.1 The split marks patterns: `words.c`

`words_split()` adds a `WORD_GLOB` bit to `kind[i]` (a flag alongside `WORD_PLAIN`; `kind` is
already `unsigned char`) when it copies an unquoted, unescaped `*` or `?`. A wildcard copied from
inside quotes or after `\` sets a second bit, `WORD_GLOB_QUOTED`. The expander refuses a word
with both in a globbing position (§3.4), and ignores the marks elsewhere. The split is still in
place, still without heap, and still fuzzed (`tests/fuzz`). `words_at()` doesn't change.

Everything that tests `kind[i] == WORD_PLAIN` goes through a helper, `word_kind(w, i)`, which
masks the bits off (`WORD_KIND_MASK`). There are three such tests: `complete.c` (one) and `shell_core.c` (two).
The assignments of `WORD_PLAIN` in `fileform.c` stay correct as they are. `WORD_GLOB` is a bit
above the enum's values (`word_kind_t` runs 0..3), and no `switch` on `kind[i]` exists today.
Tests against the operators (`== WORD_PIPE` and so on, in `cron.c` too) are unaffected, because
the bit is only set on plain words.

### 4.2 The matcher: `src/shell/glob.c`, pure C

`bool glob_match(const char *pattern, const char *name)` compares one component, case folded,
UTF-8 aware, with the usual star-backtracking loop (no recursion: the stack is small). The fold
function is a parameter, so the host tests use a plain ASCII fold and the board build uses
`ff_wtoupper()`. It gets unit tests and joins the words fuzz target.

### 4.3 The expander: `src/shell/globexp.c`, over `src/files/glob_fs.c`

The expander is pure C over a directory reader, `glob_fs_t` (open, next, close and the fold;
a read error refuses the line, §4.5). `src/files/glob_fs.c` is the card's: it mounts, resolves paths against `sh->cwd`, reads
through the file layer's `fs_readdir()` as the shell (`files_cred()`; over FatFs, `f_readdir()`'s
long names) and folds with `fs_name_fold()` (FatFs's `ff_wtoupper()` while FatFs is there; over ext4 a
name is its bytes and nothing folds). The host tests give a fake
(`tests/stub_glob_fs.c`), so the expander runs through the real line runner there, and
`tests/test_glob_fs.c` runs the two together on the card in memory and on an ext4 image. In `shell_core.c`,
`line_expand()` runs after `words_split()` and before `fileform_rewrite()`, at the three places
a line runs:

1. `globexp_roles()` marks each word's role from the command tables (`SHELL_GLOB`) and the
   stage names (`pipe_is_stage()`): text, a path, or a word that names one file. If no word
   that may expand has `WORD_GLOB`, it returns at once, reading and allocating nothing. This is the common case, and nothing else about the line changes.
2. Otherwise it mounts the card and, for each pattern word, walks its components. A component
   without wildcards is joined on. A component with wildcards opens the directory built so far
   (`path_resolve()` against `sh->cwd`), reads it with `fs_readdir()`, and keeps the names
   `glob_match()` accepts. Each result is written as in §3.3 into one growing heap block.
3. It sorts each pattern's matches, then builds a new word array: the words before, the
   matches, the words after, with the operators kept in place.
4. It returns NULL, or why the line can't run: a limit, a failed mount or no memory (§3.4). A
   pattern with no matches isn't a failure: it stays in the array as typed. On failure the
   expander frees everything.

The reader is the only part in `files/`, because it reads the card; `shell/` sees only
`glob_fs_begin()` and `glob_fs_end()`, as it does with `shell_list_dir()`.

### 4.4 Word storage and its lifetime

`words_t` changes from fixed arrays to pointers with a capacity: `char **v; unsigned char *kind;
int n, cap;`, plus its own storage for `SHELL_WORDS_MAX` words (`own_v`, `own_kind`).
`words_split()` points `v` and `kind` at that storage and sets `cap`; the expander points them
at a bigger array. Users index `w->v[i]` and `w->kind[i]` as before, and no declaration changes
(every `words_t` is filled by `words_split()`). The pointers into its own storage mean a
`words_t` must never be copied by value; none is (checked in phase 1, all eight sites are
locals passed by pointer).

The expansion (the names, then the new word arrays) is one `HEAP_EDIT` block that lives as long
as the buffer the line was typed into holds its words, so an expanded word lasts exactly as long
as a typed one:

- a typed line's (`shell_t.glob_line`) until the next line is taken into `sh->line`, or the
  shell is forgotten; a line that leaves no job running releases it at once, so the common case
  holds nothing after the prompt comes back;
- watch's captured line's (`shell_t.glob_capture`) until the capture ends;
- a script's or cron task's inner line's (`shell_sub_t.glob`) until the line ends.

That is the lifetime typed words already have: `sh->line` is overwritten by the next line while
a job sent to the background still runs, so a command that keeps a name past its handler
copies it (`files_copy_names()`, tar's and gzip's copies), and none keeps `argv` itself. The
design first gave the block to the job's context (`shell_job_t`), to move with Ctrl-Z, `&`,
`fg` and `bg`; that would have given expanded words a longer life than typed ones, which no
command can use.

Expanded words aren't in the line's buffer, so `words_join()` can't join them: only `runv`
commands may have `SHELL_GLOB`, and `shell_tables_check()` enforces it.

Which words name one file is the expander's own table, next to its `grep` text-word rule
(§3.1): the redirect and `tee` paths from the operators, `tar`'s second word when its first has
an `f`, and (#987) the last word of `cp` and `mv`. Each entry carries the word for its message.
The expander checks the count when it has a pattern's matches, before it builds the new array.

### 4.5 Blocking

Expansion runs synchronously, inside the handling of the line, like Tab's directory read. It is
bounded by `GLOB_SCAN_MAX` directory entries read across the whole line (§6). At the limit the
line is refused, never truncated. On exFAT a file takes at least three 32-byte directory
entries, so 1,024 names are about 190-380 sectors: **0.2-0.4 s** at 1.1 ms a sector
([email-sync.md](email-sync.md)). Phase 2's board run times a full 1,024-entry scan on dev-1;
over 0.5 s, `GLOB_SCAN_MAX` is lowered before it merges (§8, 9).

What counts: every entry the walk reads, and each directory it opens past the first at a fixed
price of 16 entries. From the first wildcard on, a part without wildcards is matched by reading
its directory too (`*/notes.txt` reads each directory for `notes.txt`), never with an uncounted
`f_stat()`; `.` and `..` are joined as typed (exFAT has no entries for them). A part with a
trailing dot or space, which FatFs drops when it opens a name, doesn't match after a wildcard.

The count is not the bound on time. FatFs finds each directory again from the root, reading its
ancestors (and the typed prefix) without the walk seeing them, and it skips deleted entries
without returning them, so `*/*/*` over a deep or untidy tree can make it read far more than it
counts. The bound is the reader's (`glob_fs.c`): a line whose reading passes 2 s is refused, well
inside the 8 s watchdog, with `too slow reading <dir> for the patterns`. `GLOB_SCAN_MAX` keeps
the ordinary case predictable and is what the board timing checks.

A directory that can't be read (an `fs_opendir()` error other than "no such path", or an
`fs_readdir()` error part way) refuses the line, `can't read <dir>: <why>`: a partial list, or a
pattern passed on as if it had matched nothing, could make a command act on the wrong files.

### 4.6 What a command sees

This is the interface #986 and #987 build on:

- A command gets plain `argc`/`argv`, as now. It can't tell an expanded word from a typed one,
  and needs no change to accept expanded words: only to take several paths.
- `argc` can reach `GLOB_WORDS_MAX` (256) after expansion, and the line's words up to
  `GLOB_WORDS_MAX` in all, operators included. Nothing below the shell may assume
  `SHELL_WORDS_MAX`. `fileform_rewrite()` already tests against the array's capacity
  (`w->n + 3 > w->cap`, since #986).
- Operators stay where they were: an expansion only replaces a plain word with plain words. The
  stage and redirect parsing (`pipe.c`) sees the same shape of line.
- **A command copies what it keeps.** An `argv` word, typed or expanded, lasts only until the
  handler returns as far as a job can tell (§4.4): the next typed line replaces both while a
  job sent to the background with `&` or Ctrl-Z still runs. So a job that steps through its
  files (`cat a b c`, `rm -r x y`) copies the names it needs into its own memory
  (`files_copy_names()`) before the handler returns, as the multi-file commands of #986 do and
  those of #987 must.
- A pattern with no match reaches the command as the typed word (§3.4), so each multi-path
  command already reports it through its normal missing-file path, and goes on with the rest.

### 4.7 Commands that change the card (#987)

`rm`, `mkdir`, `cp` and `mv` take several paths, and `gzip` and `gunzip` already did. What they
share:

- **Nothing runs on a partial list.** A read error, a limit (1024 entries read, 256 words,
  8 KB) or running out of memory refuses the whole line in the shell, before the command's
  handler is called (§3.4, §6): `rm a /logs/*` with `/logs` unreadable deletes nothing, not even
  `a`. `test_shell_line`'s `glob_refused_changes_never_start` checks that rm, cp and mv never
  run then.
- **A job over copied names** (§4.6): each is a shell job holding `files_copy_names()`'s copy,
  doing a bounded amount a step (rm eight paths or a tree's 64 entries, mkdir four, mv four,
  cp one file's chunks), so 256 names keep the main loop and the watchdog going. One `f_mkdir()`
  in a big directory scans it and clears a cluster; mkdir is a job for that reason.
- **Names resolve where the command started.** Each job keeps the working directory it started
  in and resolves every later name against it, never against the shell's current one
  ([jobs.md](jobs.md) §3): `rm -r tree *.tmp &` then `cd /b`, or Ctrl-Z, `cd`, `fg`, must
  not delete `/b`'s `.tmp` files. The same holds for `ls` and `cat` (from phase 2). The
  refusals below still check the live working directories.
- **Each path in turn, as POSIX does.** A path that is refused or fails is reported and the rest
  still go; the command then fails (`shell_job_failed()`), and a script stops after it. The
  refusals are each command's own, checked per path: for rm, `/`, the working directory or
  above it (so `.` and `..`), protected paths, and for a directory (an empty one without `-r`
  too: `rm *` reaches every one) another shell's, script's or Lua script's working directory,
  or another `rm -r`'s tree. mv refuses a directory someone works in the same way
  (`rm_cwd_refusal()`): `mv ../* /x` from `/a/b` would move `/a/b`.
- **A match gone by its turn** (deleted by another session, cron, or an earlier path of the
  same line, as in `rm -r d* d1/x`) is reported as the file layer says it ("no such file", or
  "no such directory" when a parent went first); the rest go on. A name created since the line
  was expanded isn't seen: the list is the card at expansion time.
- **`rm -r` and directories.** A pattern that matches a directory gives rm its name, so `rm -r`
  deletes the tree exactly as typing the name would; without `-r` only an empty directory goes.
  `rm -r *` therefore deletes every file and tree in the working directory, and doesn't ask
  (§8, 12). `*` never matches a dot name (§3.2), so `rm -r *` leaves them; `.*` matches them
  and never `.` or `..`: the file layer lists neither, and the walk joins `.` and `..` only
  where they are typed (`test_glob_fs`'s `dot_names_and_rm`, over ext4 too). rm refuses `.` and `..`
  anyway: rm removes nothing by a path whose last part is `.` or `..`.
- **cp and mv with several sources** (`<from>... <dir>`, POSIX): the last path must be a
  directory already there, or the line does nothing ("not a directory (several sources go into
  one)"); each source keeps its name in it. A source that is the destination, or contains it,
  is refused for itself: mv asks `samepath_move()` (INSIDE: "can't move a directory into
  itself", so `mv * d` with `d` among the matches, or `d/sub` into `d/sub/x`, #492); cp refuses
  a directory source ("is a directory (cp copies files)": it copies files only), the same
  file ("source and destination are the same"), and a second source with the name of one it
  just copied (`cp */config /backup`: "will not overwrite just-created <name>"; the job keeps a
  hash of each stored path it made). With two paths both behave as before.
- **Ctrl-C** stops between entries. What is done stays done; a cp in progress removes its
  `.part`; the sources not reached are counted ("rm: stopped (Ctrl-C): 12 paths not reached").

## 5. Interactions

- **File forms** (`fileform.c`): expansion comes first, so `grep x *.log` reaches
  `fileform_rewrite()` as `grep x a.log b.log`. That only works once the rewrite takes several
  files (the multi-file change, #986), which is one reason to order that change first (§7).
- **History, `jobs`, notices, `p->name`**: keep the line as typed, `*` included. Nothing
  changes.
- **`&`**: `shell_line_amp()` reads the raw text, so nothing changes. Expansion happens before
  the line is sent to the background.
- **Scripts, cron, `watch`**: each run expands again, at the time it runs. A cron job
  `rm /tmp/*.part` therefore sees the files present at that moment. In a script line, a pattern
  that matches nothing reaches the command as typed, and the line fails as it would for any
  missing file.
- **The inner-line check** (`shell_sub_check()`) doesn't expand: it checks commands, not paths. A pattern as
  a command's name is checked once it is expanded, when the line runs. `cron add` looks for the file of a
  `lua`, `sh` or `native` entry when it is added, so that one is typed whole.
- **Protected paths** (`/sys`, `/var/conf`): expansion only reads names, which `ls` already shows
  any session. `rm /sys/log/*` from SSH is refused per file by `rm`'s own check, unchanged. I
  found no per-session *read* restriction in `src/files`; if one is added, the reader (`glob_fs.c`) must
  apply it too.
- **Tab** on a pattern word offers nothing, as today.
- **Help and docs**: `help`'s pipes text in `shell.c`, `docs/commands.md`, the `sh` and file
  command man pages, and the "Nothing else is special" line in `words.h` and
  `shell-quoting.md` §2.

## 6. Limits

| Constant | Value | Why |
|---|---|---|
| `GLOB_SCAN_MAX` | 1024 directory entries per line | 4× `TAB_DIR_MAX`; covers `/sys/log` and a large photo folder; about 0.2-0.4 s on exFAT (§4.5), confirmed by phase 2's board timing (§8, 9). A directory with more entries refuses every pattern in it (a 2,000-message mail `cur/`, for example) |
| `GLOB_WORDS_MAX` | 256 words per line after expansion | `SHELL_WORDS_MAX` stays the limit on what can be *typed* |
| `GLOB_BYTES_MAX` | 8 KB of names per line | 256 names of ~30 bytes, with room to spare; one `HEAP_EDIT` block |

All three refuse the line when reached (§3.4), or leave the word as typed where §3.1 says so. The numbers are §8, 5.

Memory is taken only when it's needed. A line with no pattern in a globbing position allocates
nothing; the only standing cost is three pointers (two in each shell, one in each inner line).
A line with a pattern gets one `HEAP_EDIT` block sized to what matched, and the block grows with
the matches up to the limits above. It is taken with `heap_alloc_or_reclaim()`, which leaves `HEAP_RESERVE` free
(#541), so running short refuses the line rather than starving TLS or SSH. It is freed when the
line's words are done with (§4.4). The reader (a `DIR`, a `FILINFO` and a path) is a
`HEAP_FILES` block of about 1 KB, held only while the line is expanded.

At these limits, one line's worst case is about 9.5 KB: 8 KB of names, 1 KB of word pointers and
256 bytes of kinds. A `DIR` and a `FILINFO` are used while a directory is read. Board-wide, only
lines still running hold a block: a foreground line per shell and up to `SOS_JOBS_BG_MAX`
background jobs. No board-wide cap is planned.

## 7. Phases and cost

1. **Split and matcher** (`words.c` `WORD_GLOB`, `glob.c`, `words_t` capacity): pure C, host
   tested and fuzzed, nothing user-visible yet. About 250 lines, half of them tests.
2. **Expander and wiring** (`glob_fs.c`, `SHELL_GLOB` on the commands of §3.1, the helper at
   the three places a line runs, the block's lifetime, docs, a `tools/board/smoke.d` case): about
   350 lines. Needs a board run (dev-1) for timing on a large directory (§4.5). It lands after
   #879 (a line refused at its start must count as failed: a line refused at a glob limit
   takes that path) and #884 (names cut at 256 bytes: expanded names go through the same
   output). Both are closed. §7.1 has the plan.

### 7.1 Phase 2 plan

Phase 2 wires everything in §3.1 except the commands left to #987: the expander (§4.3), the
helper at the three places a line runs, the block's lifetime (§4.4), the one-name words (§4.4's
end), `SHELL_GLOB` on phase 2's set (`zcat` included), the docs of §5 and a smoke case. Host tests,
beyond the matcher's from phase 1:

- **Expansion comes before the file-form rewrite.** The test runs `grep x *.log | wc` and
  `head 1 *.log` through the real line runner on a FatFs RAM image (as `test_tail_fatfs.c`
  did; it is `test_tail.c` on the card in memory now), with `a.log` and `b.log`, and checks both files' markers in the output (`a.log:`,
  `==> b.log <==`). Reversed, the rewrite would move `*.log` into `cat-files`, which has no
  `SHELL_GLOB`, and the output would be `*.log`'s missing-file error. A second case gives a line
  that expands past `SHELL_WORDS_MAX` words (40 matches) to a filter, and checks it still
  rewrites: the rewrite tests the expanded array's `cap`, not the typed limit.
- **The one-name words:** `> o*` and `| tee o*` with two matches refuse the line
  (`ambiguous redirect: o*`), and with one match write to it. `tar xf *.tar` with two archives
  refuses (`ambiguous archive: *.tar`) and with one extracts it. `tar tf *.tar` with none
  reaches `tar` as typed. Each refusal starts nothing and counts as a failed line (#879), so a
  script stops on it.
- The rest from §3: `./` in front of `-r`, `-` and an all-digit match (§3.3); a pattern with no
  match in the middle of a line (§3.4); the mixed-quote refusal; each limit's refusal and the
  out-of-memory path; `grep`'s text word and option words left alone; a backgrounded line
  keeping its expanded `argv` (§4.4).

The board run (dev-1, Release image) times one full `GLOB_SCAN_MAX` scan of a 1,024-entry
directory (§4.5; over 0.5 s lowers the limit, §8, 9), and runs the smoke case.

#987 (built, §4.7) adds `SHELL_GLOB` to `rm`, `cp`, `mv`, `mkdir`, `gzip` and `gunzip`, the
destination entry in the one-name table, and its tests: `cp *.txt` and `mv *` with several matches refuse
(`ambiguous destination`), `cp a* d` runs, and `cp x* d*` with one match each runs. `rm *`
doesn't ask (§8, 12).

About two days in all. The order across the related changes (§8, 6):
1. [exfat-only.md](exfat-only.md) phase 1: refuse FAT32 cards at mount;
2. multi-file `cat`, `ls` and the filters' file forms (#986); globbing phase 1 can be built
   alongside, since nothing uses it yet;
3. globbing phase 2 (#970);
4. multi-file `rm`, `mkdir`, `cp` and `mv`, with their `SHELL_GLOB`, and `SHELL_GLOB` for `gzip`
   and `gunzip` (#987).

exfat-only.md's phase 2 (deleting the FAT32 code) can come anywhere after step 1. (Both
exfat-only.md phases are done: #973, then #981 and #984.) Step 2 gives
`*.log` somewhere to go. Putting the destructive commands last lets the matching rules be tested
by the read-only commands first.

## 8. Decisions (the user's, 2026-12-04)

1. **Where patterns expand: path arguments only.** That means the arguments of `SHELL_GLOB`
   commands (`grep`'s text word excepted), plus `tee`'s and redirect paths (§3.1). Not POSIX's
   every word. *Overtaken 2026-12-30 by 14.*
2. **No match: pass the word on, as POSIX `sh` does** (§3.4). The command reports it as
   missing. Not zsh's refusal of the line.
3. **Case: ignored**, folded the way FatFs folds when it opens a name (§3.2). *Overtaken
   2026-12-17* (the user's choice, ext4 phase 4, step 7): names are bytes; matching keeps case
   and the matches sort in byte order.
4. **Wildcards in directory components: allowed anywhere** (§3.2).
5. **Limits: 1024 directory entries read, 256 words and 8 KB of names per line** (§6). Memory is
   allocated per line, only when there's a pattern, and freed when the line ends.
6. **Order: exFAT-only phase 1, multi-file filters, globbing, then multi-file `rm`, `mkdir`, `cp`
   and `mv`** (§7).

Added 2026-12-05 (the user, #970's comments):

7. **`rm`, `cp`, `mv` and `mkdir` get `SHELL_GLOB` in #987**, when they take several paths, not
   in phase 2 (§3.1).
8. **A relative match that could be read as an option or a count gets `./` in front** (§3.3).
9. **The scan limit stays at 1,024 entries; the board timing decides.** Over 0.5 s for a full
   scan on dev-1, it is lowered before phase 2 merges (§4.5, §6).

Added 2026-12-05 (the user, on #970 and #987; §9's earlier questions D1-D3):

10. **`gzip` and `gunzip` get `SHELL_GLOB` in #987**, with `rm`, `cp`, `mv` and `mkdir`, since
    they delete their inputs. `zcat` gets it in phase 2 (§3.1).
11. **`tar`'s archive word must match exactly one name**, otherwise the line is refused:
    `ambiguous archive: <pattern>` (§3.1).
12. **A `cp` or `mv` destination that came from a pattern with more than one match refuses the
    line; a pattern with exactly one match is allowed** (#987, §3.1). `rm` doesn't ask before
    deleting many matches.
13. **`tar`'s `-C <dir>` is a word that names one file too**: several matches refuse the line,
    `ambiguous directory: <pattern>` (§3.1).

Added 2026-12-30 (the user):

14. **Every bare word expands, as on Linux** (§3.1), `grep`'s text and a pattern as the command's own
    name (`./pl*`) too. "I'd like it to work as in linux."

## 9. Open

Nothing.
