#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# Builds the firmware once per feature combination worth checking (docs/design/build-features.md
# §8), each in its own directory under build-features/, and prints each image's size. Every one
# must build and link without a warning: a call left outside its #if fails here, on each board
# too, even with no such board at hand.
#
#   tools/features.sh              all the combinations (`just features`)
#   tools/features.sh <name>...    only those (names as listed below, or `cache`)
#   tools/features.sh --shard I/N  every Nth combination from the Ith (1..N), and the cache
#                                  check with I = 1: CI's matrix runs N of these side by side
#   tools/features.sh --wait ...   wait for another run to finish instead of exiting
#
# A name that isn't a combination (nor `cache`) is an error (exit 2), before anything is built:
# a list that drifted from the one here fails loudly instead of building nothing (#549).
#
# One run at a time on the machine, from any checkout: the script holds a lock (flock) on
# $XDG_RUNTIME_DIR/sos-features.lock (without XDG_RUNTIME_DIR: /tmp/sos-features-<uid>/, made
# mode 700 and checked to be the user's), which also says who holds it; a symlink there is
# refused, so the lock's writes never land elsewhere (#549). SOS_FEATURES_TMP stands for /tmp
# there, for tools/test/features-names-test.sh only. A second run exits 3
# with that, unless --wait. A combination that builds without a warning has its build directory
# deleted (about 60 MB to 400 MB each; ccache makes the next build quick), and its log kept;
# SOS_FEATURES_KEEP=1 keeps them all.
#
# Each configure starts from the debug preset, or the one a combination names with --preset
# (release, minsize and the *-release ones: the optimised builds, whose warnings and -DNDEBUG
# differ), and clears the cached SOS_FEATURE_*, PICO_BOARD and SOS_CARRIER choices, so a
# combination gets what its flags and the defaults say, not what an earlier run left. Extra
# CMake arguments for every build (dependency paths without a local.cmake, say) come from
# $SOS_CMAKE_ARGS. Exits 1 if any combination fails or warns.

set -euo pipefail
cd "$(dirname "$0")/.."
root=$PWD                       # the checkout's top, whatever the caller's directory was

