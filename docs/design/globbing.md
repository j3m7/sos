# Globbing: design note

Status (2026-12-05): design only, nothing built. Issue #970. The user made the decisions in §8
on 2026-12-04 and 2026-12-05; every rule below that depends on one is marked with its number.
Three points are still open (§9) and marked **pending** where they apply.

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
| FatFs `f_findfirst()`/`f_findnext()` (`FF_USE_FIND 1`) | `lib/sdcard/src/ff15/source/ff.c:4740-4742` | **Not usable.** A name matches if either its long name or its 8.3 alias does, so `*.htm` matches `index.html` (alias `INDEX~1.HTM`), and `rm *.htm` would delete it. The design uses its own matcher over `f_readdir()`. Only FAT32 has aliases, and since [exfat-only.md](exfat-only.md) SOS mounts no FAT32 card, so this no longer applies; the matcher reads long names only anyway. |
| Tab reads a directory synchronously, capped at `TAB_DIR_MAX` entries ("it blocks the main loop") | `shell_list_dir()`, `src/files/files.c:750` | There is already a precedent for a bounded, blocking directory read while a line is handled. |
| Names are UTF-8 (`FF_LFN_UNICODE 2`); look-ups ignore case (`cat README` opens `readme`) | `config/fatfs/ffconf.h` wrapping `lib/sdcard/src/include/ffconf.h` | `?` matches one character, not one byte. Matching ignores case (§8, 3). |
| `ls` lists in directory order; nothing in `src/files` sorts | `src/files/files.c` | Glob results are sorted by the expander itself. |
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
- `**`, `{a,b}`, `~`, variables. They have no meaning in the current grammar and stay literal.
- Expanding a glob in place with Tab, as zsh does. Tab on a word with a wildcard offers nothing,
  as now (no name contains `*`). This could be added later.
- Making expansion a job that runs in steps. It is synchronous and capped (§4.5).

## 3. The rules

### 3.1 Which words are expanded (§8, 1)

A word is a *pattern* when it has a `*` or `?` that is not quoted or escaped. A pattern is
expanded only where a path is expected:

- The arguments of a command whose table entry has the new flag **`SHELL_GLOB`**. The set
  phase 2 wires: `cat`, `cd`, `du`, `edit`, `head`, `ls`, `more`, `sha1sum`, `sha256sum`,
  `sha512sum`, `tail`, `tar`, `wc`, `zcat`, and `grep` except its text word (below).
  - `rm`, `cp`, `mv` and `mkdir` get `SHELL_GLOB` in #987, when they take several paths, not in
    phase 2 (§8, 7). Their one- and two-path forms already run, so a wildcard given to them
    earlier would act on whatever one or two names matched: `rm x*` with one match deletes it,
    and `cp *.bak` with exactly two matches copies one over the other.
  - **pending (§9, D1):** `gzip` and `gunzip` delete each input once it is written, unless `-k`
    (`src/files/gzip.c`). Phase 2, or with the commands of #987.
  - **pending (§9, D2):** what `tar`'s archive word does when it matches several names.
- `grep`'s text word is never expanded. `fileform.c` already finds it (`grep_options()`); that
  function becomes public so the expander can skip that word.
- The path of `| tee [-a] <path>` and of `> <path>` / `>> <path>`. These must expand to exactly
  one name; otherwise the line fails with `ambiguous redirect: <pattern>`.
- Never the command name or a stage name, never a word starting with `-` (an option), and never
  a pattern in a filter stage's own words (`| grep a*` is text).

Everywhere else a `*` or `?` is plain text, as today. `echo what?`, `fetch https://x/?q=1` and
`lua -e 'print(2*3)'` don't change.

This is §8, 1. POSIX expands every unquoted word of every command, which would have made
`fetch` URLs and `lua -e` code need quotes.

### 3.2 Matching

- Wildcards match within one path component. `*` matches any run of characters, including none;
  `?` matches one character (a UTF-8 code point). Neither matches `/`.
