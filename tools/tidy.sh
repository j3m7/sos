#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# clang-tidy (checks in .clang-tidy) on SOS's own C sources: src/ and tools/host/, not the
# third-party code (Lua, wolfSSL, wolfSSH, the SD driver, the copied pico-sshd).
#
#   tools/tidy.sh [file...]      all of SOS's sources, or only the files named
#   tools/tidy.sh --shard I/N [file...]
#                                the Ith of N parts (1..N) of that work: CI's matrix runs N of
#                                these side by side (#1068)
#   tools/tidy.sh --list [--shard I/N] [file...]
#                                the work, one "<database> <file>" line each, without checking
#   tools/tidy.sh --list-reads [--shard I/N] [file...]
#                                the host tests' files of that work, "<file> <times read>" each
#   tools/tidy.sh --including <header> [--including <header>...] [file...]
#                                also (or only, with no file named) the sources that include one
#                                of those headers, directly or not, in each database: what
#                                clang-scan-deps finds with that database's own commands, so
#                                conditional includes and generated headers count as clang-tidy
#                                sees them. If the scan fails, every source is checked, and the
#                                log says why ("scan failed: full check").
#
# clang-tidy reads a file once for every entry in its database, and in build-tests/ each program
# that builds a file adds one. tools/tidy-reads.py leaves out the entries that would read the same
# text again; if it fails, every entry is read, and the log says so ("every entry is read").
# SOS_TIDY_ALL_READS=1 reads every entry anyway.
#
# SOS_TIDY_JOBS: how many clang-tidy runs at once (default: one per core); pr-ready.sh gives
# half the cores, as the host tests run beside it.
#
# The work is a list of (database, file) pairs, a firmware source the host tests also build
# being read in both: sorted (build-tests, build, build-tidy; then the path), and pair k goes
# to part (k mod N) + 1. Every pair lands in exactly one part (tools/tidy-shard-check.sh).
#
# Three compile databases (#548): the host tests' (build-tests/), for the sources the tests
# build; the firmware's (build/, the debug preset), read for the Cortex-M33 with the ARM
# toolchain's headers, for every firmware source, those the host tests also build included (they
# have firmware-only #if branches and 32-bit integers the host build doesn't see); and
# build-tidy/, the debug preset with mail, the burn image, Lua, the test commands, the sampler and the TLS profile on,
# for the sources only those options build. Each is configured here if it doesn't exist yet, and
# configured again if a CMakeLists.txt or cmake/ file changed since (#1025: a worktree older than
# a new configure-time header, sos_bundle_hashes.h, failed tidy with "file not found"); the
# firmware ones also need one build for their generated files.
#
# Exits 1 if there are findings, 2 if clang-tidy couldn't do its job (not installed, crashed, a
# toolchain missing): its errors are shown, and "no findings" is never said then.

set -euo pipefail
cd "$(dirname "$0")/.."
jobs=${SOS_TIDY_JOBS:-$(nproc 2>/dev/null || echo 4)}
[[ $jobs =~ ^[1-9][0-9]*$ ]] || { echo "tidy: SOS_TIDY_JOBS=$jobs isn't a count" >&2; exit 2; }
root=$PWD

shard=1 shards=1 list=false list_reads=false
including=()
while [[ $# -gt 0 ]]; do
    case $1 in
        --shard)
            if [[ ${2:-} =~ ^([0-9]+)/([0-9]+)$ ]] && ((BASH_REMATCH[1] >= 1 &&
                    BASH_REMATCH[1] <= BASH_REMATCH[2])); then
                shard=${BASH_REMATCH[1]} shards=${BASH_REMATCH[2]}
                shift 2
            else
                echo "usage: $0 [--list] [--shard I/N (1 <= I <= N)] [file...]" >&2
                exit 2
            fi ;;
        --list)
            list=true
            shift ;;
        --list-reads)
            list_reads=true
            shift ;;
        --including)
            [[ -n ${2:-} ]] || { echo "usage: $0 ... --including <header> ..." >&2; exit 2; }
            including+=("$(realpath -m "$2")")
            shift 2 ;;
        *)
            break ;;
    esac