# name : CMake flags (options left unset follow their defaults; "--preset <name>" in place of
# the debug preset)
combos=(
    "full:"
    "no-httpd:-DSOS_FEATURE_HTTPD=OFF"
    "no-wireguard:-DSOS_FEATURE_WIREGUARD=OFF"
    "ap:-DSOS_FEATURE_AP=ON"
    "forward:-DSOS_FEATURE_AP=ON -DSOS_FEATURE_FORWARD=ON"
    "full-test:-DSOS_FEATURE_LUA=ON -DSOS_TEST_COMMANDS=ON"
    "release:--preset release"
    # Lua is off by default, on both boards. These keep the Pico 2 W's build of it compiling: `full-test` above in
    # Debug with the test commands, this as Release, and `pico2w-none-lua` below without a card.
    "lua-release:--preset release -DSOS_FEATURE_LUA=ON"
    # The release presets have the access point, forwarding and the permanent commands; the Debug images above have none.
    # Without them as Release, which is also what our shared boards run as far as the permanent commands go:
    "release-plain:--preset release -DSOS_FEATURE_AP=OFF -DSOS_FEATURE_FORWARD=OFF -DSOS_PERMANENT_COMMANDS=OFF"
    "minsize:--preset minsize"
    "minsize-test:--preset minsize -DSOS_TEST_COMMANDS=ON"  # the test commands optimised, without the stack trace's flags
    # "--features-of <preset>" stands for that preset's SOS_FEATURE_*, PICO_BOARD and SOS_CARRIER
    # values, read
    # from CMakePresets.json at each run (the -U below would drop them if the preset itself were
    # used), so they can't drift from the preset.
    # The Pimoroni Pico Plus 2 W (docs/design/board-plus2w.md §8.2): its presets, Debug and the
    # Release image its board passes run.
    "plus2w:--features-of plus2w"
    "plus2w-release:--preset release --features-of plus2w"
    "plus2w-release-plain:--preset release --features-of plus2w -DSOS_FEATURE_AP=OFF -DSOS_FEATURE_FORWARD=OFF -DSOS_PERMANENT_COMMANDS=OFF"
    # Native programs are on there by default: off as Release, off with the test commands (whose
    # `core1 box` then brings the box's files itself), off with Lua and Python on.
    "plus2w-no-native-release:--preset release --features-of plus2w -DSOS_FEATURE_NATIVE=OFF"
    "plus2w-no-native-test:--features-of plus2w -DSOS_FEATURE_NATIVE=OFF -DSOS_TEST_COMMANDS=ON"
    "plus2w-python-no-native:--features-of plus2w -DSOS_FEATURE_LUA=ON -DSOS_FEATURE_PYTHON=ON -DSOS_FEATURE_NATIVE=OFF"
    "plus2w-no-libs-test:--features-of plus2w -DSOS_SHARED_LIBS=OFF -DSOS_TEST_COMMANDS=ON"     # without shared libraries (shared-code.md §11)
    "plus2w-no-code-in-flash-test:--features-of plus2w -DSOS_CODE_IN_FLASH=OFF -DSOS_TEST_COMMANDS=ON"     # programs run from PSRAM alone (program-file.md §8)
    # Without the commands that are programs too (docs/building.md), as somebody who tries those builds it:
    "plus2w-programs-only-release:--preset release --features-of plus2w -DSOS_FEATURE_PROGRAMS_ONLY=ON"
    # Lua and Python are off by default, until each is a program of its own. These keep what the firmware has of
    # them building on the Plus 2 W: Lua alone, and both, as the image that somebody makes with them and with the test
    # commands.
    "plus2w-lua-release:--preset release --features-of plus2w -DSOS_FEATURE_LUA=ON"
    "plus2w-python-release:--preset release --features-of plus2w -DSOS_FEATURE_LUA=ON -DSOS_FEATURE_PYTHON=ON"
    "plus2w-python-test:--features-of plus2w -DSOS_FEATURE_LUA=ON -DSOS_FEATURE_PYTHON=ON -DSOS_TEST_COMMANDS=ON"
    # The Pico 2 W with update slots (SOS_OTA, docs/design/ota.md §3.1) isn't built for now: too little room in them
    # (#2058 has what it needs to come back). The Plus 2 W's builds have the slots.
    # What changes a board for good (docs/security/keys-on-the-board.md): built only, never flashed from here.
    "permanent:-DSOS_PERMANENT_COMMANDS=ON"
    # With the test commands too (what only both bring, `crash keymode` for one) where there is room: the image for
    # the board tests of #1814 has both in an update slot, and nothing here checks that it still fits.
    "permanent-test:-DSOS_PERMANENT_COMMANDS=ON -DSOS_TEST_COMMANDS=ON"
    "permanent-plus2w-no-code-in-flash:--features-of plus2w -DSOS_PERMANENT_COMMANDS=ON -DSOS_CODE_IN_FLASH=OFF"
    "permanent-none:--features-of pico2w-none -DSOS_PERMANENT_COMMANDS=ON"
    "burn:-DSOS_BURN_IMAGE=ON"      # built only, too
    # Each board with no carrier (docs/design/build-targets.md §3), Debug and Release: no card
    # code, HTTPD off. Then the joints of no card with Lua and with the test
    # commands.
    "pico2w-none:--features-of pico2w-none"
    "pico2w-none-release:--preset release --features-of pico2w-none"
    "plus2w-none:--features-of plus2w-none"
    "plus2w-none-release:--preset release --features-of plus2w-none"
    "pico2w-none-lua:--features-of pico2w-none -DSOS_FEATURE_LUA=ON"
    "pico2w-none-test:--features-of pico2w-none -DSOS_FEATURE_LUA=ON -DSOS_TEST_COMMANDS=ON"
    # `psram` (docs/design/psram.md §8, SOS_PSRAM_TEST) is in Plus 2 W test builds only: with the
    # card and Lua, and with neither (its M2 and core 1 guard compiled both ways).
    "plus2w-psram-test:--features-of plus2w -DSOS_FEATURE_LUA=ON -DSOS_TEST_COMMANDS=ON -DSOS_PSRAM_TEST=ON"
    "plus2w-none-psram-test:--features-of plus2w-none -DSOS_TEST_COMMANDS=ON -DSOS_PSRAM_TEST=ON"
    # `sample` (docs/design/code-placement.md §3, SOS_SAMPLER) is in test builds only, of both boards.
    "release-sampler:--preset release -DSOS_TEST_COMMANDS=ON -DSOS_SAMPLER=ON"
    "plus2w-release-sampler:--preset release --features-of plus2w -DSOS_TEST_COMMANDS=ON -DSOS_SAMPLER=ON"
    # The stack peak's call chains (SOS_STACK_TRACE, docs/development.md): every C file built with
    # -finstrument-functions, in the Release image it is used with.
    "release-stack-trace:--preset release -DSOS_TEST_COMMANDS=ON -DSOS_STACK_TRACE=ON"
    # The card is ext4 in every combination with one (docs/design/ext4.md §17, step 1). The
    # Plus 2 W's with the test commands: PSRAM's bounce and `mem limit`'s ext4 ones.
    "plus2w-test:--features-of plus2w -DSOS_TEST_COMMANDS=ON"
)

