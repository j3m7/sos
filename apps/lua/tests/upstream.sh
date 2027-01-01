#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# upstream.sh <compiler's directory> [<test>...]: Lua's own tests, testes/ of the commit in lib/lua, run by our `lua` in the emulator ($PYTHON has the
# `unicorn` package). By hand, two minutes on 16 processors: after a change of the compiler, the C library or Lua. Each file alone, as upstream says for other
# systems than its own ("user tests": _U, _soft, _port). Nothing in the files is changed, but for `files-rest`, below. What can't pass with the
# program as it is gets another setting, which the result names, or is expected to fail, with the reason.
set -euo pipefail
export LC_ALL=C.UTF-8 PYTHON=${PYTHON:-python3}
tcc=$(cd "${1:?usage: upstream.sh <compiler\'s directory> [<test>...]}" && pwd)
shift
here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
sos=$(cd "$here/../../.." && pwd)
suite=$(cd "${SOS_LUA:-$("$sos/tools/deps.sh" copy "$sos/sdk/out/deps" lua "$("$sos/tools/deps.sh" pins | awk '$1 == "lua" { print $2 }')")}/testes" && pwd)
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
mkdir "$work/60" "$work/200"
LUA_DEFINES=-DLUAI_MAXCCALLS=200 STACK=1048576 "$sos/apps/lua/build.sh" "$tcc" -O2 "$work/200"
"$sos/apps/lua/build.sh" "$tcc" -O2 "$work/60"
# <file> <limit of nested C calls> <MB, 0: as installed> <what must come: ok, or words of the failure> <why>
cat > "$work/plan" <<'END'
api 60 0 ok
attrib 60 0 ok
bitwise 60 0 ok
bwcoercion 60 0 ok
calls 60 0 ok
closure 60 0 ok
code 60 0 ok
constructs 60 0 ok
db 60 0 ok
events 60 0 ok
gengc 60 0 ok
goto 60 0 ok
literals 60 0 ok
math 60 0 ok
memerr 60 0 ok
pm 60 0 ok
sort 60 0 ok
strings 60 0 ok
tpack 60 0 ok
tracegc 60 0 ok
utf8 60 0 ok
vararg 60 0 ok
nextvar 60 3 ok needs 1,080 KB of heap
coroutine 60 128 ok fills the stack of Lua, a million places, 16 MB
cstack 60 128 ok the same
gc 60 128 ok makes more than 2 MB
locals 60 128 ok fills the stack of Lua
errors 200 0 ok nests an error handler 170 deep: over our limit of 60
files 60 0 files.lua:693: a file that is being written is not opened a second time on SOS
files-rest 60 0 ok files.lua without that block
big 60 128 ok a table of 262,144 numbers in the source
verybig 60 128 ok a source of 64K lines
heavy 200 128 ok 100 operands in a row of `..`: over our limit
END
export work sos suite
one() {
    local name=$1 limit=$2 mb=$3 want=$4 why=${*:5} file=${1%-rest} at=$work/$1 status=0 start=$SECONDS said result
    local before='_U, _soft, _port = true, true, true' run
    mkdir -p "$at/var/tmp/$(id -u)" "$at/dev"
    cp -R "$suite/." "$at/"
    chmod -R u+w "$at"
    run=$file.lua
    case $name in
    files*)         # it asks for $PATH, which a program has not, and writes to these two, which SOS has not
        before+=' local get = os.getenv function os.getenv(name) return name == "PATH" and "/var/bin" or get(name) end'
        ln -s /dev/null /dev/full "$at/dev/" ;;&
    files-rest) sed -i '/^-- testing buffers$/,/^end$/d' "$at/files.lua" ;;
    big)            # upstream's all.lua runs it in a coroutine too
        before='local f = coroutine.wrap(assert(loadfile("big.lua"))) assert(f() == "b") assert(f() == "a") os.exit(0)' run= ;;
    verybig | heavy) before= ;;         # with _soft they do nothing
    esac
    MEM=$((mb ? mb << 20 : 1568768 + (limit > 60 ? 786432 : 0))) timeout 900 "$PYTHON" "$sos/sdk/tools/run.py" "$sos" "$at" "$work/$limit/lua" -e "$before" ${run:+"$run"} > "$at.out" 2>&1 || status=$?
    said=$(tail -c 500 "$at.out" | tr '\n\t' '  ')
    if [[ $want == ok ]]; then [[ $status == 0 ]] && result="passed" || result="FAILED ($status): $said"
    elif [[ $status == 0 ]]; then result="FAILED: it passes, and was to fail"
    else [[ $said == *"$want"* ]] && result="fails as it has to, at $want" || result="FAILED elsewhere: $said"; fi
    ((mb)) && result+=", with $mb MB of memory"
    ((limit == 60)) || result+=", with $limit nested C calls"
    printf '%-11s %3d s  %s%s\n' "$name" $((SECONDS - start)) "$result" "${why:+ ($why)}"
    grep -hoE '(>>>|skipping|not found).*' "$at.out" | sed 's/^/                   left out: /' || true
}
export -f one
if (($#)); then grep -E "^($(IFS='|'; echo "$*")) " "$work/plan" > "$work/some"; else cp "$work/plan" "$work/some"; fi
tr -d "\`'" < "$work/some" | xargs -P "${JOBS:-$(nproc)}" -I{} bash -c 'one $0' {} > "$work/all" || true
grep -v '^ ' "$work/all" | sort
echo "left out by the tests themselves, for what isn't there (the library for tests, locales):"
grep -h '^ ' "$work/all" | grep -v 'closing state' | sort -u
echo "not run: main.lua, which starts lua through a shell: a program can't"
! grep -q 'FAILED' "$work/all"
