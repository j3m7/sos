# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# Shortcuts for everyday commands. Optional: everything here calls CMake, Ninja or a script in
# tools/, and works the same typed by hand. `just` with no arguments lists the recipes.
#
# The build itself is CMake + Ninja; nothing is built by this file. Paths, keys and board
# configuration stay where they are (local.cmake, provision.conf, the environment), never here.
# Writing OTP memory is deliberately not a recipe: it is a hand-run procedure (docs/otp/).

set shell := ["bash", "-euo", "pipefail", "-c"]

# List the recipes
default:
    @just --list --unsorted

# Configure (if needed) and build the firmware; preset: any in CMakePresets.json (debug, release,
# minsize, plus2w-release, ...), built in that preset's own binaryDir
build preset="debug":
    #!/usr/bin/env bash
    set -euo pipefail
    dir=$(tools/preset-dir.py {{ quote(preset) }})
    tools/build-dir.sh "$dir"
    [[ -f $dir/build.ninja ]] || cmake --preset {{ quote(preset) }}
    # A library's pin that moved since CMake ran here (a pull, a checkout): CMake runs again.
    [[ ! -f $dir/sos-deps.pins ]] ||
        cmake -DTOP="$PWD" -DRECORD="$dir/sos-deps.pins" -DUPDATE=ON -P cmake/deps_pins.cmake
    cmake --build --preset {{ quote(preset) }}

# Configure and build in another directory: `just build-in build-unsigned -DSOS_SIGN_KEY=none`
[positional-arguments]
build-in dir *cmake_args:
    tools/build-dir.sh {{ quote(dir) }}
    cmake --preset debug -B {{ quote(dir) }} "${@:2}"
    cmake --build {{ quote(dir) }}

# Docs: docs/design/build-features.md §8; `just features lua-release plus2w` builds only those two.
# Build every feature combination (build-features/<name>) and show sizes; a warning fails
[positional-arguments]
features *names:
    tools/features.sh "$@"

# Eight feature combinations for a check before a PR: the default, Lua on, the
# Pico Plus 2 W, everything with the test commands (code only they compile, as `health fault`),
# the optimised builds, whose warnings differ (release, minsize, the Plus as Release), and a board with no card
# (it leaves out most of src/files/, so a call from elsewhere into that code fails only there, at the link); CI builds them all
# (`just features`, the same lock)
features-fast:
    tools/features.sh full lua-release plus2w full-test release minsize plus2w-release pico2w-none

# Host unit tests, built with Ninja and run in parallel; extra arguments go to ctest, e.g.
# `just test -R 'config|words'` (`just test -j1` runs them one at a time)
[positional-arguments]
test *ctest_args: test-build
    tools/clean-tmp.sh
    ctest --test-dir build-tests --output-on-failure -j"$(nproc)" "$@"

# The tests of the apps in Lua (apps/), side by side; needs Lua 5.5
test-apps:
    apps/tests/all.sh

