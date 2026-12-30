#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# Records fuzz_ssh's seeds: OpenSSH's ssh and sftp, each session against pico-sshd's real
# server.c on 127.0.0.1 through the fake lwIP (`sshd_tcp_record --raw`, fixed host key and RNG),
# keeping the client's bytes, saved as tests/fuzz/corpus/ssh/seed-<how far it got>-<name>, how
# far being none, auth, login or sftp (tests/fuzz/ssh_replay.h). ctest's ssh_seeds checks they
# still replay that far. Run it again when that fails (wolfSSH, its settings or server.c
# changed what the server sends); OpenSSH's own randomness makes every recording different, so
# rerunning rewrites all of them.
#
#   tests/fuzz/record-ssh.sh       (needs ssh, sftp, ssh-keygen; builds build-tests/sshd_tcp_record)

set -euo pipefail
cd "$(dirname "$0")/../.."

tools/build-dir.sh build-tests >/dev/null
cmake -S tests -B build-tests >/dev/null
cmake --build build-tests --target sshd_tcp_record >/dev/null
out=tests/fuzz/corpus/ssh
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
mkdir -p "$out"
rm -f "$out"/seed-none-* "$out"/seed-auth-* "$out"/seed-login-* "$out"/seed-sftp-*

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
    timeout 60 build-tests/sshd_tcp_record --raw "$port" "$tmp/stream" >"$tmp/log" 2>&1 &
    local pid=$!
    for _ in $(seq 50); do
        grep -q listening "$tmp/log" && break
        sleep 0.1
    done
    local rc=0
    timeout 30 "$@" >/dev/null 2>"$tmp/client" || rc=$?
    if [ "$rc" -eq 124 ] || [ "$rc" -eq 126 ] || [ "$rc" -eq 127 ]; then
        echo "record-ssh: $name: the client failed ($rc):" >&2
        cat "$tmp/client" >&2
        exit 1
    fi
    wait "$pid" || true
    local got
    got=$(tail -1 "$tmp/log")
    case $got in
        none|auth|login|sftp) ;;
        *) echo "record-ssh: $name: the recorder said: $got" >&2; exit 1 ;;
    esac
    cp "$tmp/stream" "$out/seed-$got-$name"
    printf '%-6s %-28s %6d bytes\n' "$got" "$name" "$(stat -c %s "$tmp/stream")"
}

ssh_to=(ssh "${common[@]}" -p "$port")
host=user@127.0.0.1

printf 'help\nls /\n' | record shell "${ssh_to[@]}" -T "${ed25519[@]}" "$host"
printf 'help\nexit\n' | record pty "${ssh_to[@]}" -tt "${ed25519[@]}" "$host"
printf 'help\n' | record ecdsa "${ssh_to[@]}" -T -i "$keys/user-INSECURE-ecdsa" "$host"
record exec "${ssh_to[@]}" -T "${ed25519[@]}" "$host" help </dev/null
record untrusted "${ssh_to[@]}" -T -i "$tmp/untrusted" "$host" </dev/null
printf 'help\n' | record second-key "${ssh_to[@]}" -T -i "$tmp/untrusted" "${ed25519[@]}" "$host"
printf 'help\n' | record user-root "${ssh_to[@]}" -T -l root "${ed25519[@]}" "$host"
for kex in curve25519-sha256 ecdh-sha2-nistp256 mlkem768x25519-sha256 sntrup761x25519-sha512; do
    printf 'help\n' | record "kex-$kex" "${ssh_to[@]}" -T -o "KexAlgorithms=$kex" \
        "${ed25519[@]}" "$host"
done
for cipher in aes128-gcm@openssh.com aes256-gcm@openssh.com aes128-ctr aes256-ctr \
              chacha20-poly1305@openssh.com; do
    printf 'help\n' | record "cipher-$cipher" "${ssh_to[@]}" -T -o "Ciphers=$cipher" \
        "${ed25519[@]}" "$host"
done
for mac in hmac-sha2-256 hmac-sha2-512 hmac-sha2-256-etm@openssh.com hmac-sha1; do
    printf 'help\n' | record "mac-$mac" "${ssh_to[@]}" -T -o Ciphers=aes128-ctr -o "MACs=$mac" \
        "${ed25519[@]}" "$host"
done
head -c 3000 /dev/zero | tr '\0' 'x' |
    record rekey "${ssh_to[@]}" -T -o RekeyLimit=1K "${ed25519[@]}" "$host"

# SFTP: every request type OpenSSH's sftp sends, on the card in tests/fuzz/memcard.c, with
# writes to the top and into the protected directories (refused). '-' keeps the batch going.
printf 'hello\n' >"$tmp/up.txt"
cat >"$tmp/batch" <<EOF
-pwd
-ls -la /
-ls /var
-mkdir /home/me/new
-put $tmp/up.txt /home/me/up.txt
-get /home/me/up.txt $tmp/down.txt
-rename /home/me/up.txt /home/me/moved.txt
-chmod 644 /home/me/moved.txt
-ln -s /home/me/moved.txt /home/me/link
-df /
-rm /home/me/moved.txt
-rmdir /home/me/new
-put $tmp/up.txt /up2.txt
-rename /var /v
-put $tmp/up.txt /var/conf/tls/up.txt
-put $tmp/up.txt /sys/log/up.txt
-rm /sys/log/syslog
-rename /home/notes.txt /var/conf/tls/notes.txt
-cd /var/conf/tls
-lls $tmp
EOF
record batch sftp "${common[@]}" -P "$port" "${ed25519[@]}" -b "$tmp/batch" "$host"
record sftp-untrusted sftp "${common[@]}" -P "$port" -i "$tmp/untrusted" -b "$tmp/batch" \
    "$host"
