#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# clang-tidy (checks in .clang-tidy) on SOS's own C sources: src/ and tools/host/, not the
# third-party code (Lua, wolfSSL, wolfSSH, the SD driver, the copied pico-sshd).
#
#   tools/tidy.sh [file...]      all of SOS's sources, or only the files named
#
# Three compile databases (#548): the host tests' (build-tests/), for the sources the tests
# build; the firmware's (build/, the debug preset), read for the Cortex-M33 with the ARM
# toolchain's headers, for every firmware source, those the host tests also build included (they
# have firmware-only #if branches and 32-bit integers the host build doesn't see); and
# build-tidy/, the debug preset with the burn image, the test commands, the TLS profile and the
# directory tables (SOS_FEATURE_DIRTABLE, on by default, named anyway) on, for the sources only those options
# build. Each is configured here if it doesn't exist yet, and configured again if a CMakeLists.txt
# or cmake/ file changed since (#1025: a worktree older than a new configure-time header,
# sos_bundle_hashes.h, failed tidy with "file not found"); the firmware ones also need one build
# for their generated files.
#
# Exits 1 if there are findings, 2 if clang-tidy couldn't do its job (not installed, crashed, a
# toolchain missing): its errors are shown, and "no findings" is never said then.

set -euo pipefail
cd "$(dirname "$0")/.."
root=$PWD
tools/build-dir.sh build build-tests build-tidy

command -v clang-tidy >/dev/null || { echo "tidy: clang-tidy isn't installed" >&2; exit 2; }
command -v arm-none-eabi-gcc >/dev/null ||
    { echo "tidy: arm-none-eabi-gcc isn't installed (the firmware's headers)" >&2; exit 2; }

# An existing build directory: Ninja's own build.ninja target runs cmake again only when one of
# the files configure read (every CMakeLists.txt, cmake/*.cmake, the presets) is newer, and does
# nothing otherwise. A directory made with another generator is left to its own owner (just test).
reconfigure() {      # reconfigure <dir>
    [[ ! -f $1/build.ninja ]] || cmake --build "$1" --target build.ninja >/dev/null ||
        { echo "tidy: configuring $1 again failed (its errors above)" >&2; exit 2; }
}

if [[ -f build-tests/compile_commands.json ]]; then
    reconfigure build-tests
else
    # Ninja, as `just test` makes it: with another generator its next run starts over.
    cmake -G Ninja -S tests -B build-tests -DCMAKE_EXPORT_COMPILE_COMMANDS=ON >/dev/null
fi
if [[ -f build/compile_commands.json ]]; then
    reconfigure build
else
    cmake --preset debug >/dev/null
fi
[[ -f build/generated/sos_version.c ]] || cmake --build build >/dev/null
# The option-gated sources (CMakeLists.txt: SOS_BURN_IMAGE, SOS_TEST_COMMANDS, SOS_TLS_PROFILE,
# SOS_FEATURE_DIRTABLE). A build-tidy/ configured before DIRTABLE was added is configured again
# with it.
if [[ -f build-tidy/compile_commands.json ]] &&
        grep -q '^SOS_FEATURE_DIRTABLE:BOOL=ON' build-tidy/CMakeCache.txt; then
    reconfigure build-tidy
else
    cmake --preset debug -B build-tidy -DSOS_BURN_IMAGE=ON -DSOS_TEST_COMMANDS=ON \
        -DSOS_TLS_PROFILE=ON -DSOS_FEATURE_DIRTABLE=ON -DSOS_SIGN_KEY=none >/dev/null 2>&1
fi
[[ -f build-tidy/generated/sos_version.c ]] || cmake --build build-tidy >/dev/null

