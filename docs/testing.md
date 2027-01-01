# Testing policy

What to test, when, and what not to repeat. The commands are in
[development.md](development.md#before-a-pull-request). When another document disagrees with
this one, this one holds.

## In short

| When | Run | Not |
|---|---|---|
| Writing, and fixing what a review found | the tests of what changed (`just test-build`, `ctest --test-dir build-tests -R <name>`) | the whole suite |
| The review has passed, narrow change | the affected tests and `just lint`, then one push | `just pr-ready` |
| The review has passed, broad or risky change | `just pr-ready`, once, then one push | a push per fix |
| On the pull request | CI's required checks | the same checks again by hand |
| Only hardware can show it | a [board run](#board-runs) | one for every PR |
| Using a board | hold it [for that test only](#holding-a-board) | keeping it while you code or wait |
| An issue was fixed | a targeted board run that shows it is gone | the whole board run again |
| `main` moved under the PR | [nothing, if unrelated](#merging) | a new CI round for every commit |
| Long-term stability is at risk | ask the user for a [soak](#soaks) | a soak without their yes |
| A new test would be long | ask the user [first](#ask-first) | adding it to the host tests, CI or `just pr-ready` |

## Ask first

Claude tends to test too much. Two things need the user's explicit yes, each time:

- **A soak,** or any board run of hours: before it is scheduled or started.
- **An excessively long test** in the development cycle, that is the host tests, CI or `just pr-ready`:
  before it is added, or an existing one is made that long. Over about 20 s counts as long. Say what it
  shows, how long it takes and when it runs.

A design note, a plan or another session's word isn't that yes. Without it, leave the test out, or keep it
as a tool that is run by hand. Tests of optional tools (benchmarks, load tests, soaks) aren't host tests
unless the user asked for that. When in doubt, take the shortest test that shows the change works.

## The order

1. Write the change and commit it locally, running only the tests it affects.
2. An independent review reads the local commit, before any full run and before a push.
   Fixes go back to the same reviewer, again with only the affected tests.
3. When the review has passed, on the final commit:
   - **a narrow change** (one area, its own tests cover it): the affected tests and `just lint`.
     CI runs the rest.
   - **a broad or risky one** (many areas, a shared header or format, storage, security, the
     build): `just pr-ready`, once.

   Push only if the checks passed: read their own exit status, not a pipe's.
4. Open the PR, wait for CI, merge.

## Apps and C programs

A change that is all in `apps/` or `sdk/` needs only its own tests, and `just lint`: `just test-apps` for the apps in
Lua, `just test-sdk` for `sdk/` and the apps in C. A change to `src/native/`, to
`src/core/core1_regions.*` (the emulator builds it) or to the headers C programs share needs `just test-sdk` too, and so does one to the
sources mail's viewer is built from (`apps/mail/proto/mime*`, `src/files/path.*`, `src/shell/termtext.*`). The host tests build
some sources in `apps/` too (`apps/mail/*.c`, `apps/irc/irc_*.c`): a change to one needs those tests.

`sdk/tests/hard-cases.py` has the hardest cases for the C compiler, over 500 programs, and isn't part of `just test-sdk`. Run it by hand after a
change of the compiler's code generator or run time library, or of how SOS loads and switches programs: first in the emulator (`build`, then
`emulate`: about two minutes), and on a board only for what the emulator can't show, about 10 minutes in a slot of its own.

## The slow ext4 sweeps

46 host tests are slow: the sweeps, which cut the power after every write of a workload, fail
every allocation in it, or stop a folder's listing at every step, and the two
longest ext4 suites (`fs_ext4`, in parts, and `stage_ext4`). They are about 70% of the suite's CPU time, and carry the ctest label `sweep`
(`tests/CMakeLists.txt`).

- `just pr-ready` and CI on a pull request run a sweep only when the change touches what its
  program is built from: `tools/test-changed.py` asks ninja, so no list needs keeping. A change to
  `src/fs/fs.c` runs those over the file layer; one to
  `src/shell/shell.c` runs none. When it can't tell, all of them run.
- **Every push to `main` and the nightly run do them all**, so a release's commit always has.
  What a pull request can miss is a sweep broken through a header outside `src/fs`,
  `src/files`, `apps/mail`, `config/lwext4`, `tests/` and `lib/`: `main`'s run shows it some 15 minutes after the
  merge. A red `main` is fixed or reverted before anything else merges.
- The ext4 tests without the label run on every change: one sweep, `fs_ext4_cuts_staged`, and
  each command's own tests over ext4 among them.
- `just test` runs everything; `just test -LE sweep` leaves these 46 out.
- A new test that takes over about 20 s of a core needs the user's yes ([Ask first](#ask-first)); one that
  takes it by sweeping then gets the label (`sos_sweep()`).

## Board runs

A board run is optional. Do one when the point of the change, or its main risk, is where host
tests can't reach: timing, drivers, DMA, flash, boot, memory placement, a screen. Otherwise skip
it, and say in the PR that it was skipped and why.

When there is one:

- on the reviewed commit.
- holding the board's slot ([Holding a board](#holding-a-board)).
- smoke plus the feature's own checks for a feature; for a fix, only the targeted run below. Either
  from a checkout with current `main`'s `tools/board/`.

**After fixing an issue** that shows on a board, a targeted run verifies the fix: reproduce what
failed, and see that it no longer does. It checks that issue, not everything again.

## Holding a board

Hold a board only while a specific test or task is using it, and name that test in the slot's
note (`lock.sh take` needs one; [Boards and board slots](development.md#boards-and-board-slots)).

- Before taking it, have the image built and the test ready. A release preset needs
  `-DSOS_PERMANENT_COMMANDS=OFF` for a shared board, which refuses the image otherwise
  ([Boards and board slots](development.md#boards-and-board-slots)).
- Flash the image your test needs: the board has whatever the last session left on it. Nobody
  puts `main` back before releasing.
- Release it before you edit code, wait for a review or CI, or stop for the user. Take it again
  for the retest.
- If you run over, extend once, with the reason in the note, or release.
- Soaks and long measurements: with the user's yes ([Ask first](#ask-first)), and named in the note.

## Soaks

A soak is for a change that might risk long-term stability: large file system changes, the
scheduler, clocks and the like. Other changes don't get one, and this kind only with the user's explicit
yes ([Ask first](#ask-first)).

## Merging

A PR merges when its review has passed (a re-check included, if something was pushed after it) and
every required check is green. Fetch `main` just before.

If `main` has moved since that CI run, look at what it gained (`git log -p HEAD..origin/main`):

- **Unrelated:** merge. Neither side changes a function, type, format or build setting the other
  uses, and no file is changed on both sides. `main`'s own CI run tests the result.
- **The same file on both sides, in `tests/`, `tools/`, `docs/`, the justfile or any `.md`:**
  merge on the CI run you have if git merges it without a conflict, you have read both edits and
  neither depends on the other, and the affected tests pass on the merged result. For that, merge
  `main` in locally, run them (`just test -R '<names>'`), and don't push the merge.
- **The same file on both sides, anywhere else** (sources, configuration, libraries, the build
  files), or a conflict: related.
- **Related, or unclear:** merge `main` into the branch, push, and wait for CI.

`just pr-ready` warns when `main` has moved. On a conflict, or a file changed on both sides that needs a
new CI round, it fails at once and checks nothing.

Leave the checkout alone while `just pr-ready` runs: a merge, a commit or an edit in between
gives results of a mixed tree. It fails if the checkout is another one at its end.

Watch `main`'s run after merging: a failure there comes first.