# The tests of sdk/ and the apps in C, with the PC's build of our compiler (sdk/README.md), made in <cc> if it isn't there;
# needs Python's unicorn package ($PYTHON: a Python that has it). SOS_SHARED= is the C library in each program instead of shared
test-sdk cc="build-cc":
    sdk/tools/build-cc.sh {{ quote(cc) }}
    sdk/tests/programs.sh {{ quote(cc) }}
    sdk/tests/libc.sh {{ quote(cc) }}
    SOS_SHARED= sdk/tests/libc.sh {{ quote(cc) }}
    sdk/tests/offers.py libc
    "${PYTHON:-python3}" sdk/tests/string-asm.py {{ quote(cc) }}
    sdk/tests/bool.sh {{ quote(cc) }}
    sdk/tests/screen.sh {{ quote(cc) }}
    sdk/tests/piped.sh {{ quote(cc) }}
    sdk/tests/views.sh {{ quote(cc) }}
    SOS_SHARED= sdk/tests/self.sh {{ quote(cc) }}
    SOS_SHARED= apps/tetris/tests/test.sh {{ quote(cc) }}
    SOS_SHARED= apps/irc/tests/test.sh {{ quote(cc) }}
    sdk/tests/self.sh {{ quote(cc) }}
    sdk/tests/compress.sh {{ quote(cc) }}
    apps/tetris/tests/test.sh {{ quote(cc) }}
    apps/mail/tests/test.sh {{ quote(cc) }}
    apps/mail/tests/sync.sh {{ quote(cc) }}
    apps/mail/tests/send.sh {{ quote(cc) }}
    apps/mail/tests/reader.sh {{ quote(cc) }}
    apps/mail/tests/write.sh {{ quote(cc) }}
    apps/tests/make.sh {{ quote(cc) }} mail mail "no accounts" accounts
    apps/irc/tests/test.sh {{ quote(cc) }}
    apps/base/tests/less.sh {{ quote(cc) }}
    apps/base/tests/edit.sh {{ quote(cc) }}
    apps/base/tests/man.sh {{ quote(cc) }}
    apps/base/tests/pkg.sh {{ quote(cc) }}
    apps/base/tests/watch.sh {{ quote(cc) }}
    apps/tests/make.sh {{ quote(cc) }} irc irc "usage: irc" --help
    apps/tar/tests/test.sh {{ quote(cc) }}
    apps/http/tests/test.sh {{ quote(cc) }}
    apps/gzip/tests/test.sh {{ quote(cc) }}
    apps/lua/tests/test.sh {{ quote(cc) }}

# Every app's package, Tetris, mail, irc, cc, tar, gzip, http, lua and base built first: in apps/out, not signed; or signed with <key> in <directory>, to publish
packages key="" directory="":
    apps/packages.sh {{ if key + directory == "" { "" } else { quote(key) + " " + quote(directory) } }}

# Configure and build the host tests in build-tests/ without running them
test-build:
    #!/usr/bin/env bash
    set -euo pipefail
    tools/build-dir.sh build-tests
    # A build-tests/ made with another generator (Unix Makefiles, before Ninja) is configured
    # again from scratch: CMake can't change the generator of a build directory.
    if [[ -f build-tests/CMakeCache.txt ]] &&
            ! grep -qx 'CMAKE_GENERATOR:INTERNAL=Ninja' build-tests/CMakeCache.txt; then
        rm -rf build-tests/CMakeCache.txt build-tests/CMakeFiles
    fi
    cmake -G Ninja -S tests -B build-tests
    cmake --build build-tests

# A worktree for a new branch on this machine's own disk, ready to build (tools/worktree.sh)
new-worktree branch base="origin/main":
    tools/worktree.sh new {{ quote(branch) }} {{ quote(base) }}

# After a merge: the branch's worktree, builds and local branch (--force if not merged)
[positional-arguments]
drop-worktree branch *force:
    tools/worktree.sh drop {{ quote(branch) }} "${@:2}"

# Copy the Pico SDK to the local disk again, and make the submodule libraries' trees for this checkout's pins (a build makes its own when one is missing)
sync-deps:
    tools/worktree.sh deps-sync

# Checks before a broad or risky PR, once, after its review (docs/testing.md): main merged, the host tests the
# change needs, lint, tidy, and the builds whose warnings fail CI
[positional-arguments]
pr-ready *opts:
    tools/pr-ready.sh "$@"

# shellcheck on the shell scripts, tests that are never run, messages printed as output
lint:
    tools/lint-shell.sh
    tools/lint-keys.sh
    tools/lint-printf.py
    tools/lint-tests.sh
    tools/lint-messages.py
    tools/lint-console-only.py
    tools/lint-fs-headers.py
    tools/lint-sd-log.py
    tools/lint-fixed-creds.py
    tools/lint-script-core1.sh
    tools/lint-app-versions.py
    tools/release/no-image-check.py --tree

# clang-tidy on SOS's C sources (checks in .clang-tidy); extra arguments: only those files
[positional-arguments]
tidy *files:
    tools/tidy.sh "$@"

