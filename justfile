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
    cmake --build --preset {{ quote(preset) }}

# Configure and build in another directory: `just build-in build-unsigned -DSOS_SIGN_KEY=none`
build-in dir *cmake_args:
    tools/build-dir.sh {{ quote(dir) }}
    cmake --preset debug -B {{ quote(dir) }} {{ cmake_args }}
    cmake --build {{ quote(dir) }}

# Docs: docs/design/build-features.md §8; `just features no-lua plus2w` builds only those two.
# Build every feature combination (build-features/<name>) and show sizes; a warning fails
features *names:
    tools/features.sh {{ names }}

# Five feature combinations for a check before a PR: everything on, Lua off, mail off, the
# Pico Plus 2 W, and everything with the test commands (code only they compile, as `health
# fault`); CI builds them all (`just features`, the same lock)
features-fast:
    tools/features.sh full no-lua no-mail plus2w full-test

# Host unit tests, built with Ninja and run in parallel; extra arguments go to ctest, e.g.
# `just test -R config` (`just test -j1` runs them one at a time)
test *ctest_args:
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
    ctest --test-dir build-tests --output-on-failure -j"$(nproc)" {{ ctest_args }}

# A worktree for a new branch on this machine's own disk, ready to build (tools/worktree.sh)
new-worktree branch base="origin/main":
    tools/worktree.sh new {{ quote(branch) }} {{ quote(base) }}

# After a merge: the branch's worktree, builds and local branch (--force if not merged)
drop-worktree branch *force:
    tools/worktree.sh drop {{ quote(branch) }} {{ force }}

# Copy the dependencies named in the main checkout's local.cmake to the local disk again
sync-deps:
    tools/worktree.sh deps-sync

# Checks before a PR (main merged, test, lint, tidy, features-fast) and whether it needs dev-1
pr-ready *opts:
    tools/pr-ready.sh {{ opts }}

# shellcheck on the shell scripts, tests that are never run, messages printed as output
lint:
    tools/lint-shell.sh
    tools/lint-keys.sh
    tools/lint-printf.py
    tools/lint-tests.sh
    tools/lint-messages.py
    tools/lint-console-only.py

# clang-tidy on SOS's C sources (checks in .clang-tidy); extra arguments: only those files
tidy *files:
    tools/tidy.sh {{ files }}

# libFuzzer on a parser (clang): http nts_ke nts_ntp certbundle certchain config ping terminal words fsck fsck_exfat sums gz tar sshd_auth sftp_fs hostrec ssh sftp path sshd_tcp mail_sync dirtable ... (docs/development.md)
fuzz target seconds="60":
    tools/build-dir.sh build-fuzz
    [[ -f build-fuzz/build.ninja ]] || CC=clang cmake -S tests -B build-fuzz -G Ninja -DSOS_FUZZ=ON
    cmake --build build-fuzz --target {{ quote("fuzz_" + target) }}
    mkdir -p {{ quote("build-fuzz/corpus/" + target) }} {{ quote("build-fuzz/crashes/" + target) }}
    {{ quote("build-fuzz/fuzz_" + target) }} -max_total_time={{ quote(seconds) }} \
        {{ quote("-artifact_prefix=build-fuzz/crashes/" + target + "/") }} \
        {{ quote("build-fuzz/corpus/" + target) }} {{ quote("tests/fuzz/corpus/" + target) }}

# Which key an image is signed with, and the flash guard's verdict; flashes nothing
flash-check dir="build":
    tools/flash.sh -n {{ quote(dir / "sos.bin") }}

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

# Build (configuring first if needed), show the flash guard's verdict, ask, then flash (serial: default $SOS_FLASH_SERIAL)
flash serial="" dir="build":
    #!/usr/bin/env bash
    set -euo pipefail
    if [[ ! -f {{ quote(dir / "build.ninja") }} ]]; then
        tools/build-dir.sh {{ quote(dir) }}
        cmake --preset debug -B {{ quote(dir) }}
    fi
    cmake --build {{ quote(dir) }} --target sos
    [[ -z {{ quote(serial) }} ]] || export SOS_FLASH_SERIAL={{ quote(serial) }}
    tools/flash.sh -n {{ quote(dir / "sos.bin") }}
    read -rp "Flash {{ dir }}/sos.bin to board ${SOS_FLASH_SERIAL:-(whichever is on USB)}? [y/N] " answer
    [[ $answer =~ ^([yY]|[yY][eE][sS])$ ]] || { echo "not flashed"; exit 1; }
    tools/flash.sh {{ quote(dir / "sos.bin") }}

# Build the configuration record and say where it would go; writes nothing
provision-check serial="" file="":
    tools/provision.sh -n {{ if serial != "" { "-s " + quote(serial) } else { "" } }} {{ quote(file) }}

# Show where it goes, ask, then replace a board's configuration (serial: default $SOS_FLASH_SERIAL; file: provision.conf; dir: the board's build, e.g. build-plus2w-release)
provision serial="" file="" dir="build":
    #!/usr/bin/env bash
    set -euo pipefail
    [[ -z {{ quote(serial) }} ]] || export SOS_FLASH_SERIAL={{ quote(serial) }}
    [[ -z {{ quote(file) }} ]] || export SOS_PROVISION_FILE={{ quote(file) }}
    # The same command for both (the build's flash size, which a listed board's type must
    # match): the preview is what is written.
    cmake --build {{ quote(dir) }} --target provision-check
    read -rp "Replace that board's saved configuration? [y/N] " answer
    [[ $answer =~ ^([yY]|[yY][eE][sS])$ ]] || { echo "not provisioned"; exit 1; }
    cmake --build {{ quote(dir) }} --target provision

# SSH hardware test, e.g. `just hw-ssh 192.168.1.20 -u me -q`
hw-ssh host *opts:
    tools/test/ssh-hw-test.sh {{ opts }} {{ quote(host) }}

# SFTP hardware test (needs a formatted SD card), e.g. `just hw-sftp 192.168.1.20 -u me`
hw-sftp host *opts:
    tools/test/sftp-hw-test.sh {{ opts }} {{ quote(host) }}

# Delete one build directory's outputs (ninja clean), keeping its configuration
clean dir="build":
    cmake --build {{ quote(dir) }} --target clean

# Delete build/ and every build-*/ (not local.cmake, provision.conf or other ignored files);
# a build directory kept off a shared folder (tools/build-dir.sh) goes with its symlink
[confirm("Delete build/ and every build-*/ directory? [y/N]")]
clean-all:
    #!/usr/bin/env bash
    set -euo pipefail
    for dir in build build-*; do
        [[ -d $dir ]] || continue
        if [[ -L $dir ]]; then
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