done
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
# MicroPython's generated headers (cmake/micropython.cmake), which src/python includes.
cmake --build build-tests --target micropython_headers >/dev/null ||
    { echo "tidy: MicroPython's headers couldn't be made" >&2; exit 2; }
if [[ -f build/compile_commands.json ]]; then
    reconfigure build
else
    cmake --preset debug >/dev/null
fi
[[ -f build/generated/sos_version.c ]] || cmake --build build >/dev/null
# The option-gated sources (CMakeLists.txt: SOS_BURN_IMAGE, SOS_PERMANENT_COMMANDS,
# SOS_TEST_COMMANDS, SOS_TLS_PROFILE, SOS_FEATURE_LUA), all in one directory, which nobody flashes.
if [[ -f build-tidy/compile_commands.json ]]; then
    reconfigure build-tidy
    # One configured before these options were there.
    grep -q '^SOS_SAMPLER:BOOL=ON' build-tidy/CMakeCache.txt || cmake -DSOS_SAMPLER=ON build-tidy >/dev/null
    grep -q '^SOS_FEATURE_LUA:BOOL=ON' build-tidy/CMakeCache.txt || cmake -DSOS_FEATURE_LUA=ON build-tidy >/dev/null
else
    cmake --preset debug -B build-tidy -DSOS_ALL_SOURCES=ON -DSOS_BURN_IMAGE=ON \
        -DSOS_PERMANENT_COMMANDS=ON -DSOS_TEST_COMMANDS=ON -DSOS_SAMPLER=ON -DSOS_FEATURE_LUA=ON \
        -DSOS_TLS_PROFILE=ON -DSOS_SIGN_KEY=none >/dev/null 2>&1
fi
[[ -f build-tidy/generated/sos_version.c ]] || cmake --build build-tidy >/dev/null

# newlib's headers for clang reading the firmware's sources (see the firmware batch below).
arm_sys_inc() {
    local sys_inc libgcc
    sys_inc=$(arm-none-eabi-gcc -print-sysroot 2>/dev/null)/include
    if [[ ! -d $sys_inc ]]; then
        libgcc=$(arm-none-eabi-gcc -print-libgcc-file-name)
        sys_inc=$(dirname "$libgcc")/../../../../arm-none-eabi/include
    fi
    echo "$sys_inc"
}

# Which database each source is read from: the host's when the tests build it.
# The scan's firmware commands get the target and headers clang-tidy's do (below).
arm_scan=()
if command -v arm-none-eabi-gcc >/dev/null; then
    arm_scan=("--target=arm-none-eabi" "-mcpu=cortex-m33" "-isystem$(arm_sys_inc)")