# libFuzzer on a parser (clang): any tests/fuzz/fuzz_<target>.c, e.g. http, config, sftp, mail_sync (docs/development.md)
fuzz target seconds="60":
    tools/build-dir.sh build-fuzz
    [[ -f build-fuzz/build.ninja ]] || CC=clang cmake -S tests -B build-fuzz -G Ninja -DSOS_FUZZ=ON
    cmake --build build-fuzz --target {{ quote("fuzz_" + target) }}
    mkdir -p {{ quote("build-fuzz/corpus/" + target) }} {{ quote("build-fuzz/crashes/" + target) }}
    seeds=(); for d in {{ quote("tests/fuzz/corpus/" + target) }} {{ quote("build-fuzz/seeds/" + target) }}; do [[ ! -d $d ]] || seeds+=("$d"); done; \
        {{ quote("build-fuzz/fuzz_" + target) }} -max_total_time={{ quote(seconds) }} \
        {{ quote("-artifact_prefix=build-fuzz/crashes/" + target + "/") }} \
        {{ quote("build-fuzz/corpus/" + target) }} "${seeds[@]}"

# A firmware signing key (secp256k1, outside the repository, mode 600), its hash for boards.conf, and the local.cmake line
[positional-arguments]
make-sign-key *file:
    tools/make-sign-key.sh "$@"

# Which key a build's image is signed with, and the flash guard's verdict; flashes nothing
flash-check preset="debug":
    tools/flash.sh -n "$(tools/preset-dir.py --or-dir {{ quote(preset) }})/sos.bin"

# flash-check for every build directory that has an image
flash-check-all:
    #!/usr/bin/env bash
    set -uo pipefail
    status=0
    for bin in build/sos.bin build-*/sos.bin; do
        [[ -e $bin ]] || continue
        echo "== $bin"
        tools/flash.sh -n "$bin" || status=1
    done
    exit $status

# Build (configuring first if needed), check, ask, then flash (preset: as `just build`, or a build directory as `just build-in` names it; serial: default $SOS_FLASH_SERIAL)
flash preset="debug" serial="":
    #!/usr/bin/env bash
    set -euo pipefail
    dir=$(tools/preset-dir.py --or-dir {{ quote(preset) }})
    if [[ ! -f $dir/build.ninja ]]; then
        tools/build-dir.sh "$dir"
        cmake --preset {{ quote(preset) }}
    fi
    [[ ! -f $dir/sos-deps.pins ]] ||      # as `just build`: a moved pin runs CMake again
        cmake -DTOP="$PWD" -DRECORD="$dir/sos-deps.pins" -DUPDATE=ON -P cmake/deps_pins.cmake
    cmake --build "$dir" --target sos
    [[ -z {{ quote(serial) }} ]] || export SOS_FLASH_SERIAL={{ quote(serial) }}
    tools/flash.sh -n "$dir/sos.bin"
    read -rp "Flash $dir/sos.bin to board ${SOS_FLASH_SERIAL:-(whichever is on USB)}? [y/N] " answer
    [[ $answer =~ ^([yY]|[yY][eE][sS])$ ]] || { echo "not flashed"; exit 1; }
    tools/flash.sh "$dir/sos.bin"

# Build the configuration record from a build's size and say where it would go; writes nothing (preset, serial, file: as `just provision`)
provision-check preset="debug" serial="" file="":
    #!/usr/bin/env bash
    set -euo pipefail
    dir=$(tools/preset-dir.py --or-dir {{ quote(preset) }})
    if [[ ! -f $dir/build.ninja ]]; then
        tools/build-dir.sh "$dir"
        cmake --preset {{ quote(preset) }}
    fi
    [[ -z {{ quote(serial) }} ]] || export SOS_FLASH_SERIAL={{ quote(serial) }}
    [[ -z {{ quote(file) }} ]] || export SOS_PROVISION_FILE={{ quote(file) }}
    cmake --build "$dir" --target provision-check

# Write a provisioning file by asking questions (networks, keys, passwords, zone, options); default provision.conf
setup-provision file="provision.conf":
    tools/setup-provision.sh {{ quote(file) }}

