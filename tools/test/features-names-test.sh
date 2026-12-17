#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# Test of tools/features.sh's guards (#549), without building anything: a name that isn't a
# combination exits 2 before the lock or a build; a symlink where the lock goes is refused, and
# its target left alone; without XDG_RUNTIME_DIR the lock is in a directory of the user's own.
# Exits with the number of failed checks.
#
# Usage: tools/test/features-names-test.sh

set -uo pipefail
root=$(cd "$(dirname "$0")/../.." && pwd)
features=$root/tools/features.sh
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
failed=0
fail() { echo "FAIL: $*"; failed=$((failed + 1)); }

out=$(XDG_RUNTIME_DIR=$tmp timeout 30 "$features" full no-such-combo 2>&1)
status=$?
[[ $status -eq 2 && $out == *"unknown combination no-such-combo"* ]] ||
    fail "an unknown name: status $status, output: $out"
[[ ! -e $tmp/sos-features.lock ]] || fail "an unknown name took the lock"

# The runs below that reach the lock pass `--shard 5/4`: it is checked just after the lock is
# taken and exits 2, so even a run whose guard broke builds nothing. The guards' own messages
# tell a refusal from that usage error.
probe=(--shard 5/4)

# A symlink at the lock's path: refused, its target untouched.
echo "precious" >"$tmp/target"
ln -s "$tmp/target" "$tmp/sos-features.lock"
out=$(XDG_RUNTIME_DIR=$tmp timeout 30 "$features" "${probe[@]}" 2>&1)
status=$?
[[ $status -eq 2 && $out == *"is a symlink"* ]] || fail "a symlinked lock: status $status, output: $out"
[[ $(cat "$tmp/target") == precious ]] || fail "the symlink's target was written"

# Without XDG_RUNTIME_DIR: the lock is in /tmp/sos-features-<uid>, which features.sh makes mode
# 700. SOS_FEATURES_TMP stands for /tmp, so the directory is the test's own: another checkout's
# ctest or a real features.sh run beside it never shares it.
base=$tmp/base
mkdir "$base"
dir=$base/sos-features-$(id -u)
out=$(env -u XDG_RUNTIME_DIR SOS_FEATURES_TMP="$base" timeout 30 "$features" "${probe[@]}" 2>&1)
status=$?
[[ $status -eq 2 && $out == *"usage:"* ]] || fail "no XDG_RUNTIME_DIR: status $status, output: $out"
if [[ -d $dir && ! -L $dir ]]; then
    [[ $(stat -c %a "$dir") == 700 ]] || fail "$dir is mode $(stat -c %a "$dir"), not 700"
    [[ -O $dir ]] || fail "$dir isn't the user's"
    [[ -f $dir/sos-features.lock ]] || fail "no lock in $dir"
else
    fail "no XDG_RUNTIME_DIR: features.sh didn't make $dir"
fi

# There, a symlink at the lock's path: refused, its target untouched.
rm -f "$dir/sos-features.lock"
ln -s "$tmp/target" "$dir/sos-features.lock"
out=$(env -u XDG_RUNTIME_DIR SOS_FEATURES_TMP="$base" timeout 30 "$features" "${probe[@]}" 2>&1)
status=$?
[[ $status -eq 2 && $out == *"$dir/sos-features.lock is a symlink"* ]] ||
    fail "no XDG_RUNTIME_DIR, a symlinked lock: status $status, output: $out"
[[ $(cat "$tmp/target") == precious ]] || fail "no XDG_RUNTIME_DIR: the symlink's target was written"

# The directory itself a symlink: refused before the lock.
rm -f "$dir/sos-features.lock"
rmdir "$dir"
mkdir -m 700 "$tmp/elsewhere"
ln -s "$tmp/elsewhere" "$dir"
out=$(env -u XDG_RUNTIME_DIR SOS_FEATURES_TMP="$base" timeout 30 "$features" "${probe[@]}" 2>&1)
status=$?
[[ $status -eq 2 && $out == *"isn't a directory of yours"* ]] ||
    fail "a symlinked lock directory: status $status, output: $out"
[[ ! -e $tmp/elsewhere/sos-features.lock ]] || fail "the lock was made through a symlinked directory"

if [[ $failed -eq 0 ]]; then
    echo "features names: all passed"
fi
exit "$failed"
