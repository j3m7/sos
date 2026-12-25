# Releasing SOS: runbook

How a commit on `main` becomes a release: a signed tag, the files CI makes from it, and the
notes. Each step gives a command, what you should see, and when to stop. Why the
process is this way is in issue #658. How versions are numbered and stamped into an image is in
[building.md](building.md#versions). What the release workflow does is in
[development.md](development.md#ci).

- **If what you see differs from "You should see", stop.** Don't retry and don't go on.
- **Step 7 needs the release signing key.** Only the user signs and pushes a release tag. Until
  then, everything is reversible and nothing is public.
- Run from the top of a worktree of your own (`just new-worktree release-<version>`), never from
  the main checkout.
- Expect half a day: most of it is the feature review in step 3.

**What a release holds.** No firmware image (the user, 2026-12-06): every image with
networking links the Wi-Fi driver, whose terms in the Pico SDK SOS builds with may conflict with
the GPL, so releases publish none until the SDK carries cyw43-driver v2.0.0
([design/build-targets.md](design/build-targets.md) §6, THIRD_PARTY.md). A release is
`sos-<tag>-source.tar.gz` (the tree and its submodules), `sos-<tag>-licenses.tar.gz`, the man
and time zone bundles, `sos-<tag>-provision.conf.example`, `SHA256SUMS` and the notes, which
say how to build each target from the tag. There is no tools tarball any more (the user,
2026-12-06): everyone builds from the tag, and its checkout has the tools. The workflow still
builds every target, as a check, and uploads only the build logs.

## 0. Bring the documented sizes up to date (before choosing the commit)

The docs quote image sizes, flash use, and heap, stack and RAM figures. Bring the sizes up to
date on `main` before you choose the commit, so the release carries them and step 6 has only
the memory figures left. List the lines that quote one:

```sh
git grep -nE '[0-9][0-9,.]* ?(KB|MB|kB|bytes)\b' -- README.md ':(glob)docs/*.md' \
    ':(glob)man/*.txt' ':(glob)src/*/README.md' |
  grep -iE 'image|flash|heap|\bRAM\b|free|stack|bss|\btext\b'
```

You should see about 90 lines. Most are limits set in the code (the 64 KB reserve, a 32 KB
stack, a 4 KB ring) and stay as they are. The ones that are measurements, and drift:

- README.md, "Small": the image's size range and the heap's size.
- docs/building.md: the preset table (image, handshakes, stack peak) and the `-O2` section.
- docs/system.md: the `image:` line of the build's size check, the stack peak after SSH logins,
  and "What runs together in the heap" (the heap's size, a fresh boot, each SSH session).
- man/mem.txt: the heap's size and the shell's share per login; docs/remote-access.md and
  man/tar.txt: the heap per login and per SSH session.
- docs/feature-review.md, section 1: the sizes `just features` prints.

The sizes, from current `main` (a scratch directory, not your release `dist/`):

```sh
tools/release/build.sh release-dev size-check /tmp/size-check
arm-none-eabi-size /tmp/size-check/sos-size-check-release-dev-INSECURE.elf
grep 'image: .* KB of' /tmp/size-check/build-release-dev.log
just features
```

with `just build` and `just build minsize` for the debug and minsize rows (their `image:` line
is in the build output). Update each size, or mark it with its date if it isn't re-measured,
in a pull request, and choose `$C` after it merges. The board figures (handshakes,
stack, heap) wait for the candidate: step 4 takes them.

In the same pull request, once its pages are final, rebuild the manual pages' archive, which
`man install` downloads and other pull requests leave alone:

```sh
tools/man-bundle.sh --archive
tools/man-bundle.sh --check-archive     # You should see: man: <n> pages, archive current
git add man/pages.tar.gz docs/commands.md
```

A page changed on `main` after that needs it again. The release gate refuses a tag whose archive
is out of date, so run `--check-archive` once more at `$C`.

## Before you start

- [ ] Your worktree is at the commit you mean to release, and that commit is on `main`. Set
      these once, in a terminal that stays open:

      ```sh
      export V=v0.1.0                     # the release: see "Which number" below
      export C=$(git rev-parse origin/main)   # or the main commit you chose
      git fetch -q origin --tags && git checkout -q --detach "$C" && git status --short
      ```

      You should see no output from `git status`.
- [ ] `main`'s 9 CI checks passed on `$C`:
      `gh api "repos/j3m7/sos/commits/$C/check-runs?per_page=100" -q '.check_runs[] | "\(.name) \(.conclusion)"'`
      lists the 9 CI checks (`clang-tidy`, `features 1/6` to `6/6`, `host tests and lint`,
      `host tests (Fortify)`), each ending in `success`. Other runs on the commit (fuzz, a
      candidate's release workflow, a nightly CI rerun) add lines of their own. If one of the 9
      is missing or still running, wait for it.
- [ ] The tag doesn't exist yet: `git ls-remote --tags origin "$V"` prints nothing.
- [ ] `$C` has the newest release pipeline on `main` (the last change to
      `.github/workflows/release.yml`, `tools/release/` or `.github/actions/setup/`):

      ```sh
      A=$(git log -1 --first-parent --format=%H origin/main -- .github/workflows/release.yml tools/release .github/actions/setup)
      git merge-base --is-ancestor "$A" "$C" && echo ok
      ```

      prints `ok`. A tag runs the pipeline of its own commit, so an older commit releases with
      an older pipeline: before #733 (`ee1a5413`) one still built and published the Wi-Fi and
      dev-key-signed images. **Stop** if it prints nothing. For a patch release from
      `release/vX.Y` ("Patch an older release"), check instead that
      `git diff "$C" origin/main -- .github/workflows/release.yml tools/release .github/actions/setup`
      prints nothing.

### Which number

Releases are `vMAJOR.MINOR.PATCH`, and they stay at `v0.x` until the user declares 1.0. A
candidate is `vMAJOR.MINOR.PATCH-rc.N`. Bump against the previous release
(`git describe --tags --abbrev=0 --match 'v[0-9]*' "$C"`):

| Bump | When |
|---|---|
| PATCH | fixes only |
| MINOR | features, and any change of the settings' format |
| MAJOR | a card layout or sealed-format change: the card must be reformatted or the board provisioned again |

That format is `SETREC_FORMAT` in `src/core/setrec.h`; compare it with the previous release,
not counting candidates: people upgrade from releases. Going back past it loses the saved
configuration:

```sh
git diff "$(git describe --tags --abbrev=0 --match 'v[0-9]*' --exclude '*-rc.*' "$C")" "$C" -- src/core/setrec.h | grep SETREC_FORMAT
```

The release notes' upgrade facts make the same comparison (and, for a candidate, one with the
candidate before it).

Release a candidate first (`$V` = `v0.1.0-rc.1`), then the release itself from the same commit
once the candidate holds up.

**The first candidate is also the publish job's first run.** A dry run (a pull request changing
the release tooling, or a workflow_dispatch) runs the gate, the builds and the packaging, but
never the publish job. So `v0.1.0-rc.1` is the first time the attestation and
`gh release create` run at all. Watch that job closely in step 8, and expect to fix it on
`main` and tag `-rc.2`.

## 1. Build the candidate image

```sh
tools/release/build.sh release-dev "$V" dist
```

You should see `build: release-dev: SOS-COMMIT=<first 12 digits of $C>`, then four files,
`dist/sos-$V-release-dev-INSECURE.{bin,elf,uf2,unsealed.elf}`. This is the release preset, with Wi-Fi, signed
with the public development key that dev-1 trusts: the image you test (a release publishes no
image: [building.md](building.md#release-images-and-wi-fi)). Keep `dist/` local: never upload it
anywhere. `SOS-VERSION` is still the bare commit or the previous tag: the tag doesn't exist yet.

**Stop** if it says `FAILED` or `warning`: the commit isn't releasable as it is.

## 2. Flash it on dev-1

```sh
tools/board/lock.sh take --who "<your name>" --expect 4h --note "release $V" --wait
SOS_BOARD_WHO="<your name>" tools/flash.sh dist/sos-$V-release-dev-INSECURE.bin
```

dev-1 is found because it is attached and listed in your `boards.conf` (docs/development.md,
"Boards and board slots"); with another listed board attached too, add
`SOS_FLASH_SERIAL=<dev-1's serial>`. You should see the flash guard accept the image,
`dev-1: image built from <commit>, which contains <its min-image>` (dev-1's `min-image` in
`boards.conf`, a commit or a tag), and picotool load, verify and start it. On the board's
console, `version` says `SOS <describe> (<first 12 digits of $C>)`.

## 3. Walk the feature review on it

Follow [feature-review.md](feature-review.md), sections 1 to 18, on this image. You hold the
slot already, so skip its "Before you start" step about taking it.

You should see every step as written, or a note for each difference. A difference is a known
issue for the release notes (step 6), or a reason to stop: **stop** if one loses data, crashes
the board, or breaks a feature the release is for. Fix it on `main` and start again from
"Before you start" with the new commit.

## 4. Smoke, every feature combination and the fuzz corpora

Still on the board:

```sh
SOS_CONSOLE_PASSWORD=<dev-1's console password> tools/board/smoke.py --who "<your name>"
```

You should see every check pass (`N of N passed in S s`). While you still hold the board, take
the memory figures step 6 needs: on the console, `mem`; then open three SSH sessions
(`ssh sos` in three terminals) and `mem` on the console again. Keep both outputs. Then on this
machine:

```sh
just features && just test
```

You should see every combination build without a warning, and `100% tests passed`. `just test`
replays every fuzz target's corpus (`fuzz_<name>` tests). Also check the last nightly fuzz run on
`main` passed:

```sh
gh run list --workflow fuzz.yml --branch main --limit 1
```

You should see `completed  success`. **Stop** on any failure.

## 5. Give the board back

Release the slot. The image can stay: the next holder flashes the one it needs.

```sh
tools/board/lock.sh release --who "<your name>"
```

## 6. Write the tag message

### First: the memory figures

Step 0 brought the sizes up to date; the heap figures need the candidate on the board, so they
come from the two `mem` outputs of step 4 (idle, and with three SSH sessions). Compare them with
the memory spots step 0 lists: the heap's total, a fresh boot (`in use`), each SSH session
(`ssh/tls` for three, divided by three), the shell per login (`shell`) and the stack peak.
Update each figure, or mark it with its date if it isn't re-measured.

If nothing changed, go on to the message. If a figure changed, it goes to `main` in a
pull request (the man pages ship in the release's `man.tar.gz`, so the tag must
contain them: after changing one, rebuild their archive as in step 0), and its merge is the new `$C`:

1. Set `C` to the merge and check its 9 CI checks ("Before you start").
2. Build step 1 again from it. The image differs from the one you tested only in its embedded
   commit. Check that with `arm-none-eabi-size` on the old and the new `.elf`:

   ```sh
   e=sos-$V-release-dev-INSECURE.elf
   arm-none-eabi-size <old dist>/$e dist/$e
   ```

   You should see the same `text` and `data` on both lines; then the results of steps 2 to 4
   carry over, since the firmware is the same. **If `text` or `data` differ,** run steps 2 to
   5 again on the new image.

### Then: the message

The tag's message is the release notes' first section: the upgrade notes and known issues. CI
adds the rest (what became of the settings' format, how to build each target, the dependency table and the list
of pull requests). Write it to a file:

```text
SOS v0.1.0

Upgrade notes:
- The settings are stored as in v0.0.9: going back keeps them.
- <anything a person upgrading must do or know>

Known issues:
- #NNN <title>: <what happens, and the workaround if there is one>
```

The first line is the subject, `SOS <version>`. After it there must be at least one line of
text: the release workflow refuses a tag without it. Write "None." under a heading that has
nothing.

## 7. Sign and push the tag (the user)

The user does this step, with the release signing key: an SSH key, whose public half is
`keys/release-signing.pub` (`SHA256:EHVkGGD/31Th3OcwVrBW7Lhruz0weBjreUdwXBWCd58`).

```sh
git tag -s "$V" -F tag-message.txt "$C"
git -c gpg.ssh.allowedSignersFile=keys/allowed_signers tag -v "$V"
git push origin "$V"
```

You should see `Good "git" signature for sos-release with ED25519 key SHA256:EHVkGGD...` from
`git tag -v`, and the push create the tag on GitHub. **Stop** if the signature isn't good, or is
by another key: delete the local tag (`git tag -d "$V"`) and find out why before signing again.

The release gate verifies the signature too, against `keys/allowed_signers` as `main` has it
(not as the tagged commit has it): a tag signed by any other key, or with a signature block
typed into its message, fails the gate. The `tag -v` above catches that before the push.

### Setting up the signing key (once)

On the machine that signs, never in this repository:

```sh
ssh-keygen -t ed25519 -C "SOS release signing" -f ~/.ssh/sos_release
git config --global gpg.format ssh
git config --global user.signingkey ~/.ssh/sos_release.pub
```

`ssh-keygen` asks for a passphrase: give one. Then, in a pull request, put the public half in
`keys/release-signing.pub` and its line in `keys/allowed_signers` with the principal
`sos-release` (no email in the repository):

```text
sos-release namespaces="git" ssh-ed25519 AAAA... SOS release signing
```

and the fingerprint (`ssh-keygen -lf ~/.ssh/sos_release.pub`) in `keys/README.md` and above.
Optionally, `gh ssh-key add ~/.ssh/sos_release.pub --type signing --title "SOS release
signing"` lets GitHub mark the tags it signs as verified. A new key means a new
`keys/allowed_signers` line: keep the old one, so older tags still verify.

## 8. Watch the release workflow

```sh
gh run watch "$(gh run list --workflow release.yml --event push --limit 1 --json databaseId -q '.[0].databaseId')"
```

You should see the gate, three builds (release, minsize, plus2w), the deps
job (dependency table, license texts, source archive) and the package job finish green. The
publish job then waits in the `release` environment: the run shows "Waiting for review". The
user approves it in the web UI (the run's page, "Review deployments", tick `release`, "Approve
and deploy"); only the user approves it; no agent or session does. Then publish finishes green
too, in about 15 minutes in all. The package and publish logs each end with
`no-image-check: ok: N files, no image`; each build uploads only its log, and the deps job's
log shows the same check on its files. The gate's log lists what it checked
(`gate: ok: ...`). Until a release has gone through, the publish job (attestation and
`gh release create`) has never run: read its log.

**Stop** if a job fails. Nothing is published unless every job before publish passed. A tag
that failed the gate stays on GitHub until the user deletes it: ask the user. Don't delete
or move a pushed tag yourself.

Never "Re-run" a release run of an older tag, or `gh workflow run release.yml --ref` one: the
workflow comes from that ref, and the v0.1.0-rc.1 tag's builds the Wi-Fi and dev-key-signed
images again, into workflow artifacts any signed-in user can download. Any ref from before #1060
(an older tag, a branch whose pull request still carries the old `release.yml`, a
workflow_dispatch on one) still uploads its `image-offline` and `image-pico2` artifacts, kept 7
days: images without the Wi-Fi driver, as the old rule published, but images all the same.

## 9. Check what was published

```sh
gh release download "$V" -D rel
(cd rel && sha256sum -c SHA256SUMS)
git fetch -q origin main tag "$V"
signers=$(mktemp) && git show origin/main:keys/allowed_signers >"$signers"
commit=
git -c gpg.ssh.allowedSignersFile="$signers" tag -v "$V" &&
    commit=$(git rev-parse "$V^{commit}") && echo "$commit"
fail=0
if [ -z "$commit" ]; then echo "NOT VERIFIED: the tag's signature didn't check"; fail=1
else for f in rel/sos-"$V"-*; do
    if gh attestation verify "$f" --repo j3m7/sos \
        --signer-workflow j3m7/sos/.github/workflows/release.yml --source-ref "refs/tags/$V" \
        --source-digest "$commit" >/dev/null
    then echo "verified: $f"; else echo "NOT VERIFIED: $f"; fail=1; fi
done; fi
[ $fail = 0 ] && echo 'all files verified'
gzip -dc "rel/sos-$V-source.tar.gz" | git get-tar-commit-id
tools/release/no-image-check.py --release rel
```

You should see:

- every file `OK` from `sha256sum`;
- `Good "git" signature` for the release key from `tag -v` (against `main`'s
  `keys/allowed_signers`, as the gate checks it), then `$C` in full: the commit the signed tag
  names. **Stop** if it isn't `$C`. If the signature doesn't check, `commit` stays empty and
  the loop prints `NOT VERIFIED: the tag's signature didn't check` instead of checking files;
- `verified:` for every `sos-$V-*` file, then `all files verified`. Each file has its own
  attestation, and the check pins it to `.github/workflows/release.yml` at the tag and to the
  commit the signed tag names (`--source-digest`): a file built anywhere else, from another
  commit, or added by hand, prints `NOT VERIFIED`. `SHA256SUMS` is only the list of hashes, not
  signed, so its `OK` lines alone don't prove where a file came from. The release notes print
  the same checks for anyone who downloads;
- `$C` in full again: the source archive is of the tagged commit;
- `no-image-check: ok: 6 files, no image`: the release's files, and no image in any of them.

Then build from the tag, as the notes tell everyone to, and put that image on dev-1. It is the
commit you tested in steps 2 to 4, but now with the tag in it. dev-1 runs only signed images, so
build `release-dev`, signed with the public development key it trusts, in a slot of your own
(step 2's commands):

```sh
git checkout -q --detach "$V"
tools/release/build.sh release-dev "$V" dist-tag --describe "$V"
SOS_BOARD_WHO="<your name>" tools/flash.sh "dist-tag/sos-$V-release-dev-INSECURE.bin"
```

You should see `build: release-dev: SOS-COMMIT=<first 12 digits of $C> SOS-VERSION=$V`, then
the flash guard accept the image and `dev-1: ... is release $V, on main`. On the console,
`version` says `SOS $V (<commit>)` and `health` shows no FAIL. Run smoke on it as in step 4,
then give the board back (step 5).

**Stop** if a hash or any file's attestation doesn't verify, or the build from the tag fails:
tell the user, and don't announce the release.

## 10. Check the notes

Open the release on GitHub (`gh release view "$V" --web`). You should see:

- your tag message at the top;
- the upgrade facts, saying the same story about the settings as your message;
- what the release holds (no image), how to build each target with the Pico SDK's commit, and
  the dependency table;
- the generated list of pull requests since the previous release.

It is a pre-release for any `v0.x` and every candidate. Fix wording with
`gh release edit "$V" --notes-file <file>` if needed. Never add, replace or delete a file of a
published release: a file the workflow didn't build has no attestation, and the checks above
would then tell a reader to distrust it. If a file is wrong or missing, fix it on `main` and
tag a new candidate (step 1).

## Seal a release for your board

A release publishes no image: build yours from the tag (the release notes, or
[building.md](building.md#release-images-and-wi-fi)). `tools/release/build.sh` builds it
unsigned. A board with secure boot runs only images signed with a key whose hash is in its OTP,
so you seal it for that board yourself, with your own key. Nothing about that key ever goes to
CI.

Seal from the ELF as linked, `dist/sos-$V-<target>.unsealed.elf`, never from the `.elf` beside
it: every image is already sealed with its hash, and sealing a sealed image appends a second
signed block instead of replacing the first (#333). `tools/release/seal.sh` takes the steps the
build takes when it seals again (`tools/seal-check.sh`): seal with hash and signature, make the
`.bin` and `.uf2` from the sealed ELF, and verify all three. From the top of the tag's checkout:

```sh
tools/release/build.sh release "$V" dist --describe "$V"
tools/release/seal.sh "dist/sos-$V-release.unsealed.elf" <keys-dir>/sos-sign.pem sealed
```

It needs `picotool` 2.3.1 and the arm-none-eabi binutils on your machine, for
`arm-none-eabi-objcopy` (the host's own `objcopy` can't read an ARM image; set `OBJCOPY` to use
another, and `PICOTOOL` for another picotool). You should see `seal: sealed/sos-$V-release.{elf,bin,uf2}:
hash verified, signature verified`. Check which key it is signed with and flash it:

```sh
tools/flash.sh -n sealed/sos-$V-release.bin      # prints the key's hash
tools/flash.sh sealed/sos-$V-release.bin
```

**Stop** if the key hash isn't the one your board's OTP holds: a board with secure boot won't
start the image, and stays in its bootloader.

## Branches

Development is trunk-based: every change merges to `main`, and every release is a tag on
`main`. A `release/vX.Y` branch is made only when a release older than `main`'s needs a patch.

### Patch an older release

Only for a fix that can't wait for the next release from `main`, to a line `main` has moved
past (say `main` is at `v0.3.x` and boards in use run `v0.2.x`).

The tag runs the release tooling of its own commit (`.github/workflows/release.yml`,
`tools/release/`, `.github/actions/setup/`), and a `release/vX.Y` branch made from an old
release has that release's tooling, without the fixes made since. So the branch's tooling is
brought up to `main`'s first, in step 3, before anything is released from it.

1. Create the branch from the line's first release, once per line:

   ```sh
   git push origin "v0.2.0^{commit}:refs/heads/release/v0.2"
   ```

   You should see the branch created on GitHub.
2. **Before anything merges into it,** the branch needs the same protection as `main`: a
   `release/*` branch rule in the repository settings that requires the same 9 CI checks. The
   user sets this. The release gate trusts "on `release/vX.Y` with its checks green" only
   because of that rule: without it, anyone with push access could put an unchecked commit
   there. The gate refuses a patch release from a branch GitHub doesn't report as protected.
   **Stop** until the user confirms the rule is in place.
3. Bring the branch's release tooling up to `main`'s, in a pull request against
   `release/v0.2`:

   ```sh
   git switch -c release-tooling-v0.2 origin/release/v0.2
   git checkout origin/main -- .github/workflows/release.yml tools/release .github/actions/setup
   git commit -m "release: tooling from main"
   ```

   Then check `git diff origin/main -- .github/workflows/release.yml tools/release
   .github/actions/setup` prints nothing. If the new tooling needs files the old line doesn't
   have (a license text, a preset), bring those in the same pull request. Every patch release
   from the branch needs its tooling at `main`'s current one: repeat this step whenever `main`
   changes it.
4. Fix it on `main` first, then cherry-pick the fix into a pull request against
   `release/v0.2`. CI runs on the pull request, and again on the branch after the merge
   (ci.yml runs on pushes to `release/**`).
5. Release from the branch with this runbook, with `$C` the merge commit on `release/v0.2` and
   `$V` the next patch, `v0.2.1`. The gate accepts a commit on `release/vX.Y` only for a patch
   release `vX.Y.Z` with `Z` above 0, and only if the commit descends from the line's release
   `vX.Y.0` (an annotated tag on `main`). A `.0` release or a candidate must come from `main`.

## Out of scope

Updates over the network from here: a release is flashed over USB with `tools/flash.sh` or by copying
the `.uf2` to the board in BOOTSEL mode (not on a Pico Plus 2 W with update slots, which refuses it).
Such a board can also install a `sos.bin` from its card (`update install`, `man update`).