- Case is ignored, the way FatFs ignores it when it opens a name (`ff_wtoupper()`), so the
  matches are exactly the names that `cat <name>` would open. §8, 3.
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
  does.** The rest of the line runs. No name can contain `*` or `?`, so the command reports it as
  a missing file and fails as it would for any missing file (`shell_job_failed()`):
  `rm *.tmp` with no `.tmp` files gives `rm`'s own error for `*.tmp`, and `cat a.txt *.log`
  prints `a.txt`, then the error for `*.log`. A redirect or `tee` path that matches nothing
  reaches the file layer as typed, which refuses it as an invalid name.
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

### 4.3 The expander: `src/files/glob_fs.c`

`const char *glob_expand(shell_t *sh, words_t *w, int argc, glob_buf_t **out)` runs after
`words_split()` and before `fileform_rewrite()`:

1. If no word in a globbing position (§3.1) has `WORD_GLOB`, it returns at once, allocating
   nothing. This is the common case, and nothing else about the line changes.
2. Otherwise it mounts the card and, for each pattern word, walks its components. A component
   without wildcards is joined on. A component with wildcards opens the directory built so far
   (`path_resolve()` against `sh->cwd`), reads it with `f_readdir()`, and keeps the names
   `glob_match()` accepts. Each result is written as in §3.3 into one growing heap block.
3. It sorts each pattern's matches, then builds a new word array: the words before, the
   matches, the words after, with the operators kept in place.
4. It returns NULL, or why the line can't run: a limit, a failed mount or no memory (§3.4). A
   pattern with no matches isn't a failure: it stays in the array as typed. On failure the
   expander frees everything.

`files/` owns it because it reads the card; `shell/` sees only the function, as it does with
`shell_list_dir()`.

### 4.4 Word storage and its lifetime

`words_t` changes from fixed arrays to pointers with a capacity: `char **v; unsigned char *kind;
int n, cap;`, plus its own storage for `SHELL_WORDS_MAX` words (`own_v`, `own_kind`).
`words_split()` points `v` and `kind` at that storage and sets `cap`; the expander points them
at a bigger array. Users index `w->v[i]` and `w->kind[i]` as before, and no declaration changes
(every `words_t` is filled by `words_split()`). The pointers into its own storage mean a
`words_t` must never be copied by value; none is (checked in phase 1, all eight sites are
locals passed by pointer).

The expansion (`glob_buf_t`: the word array and the names) is one `HEAP_EDIT` block owned by the
line's job context, a new `shell_ctx_t.glob` field. That means:

- it moves with the job on Ctrl-Z, `&`, `fg` and `bg`, as `pipe` and `chain` do;
- it is freed where the context is cleared when the job ends, or at the end of `run_words()` if
  the line started no job;
- a script's inner line keeps its own in `shell_sub_t.inner`.

So any pointer a command keeps into its `argv` lasts as long as it does today, for typed words
and expanded ones alike.

### 4.5 Blocking

Expansion runs synchronously, inside the handling of the line, like Tab's directory read. It is
bounded by `GLOB_SCAN_MAX` directory entries read across the whole line (§6). At the limit the
line is refused, never truncated. On exFAT a file takes at least three 32-byte directory
entries, so 1,024 names are about 190-380 sectors: **0.2-0.4 s** at 1.1 ms a sector
([email-sync.md](email-sync.md)). Phase 2's board run times a full 1,024-entry scan on dev-1;
over 0.5 s, `GLOB_SCAN_MAX` is lowered before it merges (§8, 9).

### 4.6 What a command sees

This is the interface #986 and #987 build on:

- A command gets plain `argc`/`argv`, as now. It can't tell an expanded word from a typed one,
  and needs no change to accept expanded words: only to take several paths.
- `argc` can reach `GLOB_WORDS_MAX` (256) after expansion, and the line's words up to
  `GLOB_WORDS_MAX` in all, operators included. Nothing below the shell may assume
  `SHELL_WORDS_MAX`; `fileform_rewrite()`'s `w->n + 2 > SHELL_WORDS_MAX` becomes a test against
  the array's capacity.
- Operators stay where they were: an expansion only replaces a plain word with plain words. The
  stage and redirect parsing (`pipe.c`) sees the same shape of line.
- Every `argv` word lives until the line's job ends (§4.4), so a job that steps through its
  files (`cat a b c`, `rm -r x y`) can keep `argv` pointers rather than copy the names.