wait=false
if [[ ${1:-} == --wait ]]; then
    wait=true
    shift
fi

# Every name asked for is a combination (or the cache check).
for name in "$@"; do
    [[ $name == --shard || $name =~ ^[0-9]+/[0-9]+$ || $name == cache ]] && continue
    known=false
    for entry in "${combos[@]}"; do
        [[ ${entry%%:*} == "$name" ]] && known=true
    done
    if ! $known; then
        echo "features: unknown combination $name (tools/features.sh lists them)" >&2
        exit 2
    fi
done

if [[ -n ${XDG_RUNTIME_DIR:-} ]]; then
    lockdir=$XDG_RUNTIME_DIR
else
    lockdir=${SOS_FEATURES_TMP:-/tmp}/sos-features-$(id -u)
    [[ -e $lockdir ]] || mkdir -m 700 "$lockdir"
    if [[ -L $lockdir || ! -O $lockdir ]]; then
        echo "features: $lockdir isn't a directory of yours: remove it" >&2
        exit 2
    fi
fi
lock=$lockdir/sos-features.lock
if [[ -L $lock ]]; then
    echo "features: $lock is a symlink: remove it" >&2
    exit 2
fi
exec 9<>"$lock"
if ! flock -n 9; then
    if ! $wait; then
        echo "features: another run holds $lock:" >&2
        sed 's/^/  /' "$lock" >&2
        echo "features: run again when it's done, or with --wait" >&2
        exit 3
    fi
    echo "features: waiting for the run that holds $lock:" >&2
    sed 's/^/  /' "$lock" >&2
    flock 9
fi
printf 'pid %s, %s, started %s: %s\n' "$$" "$PWD" "$(date '+%F %T')" "${*:-all}" >"$lock"