fi
inc_list=$(printf '%s\n' "${including[@]}")
mapfile -t lists < <(INCLUDING="$inc_list" ARM_SCAN="${arm_scan[*]}" \
    python3 - "$root" "$shard" "$shards" "$@" <<'EOF'
import json, os, subprocess, sys, tempfile
root, shard, shards = sys.argv[1], int(sys.argv[2]), int(sys.argv[3])
wanted = {os.path.abspath(f) for f in sys.argv[4:]}
including = {h for h in os.environ["INCLUDING"].split("\n") if h}
def ours(f):
    rel = os.path.relpath(f, root)
    return (rel.startswith(("src/", "tools/host/", "apps/irc/", "apps/mail/proto/")) and rel.endswith(".c")
            and "pico-sshd" not in rel and rel != "src/ssh/sftp_wolf.c"
            and rel != "src/lua/lstrlib_sos.c")     # Lua's own code, copied (#483)
def files(db):
    return {e["file"] for e in json.load(open(f"{root}/{db}/compile_commands.json")) if ours(e["file"])}
host = files("build-tests")
fw = files("build")
opt = files("build-tidy") - fw         # built only with the options on

def users(db, srcs, extra):
    """The sources of srcs that include a header of `including` in database db; None if the
    scan failed (it says why on stderr)."""
    extra = extra + ["-D__clang_analyzer__"]     # clang-tidy defines it: an include may hang on it
    entries = [e for e in json.load(open(f"{root}/{db}/compile_commands.json")) if e["file"] in srcs]
    for e in entries:
        if "arguments" in e:
            e["arguments"] = e["arguments"] + extra
        else:
            e["command"] = e["command"] + "".join(" " + a for a in extra)
    with tempfile.TemporaryDirectory() as tmp:
        with open(f"{tmp}/compile_commands.json", "w") as f:
            json.dump(entries, f)
        try:
            r = subprocess.run(["clang-scan-deps", "-compilation-database", f"{tmp}/compile_commands.json",
                                "-format", "make", "-j", str(os.cpu_count() or 4)],
                               capture_output=True, text=True)
        except OSError as e:
            print(f"tidy: clang-scan-deps didn't run ({e})", file=sys.stderr)
            return None
    if r.returncode:
        print(f"tidy: clang-scan-deps failed on {db}:\n{r.stderr[-2000:]}", file=sys.stderr)
        return None
    found, seen = set(), set()
    for rule in r.stdout.replace("\\\n", " ").splitlines():
        if ":" not in rule:
            continue
        deps = [os.path.realpath(d) for d in rule.split(":", 1)[1].split()]
        if not deps:
            continue
        src = deps[0]
        seen.add(src)
        hit = including.intersection(deps[1:])
        if hit:
            found.add(src)
            used.update(hit)
    missing = {os.path.realpath(s) for s in srcs} - seen
    if missing:
        print(f"tidy: clang-scan-deps gave no dependencies for {len(missing)} source(s) in {db}, "
              f"e.g. {os.path.relpath(min(missing), root)}", file=sys.stderr)
        return None
    real = {os.path.realpath(s): s for s in srcs}
    return {real[f] for f in found}

used = set()      # the headers of `including` some source includes
if including:
    arm = os.environ["ARM_SCAN"].split()
    got = [users("build-tests", host, []), users("build", fw, arm), users("build-tidy", opt, arm)]
    if None in got:
        print("tidy: scan failed: full check", file=sys.stderr)
    else:
        for h in sorted(including - used):
            print(f"tidy: no source includes {os.path.relpath(h, root)}: nothing to check for it",
                  file=sys.stderr)
        host, fw, opt = (got[0] | (host & wanted), got[1] | (fw & wanted), got[2] | (opt & wanted))
elif wanted:
    host, fw, opt = host & wanted, fw & wanted, opt & wanted
# The pairs in their one order, then this part's: every Nth from the Ith.
pairs = [(db, f) for db, fs in ((0, host), (1, fw), (2, opt)) for f in sorted(fs)]
mine = [p for k, p in enumerate(pairs) if k % shards == shard - 1]
for db in range(3):
    print(" ".join(f for d, f in mine if d == db))
print(len(pairs))
EOF
)
read -ra host <<<"${lists[0]:-}"
read -ra fw <<<"${lists[1]:-}"
read -ra opt <<<"${lists[2]:-}"
total=${lists[3]:-0}
if [[ $# -gt 0 && ${#including[@]} -eq 0 && $total -eq 0 ]]; then
    echo "tidy: none of those files is one of SOS's sources in a compile database" >&2
    exit 2
fi
part=''
((shards == 1)) || part=" (part $shard of $shards, of $total)"
if $list; then
    for f in "${host[@]}"; do echo "build-tests ${f#"$root"/}"; done
    for f in "${fw[@]}"; do echo "build ${f#"$root"/}"; done
    for f in "${opt[@]}"; do echo "build-tidy ${f#"$root"/}"; done
    exit 0
fi
out=$(mktemp) err=$(mktemp) reads=$(mktemp -d)
trap 'rm -rf "$out" "$err" "$reads"' EXIT

# The database the host's files are read from: build-tests/ less its repeats, or itself.
host_db=build-tests
if [[ ${#host[@]} -gt 0 && ${SOS_TIDY_ALL_READS:-0} != 1 ]]; then
    if counts=$(printf '%s\n' "${host[@]}" |
            tools/tidy-reads.py build-tests/compile_commands.json "$reads" 2>"$err"); then
        host_db=$reads
        read -r all_reads kept doubt <<<"$counts"
        echo "tidy: the host tests' files: $kept reads of $all_reads entries ($doubt kept in doubt)" >&2
    else
        tail -n 5 "$err" >&2
        echo "tidy: repeats not found: every entry is read" >&2
    fi
fi
if $list_reads; then
    if [[ $host_db == build-tests ]]; then
        for f in "${host[@]}"; do echo "${f#"$root"/} all"; done
    else
        sed "s|^$root/||" "$reads/counts"
    fi
    exit 0
fi
if [[ ${#host[@]} -eq 0 && ${#fw[@]} -eq 0 && ${#opt[@]} -eq 0 ]]; then
    echo "tidy: nothing in this part$part: no findings"
    exit 0
fi

# The host tests' include path spells our headers tests/../src/...
filter="^$root/(tests/\.\./)?(src|tools/host|apps/irc|apps/mail/proto)/"
common=(--quiet "--header-filter=$filter" --extra-arg=-Wno-unknown-warning-option)

# A batch of clang-tidy runs: xargs exits 0, or 123 when a run exited 1-125 (clang-tidy says 1
# for a file with compiler errors, which are findings on stdout; and for a crash, which isn't).
# Anything else (a run killed, clang-tidy not runnable) fails the whole check.
# One file a run: a file can take minutes (src/fs/fs.c, when every entry is read), and several
# such files in one run wait for each other on one core.
batch() {      # batch <database> [extra args...] < NUL-separated files
    local db=$1 status=0
    shift
    xargs -0 -P "$jobs" -n 1 clang-tidy -p "$db" "${common[@]}" "$@" >>"$out" 2>>"$err" ||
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
    batch "$host_db" < <(printf '%s\0' "${host[@]}")
fi
if [[ ${#fw[@]} -gt 0 || ${#opt[@]} -gt 0 ]]; then
    # The firmware is compiled by arm-none-eabi-gcc: give clang the target and newlib's headers
    # (the toolchain's sysroot). Not GCC's own include directory: its stdatomic.h and the like
    # are written for GCC's builtins, and clang rejects them (the Pico SDK's stdatomic.h
    # include_next's into it: heaptag.c's atomics); clang's own built-in headers stand in.
    arm=(--extra-arg=--target=arm-none-eabi --extra-arg=-mcpu=cortex-m33
         "--extra-arg=-isystem$(arm_sys_inc)")
    [[ ${#fw[@]} -eq 0 ]] || batch build "${arm[@]}" < <(printf '%s\0' "${fw[@]}")
    [[ ${#opt[@]} -eq 0 ]] || batch build-tidy "${arm[@]}" < <(printf '%s\0' "${opt[@]}")
fi

# One report per finding (a header's finding comes once per file that includes it), in SOS's
# files only: the analyzer reports a path that ends in a library header there.
findings=$(grep -E "^$root/.*: (warning|error): " "$out" | sed 's|/tests/\.\./|/|' | sort -u || true)
echo "tidy: $((${#host[@]} + ${#fw[@]} + ${#opt[@]})) files (${#host[@]} host, ${#fw[@]} firmware, ${#opt[@]} option-gated)$part"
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