- A pattern with no match reaches the command as the typed word (§3.4), so each multi-path
  command already reports it through its normal missing-file path, and goes on with the rest.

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
- **The inner-line check** (`shell_core.c:2690`) doesn't expand: it checks commands, not paths.
- **Protected paths** (`/sys`, `/var/conf`): expansion only reads names, which `ls` already shows
  any session. `rm /sys/log/*` from SSH is refused per file by `rm`'s own check, unchanged. I
  found no per-session *read* restriction in `src/files`; if one is added, `glob_expand()` must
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

All three refuse the line when reached (§3.4). The numbers are §8, 5.

Memory is taken only when it's needed. A line with no pattern in a globbing position allocates
nothing; the only standing cost is the `shell_ctx_t.glob` pointer in each job context. A line with
a pattern gets one `HEAP_EDIT` block sized to what matched, and the block grows with the matches
up to the limits above. It is taken with `heap_alloc_reserved()`, which leaves `HEAP_RESERVE` free
(#541), so running short refuses the line rather than starving TLS or SSH. It is freed when the
line ends (§4.4).

At these limits, one line's worst case is about 9.5 KB: 8 KB of names, 1 KB of word pointers and
256 bytes of kinds. A `DIR` and a `FILINFO` are used while a directory is read. Board-wide, only
lines still running hold a block: a foreground line per shell and up to `SOS_JOBS_BG_MAX`
background jobs. No board-wide cap is planned.

## 7. Phases and cost

1. **Split and matcher** (`words.c` `WORD_GLOB`, `glob.c`, `words_t` capacity): pure C, host
   tested and fuzzed, nothing user-visible yet. About 250 lines, half of them tests.
2. **Expander and wiring** (`glob_fs.c`, `SHELL_GLOB` on the commands of §3.1, the helper at
   the three places a line runs, `shell_ctx_t.glob`, docs, a `tools/board/smoke.d` case): about
   350 lines. Needs a board run (dev-1) for timing on a large directory (§4.5). It lands after
   #879 (a line refused at its start must count as failed: a line refused at a glob limit
   takes that path) and #884 (names cut at 256 bytes: expanded names go through the same
   output).

About two days in all. The order across the related changes (§8, 6):
1. [exfat-only.md](exfat-only.md) phase 1: refuse FAT32 cards at mount;
2. multi-file `cat`, `ls` and the filters' file forms (#986); globbing phase 1 can be built
   alongside, since nothing uses it yet;
3. globbing phase 2 (#970);
4. multi-file `rm`, `mkdir`, `cp` and `mv`, with their `SHELL_GLOB` (#987).

exfat-only.md's phase 2 (deleting the FAT32 code) can come anywhere after step 1. (Both
exfat-only.md phases are done: #973, then #981 and #984.) Step 2 gives
`*.log` somewhere to go. Putting the destructive commands last lets the matching rules be tested
by the read-only commands first.

## 8. Decisions (the user's, 2026-12-04)

1. **Where patterns expand: path arguments only.** That means the arguments of `SHELL_GLOB`
   commands (`grep`'s text word excepted), plus `tee`'s and redirect paths (§3.1). Not POSIX's
   every word.
2. **No match: pass the word on, as POSIX `sh` does** (§3.4). The command reports it as a
   missing file. Not zsh's refusal of the line.
3. **Case: ignored**, folded the way FatFs folds when it opens a name (§3.2).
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

## 9. Pending (sent to the user, 2026-12-05)

- **D1:** do `gzip` and `gunzip` get `SHELL_GLOB` in phase 2, or with #987's commands? Both
  delete their inputs once written (unless `-k`), so `gzip *` replaces every file. `zcat` only
  reads and stays in phase 2.
- **D2:** `tar`'s archive word (`tar cf b*.tar dir`, `tar xf *.tar`) matching several names:
  refuse unless it matches exactly one, like `>` and `tee` (§3.1); never expand it, like
  `grep`'s text word; or expand it as any path word.
- **D3 (#987):** a `cp` or `mv` destination that comes out of a pattern with several matches
  (`cp *.txt` with two matches copies one over the other; `mv *` moves everything into the last
  directory): refuse the line, or let it run as POSIX does.
