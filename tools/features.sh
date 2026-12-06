#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# Builds the firmware once per feature combination worth checking (docs/design/build-features.md
# §8), each in its own directory under build-features/, and prints each image's size. Every one
# must build and link without a warning: a call left outside its #if fails here, on the plain
# Pico 2 too, even with no such board at hand.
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
# refused, so the lock's writes never land elsewhere (#549). A second run exits 3
# with that, unless --wait. A combination that builds without a warning has its build directory
# deleted (about 60 MB to 400 MB each; ccache makes the next build quick), and its log kept;
# SOS_FEATURES_KEEP=1 keeps them all.
#
# Each configure starts from the debug preset, or the one a combination names with --preset
# (release, minsize and the *-release ones: the optimised builds, whose warnings and -DNDEBUG differ), and clears the cached SOS_FEATURE_* choices, so a
# combination gets what its flags and the defaults say, not what an earlier run left. Extra
# CMake arguments for every build (dependency paths without a local.cmake, say) come from
# $SOS_CMAKE_ARGS. Exits 1 if any combination fails or warns.

set -euo pipefail
cd "$(dirname "$0")/.."
root=$PWD                       # the checkout's top, whatever the caller's directory was

# name : CMake flags (features left unset follow their defaults: off when a need is off;
# "--preset <name>" in place of the debug preset)
combos=(
    "full:"
    "offline:-DSOS_FEATURE_NET=OFF"
    "pico2:-DPICO_BOARD=pico2"
    "no-ssh:-DSOS_FEATURE_SSH=OFF"
    "no-lua:-DSOS_FEATURE_LUA=OFF"
    "no-http:-DSOS_FEATURE_HTTP=OFF"
    "no-nts:-DSOS_FEATURE_NTS=OFF"
    "no-tls:-DSOS_FEATURE_TLS=OFF"
    "net-only:-DSOS_FEATURE_TLS=OFF -DSOS_FEATURE_SSH=OFF"
    "no-chat:-DSOS_FEATURE_CHAT=OFF"
    "no-pager:-DSOS_FEATURE_PAGER=OFF"
    "no-editor:-DSOS_FEATURE_EDITOR=OFF"
    "no-man:-DSOS_FEATURE_MAN=OFF"
    "no-fsck:-DSOS_FEATURE_FSCK=OFF"
    "no-archive:-DSOS_FEATURE_ARCHIVE=OFF"
    "no-mail:-DSOS_FEATURE_MAIL=OFF"
    "headless:-DSOS_FEATURE_LUA=OFF -DSOS_FEATURE_EDITOR=OFF -DSOS_FEATURE_MAN=OFF -DSOS_FEATURE_CHAT=OFF -DSOS_FEATURE_ARCHIVE=OFF -DSOS_FEATURE_MAIL=OFF"
    "minimal:-DSOS_FEATURE_NET=OFF -DSOS_FEATURE_LUA=OFF -DSOS_FEATURE_CHAT=OFF -DSOS_FEATURE_PAGER=OFF -DSOS_FEATURE_FSCK=OFF -DSOS_FEATURE_ARCHIVE=OFF"
    "pico2-minimal:-DPICO_BOARD=pico2 -DSOS_FEATURE_NET=OFF -DSOS_FEATURE_LUA=OFF -DSOS_FEATURE_CHAT=OFF -DSOS_FEATURE_PAGER=OFF -DSOS_FEATURE_FSCK=OFF -DSOS_FEATURE_ARCHIVE=OFF"
    "full-test:-DSOS_TEST_COMMANDS=ON"
    "offline-test:-DSOS_FEATURE_NET=OFF -DSOS_TEST_COMMANDS=ON"
    "minimal-test:-DSOS_FEATURE_NET=OFF -DSOS_FEATURE_LUA=OFF -DSOS_FEATURE_CHAT=OFF -DSOS_FEATURE_PAGER=OFF -DSOS_FEATURE_FSCK=OFF -DSOS_FEATURE_ARCHIVE=OFF -DSOS_TEST_COMMANDS=ON"
    "release:--preset release"
    "minsize:--preset minsize"
    # The other release images as tools/release/build.sh makes them (Release, with the features
    # their CMakePresets.json preset sets): offline and pico2, which release.yml publishes, and
    # headless, which people build for themselves (no Wi-Fi image is published, THIRD_PARTY.md).
    # So a warning only -O2 shows fails the PR that causes it, not the release (#662). "--features-of <preset>" stands for that preset's
    # SOS_FEATURE_* and PICO_BOARD values, read from CMakePresets.json at each run (the -U below
    # would drop them if the preset itself were used), so they can't drift from the preset.
    "offline-release:--preset release --features-of offline"
    "pico2-release:--preset release --features-of pico2"
    "headless-release:--preset release --features-of headless"
    # The Pimoroni Pico Plus 2 W (docs/design/board-plus2w.md §8.2): its presets, Debug and the
    # Release image its board passes run.
    "plus2w:--features-of plus2w"
    "plus2w-release:--preset release --features-of plus2w"
    # The directory tables (#1008), off by default until the soak passes: Debug (the self-check
    # in), with the test commands (sd dirtable), and Release (the fast path, no self-check).
    "dirtable:-DSOS_FEATURE_DIRTABLE=ON"
    "dirtable-test:-DSOS_FEATURE_DIRTABLE=ON -DSOS_TEST_COMMANDS=ON"
    "dirtable-release:--preset release -DSOS_FEATURE_DIRTABLE=ON"
    "burn:-DSOS_BURN_IMAGE=ON"      # built only, never flashed from here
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
    lockdir=/tmp/sos-features-$(id -u)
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
# A CMakePresets.json preset's SOS_FEATURE_* and PICO_BOARD cache values as -D flags, its
# inherited presets' first (#662). Fails if there's no such preset.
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
                if k.startswith("SOS_FEATURE_") or k == "PICO_BOARD"})
    return out