# Show where it goes, ask, then replace a board's configuration (preset: the board's build, e.g. plus2w-release, or a build directory; serial: default $SOS_FLASH_SERIAL; file: provision.conf)
provision preset="debug" serial="" file="":
    #!/usr/bin/env bash
    set -euo pipefail
    dir=$(tools/preset-dir.py --or-dir {{ quote(preset) }})
    if [[ ! -f $dir/build.ninja ]]; then
        tools/build-dir.sh "$dir"
        cmake --preset {{ quote(preset) }}
    fi
    [[ -z {{ quote(serial) }} ]] || export SOS_FLASH_SERIAL={{ quote(serial) }}
    [[ -z {{ quote(file) }} ]] || export SOS_PROVISION_FILE={{ quote(file) }}
    # The same command for both (the build's flash size, which a listed board's type must
    # match): the preview is what is written.
    cmake --build "$dir" --target provision-check
    read -rp "Replace that board's saved configuration? [y/N] " answer
    [[ $answer =~ ^([yY]|[yY][eE][sS])$ ]] || { echo "not provisioned"; exit 1; }
    cmake --build "$dir" --target provision

# Set up a board on USB whole: `just provision`, then its card's roots and time zones over SSH (host: how ssh reaches it; default its boards.conf host, else its address)
provision-all preset="debug" serial="" file="" host="":
    #!/usr/bin/env bash
    set -euo pipefail
    args=(--preset {{ quote(preset) }})
    [[ -z {{ quote(serial) }} ]] || args+=(--serial {{ quote(serial) }})
    [[ -z {{ quote(file) }} ]] || args+=(--conf {{ quote(file) }})
    [[ -z {{ quote(host) }} ]] || args+=(--host {{ quote(host) }})
    tools/board/provision-board.py all "${args[@]}"

# Bring a running board's card up to this checkout: roots, time zones; sends what differs (`--check`: only compares)
[positional-arguments]
provision-files host *opts:
    tools/board/provision-board.py files "${@:2}" {{ quote(host) }}

# The boards on USB: serial, running or BOOTSEL, name in boards.conf, console device; touches no board
show-connected-boards:
    tools/board/connected.sh

# Add, change or remove a board in this machine's boards.conf by answering questions (boards on USB are offered)
[positional-arguments]
setup-boards *board:
    tools/setup-boards.sh "$@"

# Ninja's own clean, not CMake's `clean` target: that one runs CMake first when a CMake file
# changed, so a build whose configuration no longer passes couldn't be cleaned.
# Delete one build's outputs (ninja clean), keeping its configuration; preset as `just build`, or a build directory
clean preset="debug":
    #!/usr/bin/env bash
    set -euo pipefail
    dir=$(tools/preset-dir.py --or-dir {{ quote(preset) }})
    # What targets name beside their outputs (ADDITIONAL_CLEAN_FILES), as CMake's `clean` does.
    [[ ! -f $dir/CMakeFiles/clean_additional.cmake ]] ||
        (cd "$dir" && cmake -P CMakeFiles/clean_additional.cmake)
    ninja -C "$dir" -t clean

# Delete build/ and every build-*/ (not local.cmake, provision.conf or other ignored files);
# a build directory kept off a shared folder (tools/build-dir.sh) goes with its symlink
[confirm("Delete build/ and every build-*/ directory? [y/N]")]
clean-all:
    #!/usr/bin/env bash
    set -euo pipefail
    for dir in build build-*; do
        [[ -d $dir || -L $dir ]] || continue
        if [[ -L $dir && ! -e $dir ]]; then
            echo "$dir: removing the symlink; what it points to isn't on this computer"
        elif [[ -L $dir ]]; then
            if target=$(tools/build-dir.sh --owned "$dir"); then
                rm -rf "$target"
            else
                echo "$dir: removing only the symlink (not one tools/build-dir.sh made here)"
            fi
        fi
        rm -rf "$dir"
    done

# Delete build trees under ~/.cache/sos-build whose checkout is gone (e.g. a removed worktree)
prune-builds:
    tools/build-dir.sh --prune

# Rebuild the time zone bundle (tz/zones.bundle) from the IANA release named in tz/VERSION
bundle-tz:
    tools/tz-bundle.sh

# Generate a bundle of root certs from this computer's trusted roots
bundle-root-certs:
    tools/root-bundle.sh
