#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# Records the sshd_tcp target's seeds through pico-sshd's real server.c: OpenSSH's ssh and
# sftp, one session each, against tests/fuzz/fuzz_sshd_tcp.c's recorder on 127.0.0.1 (fixed host
# key and randomness, the fake lwIP), saved as tests/fuzz/corpus/sshd_tcp/seed-rec-<how far>-
# <name>, how far being none, auth, login or sftp. ctest's sshd_tcp_seeds checks they still get
# that far. Run it again when that fails (wolfSSH, its settings or server.c changed what the
# server sends); OpenSSH's own randomness makes every recording different.
#
#   tests/fuzz/record-sshd.sh       (needs ssh, sftp, ssh-keygen; builds build-tests/sshd_tcp_record)
#
# Keep each session under `just fuzz`'s -max_len (8400 bytes of script): longer seeds are cut.

set -euo pipefail
cd "$(dirname "$0")/../.."

tools/build-dir.sh build-tests >/dev/null
cmake -S tests -B build-tests >/dev/null
cmake --build build-tests --target sshd_tcp_record >/dev/null
out=tests/fuzz/corpus/sshd_tcp
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
mkdir -p "$out"
rm -f "$out"/seed-rec-*

keys=tests/fuzz/keys
chmod 600 "$keys"/user-INSECURE-ed25519 "$keys"/user-INSECURE-ecdsa
ssh-keygen -q -t ed25519 -N "" -C untrusted -f "$tmp/untrusted"
port=$((20000 + RANDOM % 20000))
common=(-F /dev/null -o IdentitiesOnly=yes -o IdentityAgent=none -o BatchMode=yes
        -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o LogLevel=QUIET
        -o ConnectTimeout=5)
ed25519=(-i "$keys/user-INSECURE-ed25519")

# record <name> <command...>: one session; stdin is the client's.
record() {
    local name=$1
    shift
    timeout 60 build-tests/sshd_tcp_record "$port" "$tmp/script" >"$tmp/log" 2>&1 &
    local pid=$!
    for _ in $(seq 50); do
        grep -q listening "$tmp/log" && break
        sleep 0.1
    done
    local rc=0
    timeout 40 "$@" >/dev/null 2>"$tmp/client" || rc=$?
    if [ "$rc" -eq 124 ] || [ "$rc" -eq 126 ] || [ "$rc" -eq 127 ]; then
        echo "record-sshd: $name: the client failed ($rc):" >&2
        cat "$tmp/client" >&2
        exit 1
    fi
    wait "$pid" || true
    local got
    got=$(tail -1 "$tmp/log")
    case $got in
        none|auth|login|sftp) ;;
        *) echo "record-sshd: $name: the recorder said: $got" >&2; exit 1 ;;
    esac
    cp "$tmp/script" "$out/seed-rec-$got-$name"
    printf '%-6s %-16s %6d bytes\n' "$got" "$name" "$(stat -c %s "$tmp/script")"
}

ssh_to=(ssh "${common[@]}" -p "$port")
host=user@127.0.0.1

printf 'help\nls /\n' | record shell "${ssh_to[@]}" -T "${ed25519[@]}" "$host"
printf 'help\nexit\n' | record pty "${ssh_to[@]}" -tt "${ed25519[@]}" "$host"
printf 'help\n' | record ecdsa "${ssh_to[@]}" -T -i "$keys/user-INSECURE-ecdsa" "$host"
record exec "${ssh_to[@]}" -T "${ed25519[@]}" "$host" help </dev/null
record untrusted "${ssh_to[@]}" -T -i "$tmp/untrusted" "$host" </dev/null
printf 'help\n' | record second-key "${ssh_to[@]}" -T -i "$tmp/untrusted" "${ed25519[@]}" "$host"
# No rekey session: its second key exchange takes it past -max_len (the ssh target covers it).

# SFTP on the card in tests/fuzz/memcard.c, including writes to the top and into the protected directories
# (refused). '-' keeps the batch going.
printf 'hello\n' >"$tmp/up.txt"
cat >"$tmp/batch" <<EOF
-pwd
-ls -la /
-put $tmp/up.txt /home/me/up.txt
-get /home/me/up.txt $tmp/down.txt
-rename /home/me/up.txt /home/me/moved.txt
-rm /home/me/moved.txt
-put $tmp/up.txt /up2.txt
-rename /var /v
-put $tmp/up.txt /var/conf/tls/up.txt
-rm /sys/log/syslog
EOF
record batch sftp "${common[@]}" -P "$port" "${ed25519[@]}" -b "$tmp/batch" "$host"