want=("$@")
if [[ ${1:-} == --shard ]]; then
    if [[ $# -ne 2 || ! $2 =~ ^([0-9]+)/([0-9]+)$ ]] ||
            ((BASH_REMATCH[1] < 1 || BASH_REMATCH[1] > BASH_REMATCH[2])); then
        echo "usage: $0 --shard I/N (1 <= I <= N)" >&2
        exit 2
    fi
    shard=${BASH_REMATCH[1]} shards=${BASH_REMATCH[2]}
    want=()
    ((shard == 1)) && want+=(cache)
    for i in "${!combos[@]}"; do
        ((i % shards == shard - 1)) && want+=("${combos[i]%%:*}")
    done
    ((${#want[@]})) || { echo "shard $shard/$shards: nothing to build"; exit 0; }
fi
# A CMakePresets.json preset's SOS_FEATURE_*, PICO_BOARD and SOS_CARRIER cache values as -D
# flags, its inherited presets' first (#662). Fails if there's no such preset.
preset_features() {
    python3 - "$1" "$root/CMakePresets.json" <<'PY'
import json, sys
presets = {p["name"]: p for p in json.load(open(sys.argv[2]))["configurePresets"]}
def values(name, seen=()):
    if name not in presets or name in seen:
        sys.exit(1)
    p, out = presets[name], {}
    inherits = p.get("inherits", [])
    for parent in [inherits] if isinstance(inherits, str) else inherits:
        out.update(values(parent, seen + (name,)))
    out.update({k: v for k, v in p.get("cacheVariables", {}).items()
                if k.startswith("SOS_FEATURE_") or k in ("PICO_BOARD", "SOS_CARRIER", "SOS_OTA", "SOS_PERMANENT_COMMANDS")})
    return out
print(" ".join(f"-D{k}={v['value'] if isinstance(v, dict) else v}"
               for k, v in values(sys.argv[1]).items()))
PY
}

failed=0
tools/build-dir.sh build-features

# The refusal check: a board or carrier cmake/board.cmake doesn't list is refused at configure
# time, and so is HTTPD with no carrier (no card for their files). Only configures. Runs
# with every full run, or alone as `tools/features.sh cache`.
cache_check() {
    local dir=build-features/cache log=build-features/cache.log
    rm -rf "$dir"
    mkdir -p build-features
    : >"$log"
    # One the SDK knows.
    # shellcheck disable=SC2086
    if cmake --preset debug -B "$dir" ${SOS_CMAKE_ARGS:-} \
            -DPICO_BOARD=pimoroni_pico_plus2_rp2350 >>"$log" 2>&1; then
        printf '%-20s PICO_BOARD=pimoroni_pico_plus2_rp2350 configured instead of failing: %s\n' \
            cache "$log"
        return 1
    fi
    if ! grep -q "SOS doesn't support this board" "$log"; then
        printf '%-20s an unknown PICO_BOARD failed, but not at the board table: %s\n' cache "$log"
        return 1
    fi
    rm -rf "$dir"
    # shellcheck disable=SC2086
    if cmake --preset debug -B "$dir" ${SOS_CMAKE_ARGS:-} -DSOS_CARRIER=featherwing \
            >>"$log" 2>&1; then
        printf '%-20s SOS_CARRIER=featherwing configured instead of failing: %s\n' cache "$log"
        return 1
    fi
    if ! grep -q "SOS doesn't support this carrier" "$log"; then
        printf '%-20s an unknown SOS_CARRIER failed, but not at the carrier table: %s\n' \
            cache "$log"
        return 1
    fi
    rm -rf "$dir"
    # shellcheck disable=SC2086
    if cmake --preset debug -B "$dir" ${SOS_CMAKE_ARGS:-} -DSOS_CARRIER=none \
            -DSOS_FEATURE_HTTPD=ON >>"$log" 2>&1; then
        printf '%-20s SOS_FEATURE_HTTPD=ON with no carrier configured instead of failing: %s\n' \
            cache "$log"
        return 1
    fi
    if ! grep -q "SOS_FEATURE_HTTPD=ON needs a card" "$log"; then
        printf '%-20s HTTPD=ON with no carrier failed, but not at the check: %s\n' cache "$log"
        return 1
    fi
    rm -rf "$dir"
    printf '%-20s ok: unknown boards and carriers, and HTTPD with none, are refused\n' \
        cache
}

if ((${#want[@]} == 0)) || [[ " ${want[*]} " == *" cache "* ]]; then
    cache_check || failed=1
fi

# What asks each image whether `update install` would take it (tests/image_shape.c).
shape=build-features/image_shape
mkdir -p build-features
if ! "${CC:-cc}" -std=c11 -Isrc -o "$shape" tests/image_shape.c src/core/updimg.c src/core/bootkey.c; then
    echo "features: tests/image_shape.c doesn't build" >&2
    exit 1
fi

# And what signs it as the board would, and has picotool check that, and the other way round
# (tools/sign-cross.sh). An image without a card has no `sign`, but is signed all the same.
sign_host=build-tests/sign_host
if ! { tools/build-dir.sh build-tests && cmake -S tests -B build-tests -G Ninja &&
        cmake --build build-tests --target sign_host; } >build-features/sign_host.log 2>&1; then
    echo "features: tests/sign_host.c doesn't build: build-features/sign_host.log" >&2
    exit 1
fi

# How much of its update slot an image leaves (cmake/image-fits.cmake), and a warning, no failure, when it is little:
# the next change to the firmware may not fit.
slot_low_kb=8
slot_room() {
    local free
    free=$(sed -n 's/^image: .* of an update slot (\([0-9]*\) KB free)$/\1/p' "$2" | tail -1)
    [[ -n $free ]] || return 0
    printf '%-20s %s KB of its update slot free\n' "" "$free"
    if ((free < slot_low_kb)); then
        echo "${GITHUB_ACTIONS:+::warning::}features: $1 has only $free KB of its update slot left"
    fi
}

printf '%-20s %10s %8s  %s\n' combination text bss features
for entry in "${combos[@]}"; do
    name=${entry%%:*}
    flags=${entry#*:}
    if ((${#want[@]})) && [[ " ${want[*]} " != *" $name "* ]]; then
        continue
    fi
    dir=build-features/$name
    log=$dir.log
    mkdir -p build-features
    preset=debug own=''
    if [[ $flags =~ ^--preset[[:space:]]+([A-Za-z0-9_-]+)[[:space:]]*(.*)$ ]]; then
        preset=${BASH_REMATCH[1]} flags=${BASH_REMATCH[2]}
        # The -U below takes away what the preset sets itself (board, carrier, OTA, features), so that is given again.
        if ! own=$(preset_features "$preset"); then
            printf '%-20s no preset %s in CMakePresets.json\n' "$name" "$preset"
            failed=1
            continue
        fi
    fi
    if [[ $flags =~ ^--features-of[[:space:]]+([A-Za-z0-9_-]+)[[:space:]]*(.*)$ ]]; then
        if ! of=$(preset_features "${BASH_REMATCH[1]}"); then
            printf '%-20s no preset %s in CMakePresets.json\n' "$name" "${BASH_REMATCH[1]}"
            failed=1
            continue
        fi
        flags="$of ${BASH_REMATCH[2]}"
    fi
    flags="$own $flags"                 # the last -D of a name counts
    # shellcheck disable=SC2086  # flags and SOS_CMAKE_ARGS are word lists
    if ! cmake --preset "$preset" -B "$dir" -U 'SOS_FEATURE_*' -U PICO_BOARD -U SOS_CARRIER -U SOS_OTA -U SOS_PERMANENT_COMMANDS -U SOS_CODE_IN_FLASH ${SOS_CMAKE_ARGS:-} \
            $flags >"$log" 2>&1; then
        printf '%-20s configure failed: %s\n' "$name" "$log"
        failed=1
        continue
    fi
    features=$(sed -n 's/^-- SOS features: //p' "$log" | tail -1)
    if ! cmake --build "$dir" --target sos >>"$log" 2>&1; then
        printf '%-20s build failed: %s\n' "$name" "$log"
        grep -A4 'The image is too large' "$log" || true
        failed=1
        continue
    fi
    warnings=$(grep -c 'warning:' "$log" || true)
    read -r text _ bss _ < <(arm-none-eabi-size "$dir/sos.elf" | tail -1)
    printf '%-20s %10s %8s  %s\n' "$name" "$text" "$bss" "$features"
    slot_room "$name" "$log"
    if ! "$shape" "$dir/sos.bin" || ! tools/sign-cross.sh "$sign_host" "${PICOTOOL:-picotool}" "$dir"; then
        failed=1
    elif ((warnings)); then
        printf '%-20s %d warnings: %s\n' "" "$warnings" "$log"
        failed=1
    elif [[ ${SOS_FEATURES_KEEP:-} != 1 ]]; then
        rm -rf "$dir"
    fi
done
: >"$lock"
exit "$failed"