# Which database each source is read from: the host's when the tests build it.
mapfile -t lists < <(python3 - "$root" "$@" <<'EOF'
import json, os, sys
root, wanted = sys.argv[1], {os.path.abspath(f) for f in sys.argv[2:]}
def ours(f):
    rel = os.path.relpath(f, root)
    return (rel.startswith(("src/", "tools/host/")) and rel.endswith(".c")
            and "pico-sshd" not in rel and rel != "src/ssh/sftp_wolf.c"
            and rel != "src/lua/lstrlib_sos.c")     # Lua's own code, copied (#483)
def files(db):
    return {e["file"] for e in json.load(open(f"{root}/{db}/compile_commands.json")) if ours(e["file"])}
host = files("build-tests")
fw = files("build")
opt = files("build-tidy") - fw         # built only with the options on
if wanted:
    host, fw, opt = host & wanted, fw & wanted, opt & wanted
print(" ".join(sorted(host)))
print(" ".join(sorted(fw)))
print(" ".join(sorted(opt)))
EOF
)
read -ra host <<<"${lists[0]:-}"
read -ra fw <<<"${lists[1]:-}"
read -ra opt <<<"${lists[2]:-}"
if [[ $# -gt 0 && ${#host[@]} -eq 0 && ${#fw[@]} -eq 0 && ${#opt[@]} -eq 0 ]]; then
    echo "tidy: none of those files is one of SOS's sources in a compile database" >&2
    exit 2
fi

out=$(mktemp) err=$(mktemp)
trap 'rm -f "$out" "$err"' EXIT
filter="^$root/(src|tools/host)/"
jobs=$(nproc 2>/dev/null || echo 4)
common=(--quiet "--header-filter=$filter" --extra-arg=-Wno-unknown-warning-option)

# A batch of clang-tidy runs: xargs exits 0, or 123 when a run exited 1-125 (clang-tidy says 1
# for a file with compiler errors, which are findings on stdout; and for a crash, which isn't).
# Anything else (a run killed, clang-tidy not runnable) fails the whole check.
batch() {      # batch <database> [extra args...] < NUL-separated files
    local db=$1 status=0
    shift
    xargs -0 -P "$jobs" -n 4 clang-tidy -p "$db" "${common[@]}" "$@" >>"$out" 2>>"$err" ||
        status=$?
    if [[ $status -ne 0 && $status -ne 123 ]]; then
        echo "tidy: clang-tidy failed (xargs status $status):" >&2
        tail -n 30 "$err" >&2
        exit 2
    fi
    ((status == 0)) || batch_errors=1
}
batch_errors=0

if [[ ${#host[@]} -gt 0 ]]; then
    batch build-tests < <(printf '%s\0' "${host[@]}")
fi
if [[ ${#fw[@]} -gt 0 || ${#opt[@]} -gt 0 ]]; then
    # The firmware is compiled by arm-none-eabi-gcc: give clang the target and newlib's headers
    # (the toolchain's sysroot). Not GCC's own include directory: its stdatomic.h and the like
    # are written for GCC's builtins, and clang rejects them (the Pico SDK's stdatomic.h
    # include_next's into it: heaptag.c's atomics); clang's own built-in headers stand in.
    sys_inc=$(arm-none-eabi-gcc -print-sysroot 2>/dev/null)/include
    if [[ ! -d $sys_inc ]]; then
        libgcc=$(arm-none-eabi-gcc -print-libgcc-file-name)
        sys_inc=$(dirname "$libgcc")/../../../../arm-none-eabi/include
    fi
    arm=(--extra-arg=--target=arm-none-eabi --extra-arg=-mcpu=cortex-m33
         "--extra-arg=-isystem$sys_inc")
    [[ ${#fw[@]} -eq 0 ]] || batch build "${arm[@]}" < <(printf '%s\0' "${fw[@]}")
    [[ ${#opt[@]} -eq 0 ]] || batch build-tidy "${arm[@]}" < <(printf '%s\0' "${opt[@]}")
fi

# One report per finding (a header's finding comes once per file that includes it), in SOS's
# files only: the analyzer reports a path that ends in a library header there.
findings=$(grep -E "^$root/.*: (warning|error): " "$out" | sort -u || true)
echo "tidy: $((${#host[@]} + ${#fw[@]} + ${#opt[@]})) files (${#host[@]} host, ${#fw[@]} firmware, ${#opt[@]} option-gated)"
# A run that failed without a finding on stdout crashed or couldn't start: not "no findings".
if [[ $batch_errors -ne 0 && -z $(grep -E "^$root/.*: error: " "$out" || true) ]]; then
    echo "tidy: clang-tidy failed without reporting a finding:" >&2
    tail -n 30 "$err" >&2
    exit 2
fi
if [[ -n $findings ]]; then
    sed "s|^$root/||" <<<"$findings"
    echo "tidy: $(wc -l <<<"$findings") findings"
    exit 1
fi
echo "tidy: no findings"