print(" ".join(f"-D{k}={v['value'] if isinstance(v, dict) else v}"
               for k, v in values(sys.argv[1]).items()))
PY
}

failed=0
tools/build-dir.sh build-features

# The cache check (decision 2): a directory configured with NET off, then on again, gets back
# the features nobody turned off; a feature asked for explicitly makes NET off an error. Only
# configures. Runs with every full run, or alone as `tools/features.sh cache`.
cache_check() {
    local dir=build-features/cache log=build-features/cache.log
    rm -rf "$dir"
    mkdir -p build-features
    # shellcheck disable=SC2086
    if ! cmake --preset debug -B "$dir" ${SOS_CMAKE_ARGS:-} -DSOS_FEATURE_NET=OFF >"$log" 2>&1 ||
            ! cmake --preset debug -B "$dir" ${SOS_CMAKE_ARGS:-} -DSOS_FEATURE_NET=ON >>"$log" 2>&1; then
        printf '%-14s configure failed: %s\n' cache "$log"
        return 1
    fi
    if [[ $(grep 'SOS features' "$log" | tail -1) != "-- SOS features: NET TLS HTTP NTS SSH"* ]]; then
        printf '%-14s NET back on did not bring TLS, HTTP, NTS and SSH back: %s\n' cache "$log"
        return 1
    fi
    rm -rf "$dir"
    # shellcheck disable=SC2086
    if cmake --preset debug -B "$dir" ${SOS_CMAKE_ARGS:-} -DSOS_FEATURE_SSH=ON \
            -DSOS_FEATURE_NET=OFF >>"$log" 2>&1; then
        printf '%-14s SSH=ON with NET=OFF configured instead of failing: %s\n' cache "$log"
        return 1
    fi
    if ! grep -q 'SOS_FEATURE_SSH needs SOS_FEATURE_NET' "$log"; then
        printf '%-14s SSH=ON with NET=OFF failed, but not on the dependency: %s\n' cache "$log"
        return 1
    fi
    rm -rf "$dir"
    # A board cmake/board.cmake doesn't list (one the SDK knows) is refused at configure time.
    # shellcheck disable=SC2086
    if cmake --preset debug -B "$dir" ${SOS_CMAKE_ARGS:-} \
            -DPICO_BOARD=pimoroni_pico_plus2_rp2350 >>"$log" 2>&1; then
        printf '%-14s PICO_BOARD=pimoroni_pico_plus2_rp2350 configured instead of failing: %s\n' \
            cache "$log"
        return 1
    fi
    if ! grep -q "SOS doesn't support this board" "$log"; then
        printf '%-14s an unknown PICO_BOARD failed, but not at the board table: %s\n' cache "$log"
        return 1
    fi
    rm -rf "$dir"
    printf '%-14s ok: NET off then on brings SSH back; SSH=ON with NET=OFF and an unknown board are refused\n' cache
}

if ((${#want[@]} == 0)) || [[ " ${want[*]} " == *" cache "* ]]; then
    cache_check || failed=1
fi

printf '%-14s %10s %8s  %s\n' combination text bss features
for entry in "${combos[@]}"; do
    name=${entry%%:*}
    flags=${entry#*:}
    if ((${#want[@]})) && [[ " ${want[*]} " != *" $name "* ]]; then
        continue
    fi
    dir=build-features/$name
    log=$dir.log
    mkdir -p build-features
    preset=debug
    if [[ $flags =~ ^--preset[[:space:]]+([A-Za-z0-9_-]+)[[:space:]]*(.*)$ ]]; then
        preset=${BASH_REMATCH[1]} flags=${BASH_REMATCH[2]}
    fi
    if [[ $flags =~ ^--features-of[[:space:]]+([A-Za-z0-9_-]+)[[:space:]]*(.*)$ ]]; then
        if ! of=$(preset_features "${BASH_REMATCH[1]}"); then
            printf '%-14s no preset %s in CMakePresets.json\n' "$name" "${BASH_REMATCH[1]}"
            failed=1
            continue
        fi
        flags="$of ${BASH_REMATCH[2]}"
    fi
    # shellcheck disable=SC2086  # flags and SOS_CMAKE_ARGS are word lists
    if ! cmake --preset "$preset" -B "$dir" -U 'SOS_FEATURE_*' -U PICO_BOARD ${SOS_CMAKE_ARGS:-} \
            $flags >"$log" 2>&1; then
        printf '%-14s configure failed: %s\n' "$name" "$log"
        failed=1
        continue
    fi
    features=$(sed -n 's/^-- SOS features: //p' "$log" | tail -1)
    if ! cmake --build "$dir" --target sos >>"$log" 2>&1; then
        printf '%-14s build failed: %s\n' "$name" "$log"
        failed=1
        continue
    fi
    warnings=$(grep -c 'warning:' "$log" || true)
    read -r text _ bss _ < <(arm-none-eabi-size "$dir/sos.elf" | tail -1)
    printf '%-14s %10s %8s  %s\n' "$name" "$text" "$bss" "$features"
    if ((warnings)); then
        printf '%-14s %d warnings: %s\n' "" "$warnings" "$log"
        failed=1
    elif [[ ${SOS_FEATURES_KEEP:-} != 1 ]]; then
        rm -rf "$dir"
    fi
done
: >"$lock"
exit "$failed"
