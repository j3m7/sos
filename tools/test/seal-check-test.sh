#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# Test of tools/seal-check.sh (#325): what it does when the signature verifies, when it doesn't
# until a seal again, and when it never does. picotool and objcopy are stand-ins here: `info -b`
# says "verified" or "incorrect" as a count file tells it, and `seal`, `uf2 convert` and objcopy
# are logged. The real seal-and-verify path is checked in flash-guard-test.sh and on the board.
# Exits with the number of failed checks.
#
# Usage: tools/test/seal-check-test.sh

set -uo pipefail
root=$(cd "$(dirname "$0")/../.." && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
failed=0

# The stand-ins. $tmp/bad: how many more `info` answers say "incorrect" (each seal uses one up
# when it is "lucky"); $tmp/log: every call.
cat > "$tmp/picotool" <<FAKE
#!/usr/bin/env bash
echo "picotool \$*" >> "$tmp/log"
case \$1 in
info)
    n=\$(cat "$tmp/bad")
    echo " hash:          verified"
    if (( n > 0 )); then echo " signature:     incorrect"; else echo " signature:     verified"; fi ;;
seal)
    n=\$(cat "$tmp/bad"); (( n > 0 && n < 1000 )) && echo \$((n - 1)) > "$tmp/bad" ;;
uf2) touch "\$4" ;;
esac
exit 0
FAKE
cat > "$tmp/objcopy" <<FAKE
#!/usr/bin/env bash
echo "objcopy \$*" >> "$tmp/log"
touch "\$3"
FAKE
chmod +x "$tmp/picotool" "$tmp/objcopy"

# check <description> <bad count> <expected status> <expected seals> <outputs kept: yes|no>
check() {
    local what=$1 bad=$2 want=$3 seals=$4 kept=$5 status=0 out
    mkdir -p "$tmp/b"
    touch "$tmp/b/sos.elf" "$tmp/b/sos.unsealed.elf" "$tmp/b/sos.bin" "$tmp/b/sos.hex" "$tmp/b/sos.uf2"
    echo "$bad" > "$tmp/bad"
    : > "$tmp/log"
    out=$(bash "$root/tools/seal-check.sh" "$tmp/picotool" "$tmp/objcopy" key.pem "$tmp/b" sos \
          --family rp2350-arm-s --platform rp2350 --abs-block 2>&1) || status=$?
    local got
    got=$(grep -c '^picotool seal' "$tmp/log")
    local have=yes
    [[ -e $tmp/b/sos.elf || -e $tmp/b/sos.bin ]] || have=no
    if [[ $status -ne $want || $got -ne $seals || $have != "$kept" ]]; then
        echo "FAIL: $what: status $status (wanted $want), seals $got (wanted $seals), outputs kept $have (wanted $kept):"
        echo "$out" | sed 's/^/    /'
        sed 's/^/    log: /' "$tmp/log"
        failed=$((failed + 1))
    fi
    rm -rf "$tmp/b"
}

check "verified at once: nothing done" 0 0 0 yes
check "bad once: sealed again, then verified" 1 0 1 yes
check "bad twice: sealed twice" 2 0 2 yes
check "bad three times: sealed three times, verified on the last check" 3 0 3 yes
check "never verifies: outputs deleted, the build fails" 1000 1 3 no

# No copy of the linked ELF to seal from: nothing is sealed on top of the bad seal, the outputs
# are deleted and the build fails.
mkdir -p "$tmp/b"
touch "$tmp/b/sos.elf" "$tmp/b/sos.bin" "$tmp/b/sos.hex" "$tmp/b/sos.uf2"
echo 1 > "$tmp/bad"
: > "$tmp/log"
status=0
bash "$root/tools/seal-check.sh" "$tmp/picotool" "$tmp/objcopy" key.pem "$tmp/b" sos >/dev/null 2>&1 || status=$?
if [[ $status -ne 1 || -e $tmp/b/sos.elf || -e $tmp/b/sos.bin ]] || grep -q '^picotool seal' "$tmp/log"; then
    echo "FAIL: no unsealed ELF: status $status (wanted 1), outputs should be gone and nothing sealed"
    sed 's/^/    log: /' "$tmp/log"
    failed=$((failed + 1))
fi
rm -rf "$tmp/b"

# The ELF is sealed from the linked copy, and the outputs are made again from it, with the .uf2 arguments passed through.
mkdir -p "$tmp/b"
touch "$tmp/b/sos.elf" "$tmp/b/sos.unsealed.elf" "$tmp/b/sos.bin" "$tmp/b/sos.hex" "$tmp/b/sos.uf2"
echo 1 > "$tmp/bad"
: > "$tmp/log"
bash "$root/tools/seal-check.sh" "$tmp/picotool" "$tmp/objcopy" key.pem "$tmp/b" sos \
    --family rp2350-arm-s --platform rp2350 --abs-block >/dev/null 2>&1
for want in "picotool seal --quiet $tmp/b/sos.unsealed.elf $tmp/b/sos.elf key.pem --sign --hash" \
            "objcopy -Oihex $tmp/b/sos.elf $tmp/b/sos.hex" \
            "objcopy -Obinary $tmp/b/sos.elf $tmp/b/sos.bin" \
            "picotool uf2 convert --quiet $tmp/b/sos.elf $tmp/b/sos.uf2 --family rp2350-arm-s --platform rp2350 --abs-block"; do
    if ! grep -qxF "$want" "$tmp/log"; then
        echo "FAIL: after a bad seal, expected: $want"
        sed 's/^/    log: /' "$tmp/log"
        failed=$((failed + 1))
    fi
done

if [[ $failed -eq 0 ]]; then
    echo "seal check: all checks passed"
fi
exit "$failed"
