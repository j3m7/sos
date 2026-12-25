#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# The certificate fixtures in tests/data/certs/, made with OpenSSL: test-only roots,
# intermediates and leaves that tests/test_certchain.c checks (src/tls/certcheck.c,
# src/tls/certchain.c, src/tls/trust.c) and the certchain fuzz target's seeds start from.
# docs/design/tls-roots-add.md §4.2, §11 phase 1.
#
#   tools/make-cert-fixtures.sh
#
# The files are committed; run this again only to change them. Keys are thrown away: nothing
# here is trusted anywhere. Every certificate is valid until 2125 except the expired one, so
# the tests don't depend on the date they run.
#
#   root_a.pem       self-signed CA, ECC P-256, "SOS Test Root A"
#   inter_a.pem      CA signed by root A; AIA caIssuers http://ca.test/root_a.crt
#   leaf_a.pem       "test.example", signed by inter A; AIA caIssuers http://ca.test/inter_a.crt
#   root_b.pem       another self-signed CA, RSA 2048, "SOS Test Root B"
#   cross_a.pem      root A's name and key, signed by root B (a cross-signature, not self-signed)
#   expired_a.pem    CA signed by root A, expired in 2001
#   root_p.pem       self-signed CA with pathlen:0, "SOS Test Root P"
#   inter_p.pem      CA signed by root P: a CA below pathlen:0, so the link must fail
#   leaf_p.pem       "p.example", signed by root P directly (allowed by pathlen:0)
#   dev_n.pem        a device's self-signed CA:FALSE certificate, "dev.example" (#489)
#   evil_n.pem       "bank.example", signed with dev N's key: must not verify under dev N
#   ku_n.pem         self-signed CA:TRUE whose key usage lacks keyCertSign (#489)
#   weak_rsa.pem     self-signed CA with an RSA 1024 key: under the 2048-bit minimum (#499)
#   weak_ecc.pem     self-signed CA with a P-224 key: under the 256-bit minimum (#499)
#   root_z.pem       self-signed CA with serial number 0, as Go Daddy's and Starfield's G2 roots
#                    have it, "SOS Test Root Z" (#1145)
#   leaf_z.pem       "z.example", signed by root Z
#   zero_z.pem       "zero.example", signed by root Z, with serial number 0 itself
#   root_s.pem       self-signed CA with a '/', a '+' and a '\' in its name, "SOS A/B+C\D"

set -euo pipefail
cd "$(dirname "$0")/.."

out=tests/data/certs
mkdir -p "$out"
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

ec() { openssl genpkey -algorithm EC -pkeyopt ec_paramgen_curve:P-256 -out "$tmp/$1.key"; }
rsa() { openssl genpkey -algorithm RSA -pkeyopt rsa_keygen_bits:2048 -out "$tmp/$1.key"; }

# Extension sections, one per kind of certificate.
cat > "$tmp/ext.cnf" <<'EOF'
[root]
basicConstraints = critical, CA:TRUE
keyUsage = critical, keyCertSign, cRLSign
subjectKeyIdentifier = hash

[root_p]
basicConstraints = critical, CA:TRUE, pathlen:0
keyUsage = critical, keyCertSign, cRLSign
subjectKeyIdentifier = hash

[inter_a]
basicConstraints = critical, CA:TRUE
keyUsage = critical, keyCertSign, cRLSign
subjectKeyIdentifier = hash
authorityKeyIdentifier = keyid
authorityInfoAccess = caIssuers;URI:http://ca.test/root_a.crt

[ca]
basicConstraints = critical, CA:TRUE
keyUsage = critical, keyCertSign, cRLSign
subjectKeyIdentifier = hash
authorityKeyIdentifier = keyid

[leaf_a]
basicConstraints = critical, CA:FALSE
keyUsage = critical, digitalSignature
extendedKeyUsage = serverAuth
subjectAltName = DNS:test.example
authorityKeyIdentifier = keyid
authorityInfoAccess = OCSP;URI:http://ocsp.ca.test/, caIssuers;URI:http://ca.test/inter_a.crt

[leaf_p]
basicConstraints = critical, CA:FALSE
keyUsage = critical, digitalSignature
extendedKeyUsage = serverAuth
subjectAltName = DNS:p.example
authorityKeyIdentifier = keyid

[dev_n]
basicConstraints = critical, CA:FALSE
keyUsage = critical, digitalSignature
subjectAltName = DNS:dev.example

[evil_n]
basicConstraints = critical, CA:FALSE
keyUsage = critical, digitalSignature
extendedKeyUsage = serverAuth
subjectAltName = DNS:bank.example

[ku_n]
basicConstraints = critical, CA:TRUE
keyUsage = critical, digitalSignature

[leaf_z]
basicConstraints = critical, CA:FALSE
keyUsage = critical, digitalSignature
extendedKeyUsage = serverAuth
subjectAltName = DNS:z.example
authorityKeyIdentifier = keyid

[zero_z]
basicConstraints = critical, CA:FALSE
keyUsage = critical, digitalSignature
extendedKeyUsage = serverAuth
subjectAltName = DNS:zero.example
authorityKeyIdentifier = keyid
EOF

# signed <name> <subject> <section> <issuer> [x509 options...]: signed by <issuer>.
signed() {
    local name=$1 subj=$2 section=$3 issuer=$4
    shift 4
    openssl req -new -key "$tmp/$name.key" -subj "$subj" -out "$tmp/$name.csr"
    openssl x509 -req -in "$tmp/$name.csr" -CA "$out/$issuer.pem" -CAkey "$tmp/$issuer.key" \
        -set_serial "0x$(openssl rand -hex 8)" -sha256 -extfile "$tmp/ext.cnf" \
        -extensions "$section" "$@" -out "$out/$name.pem" 2>/dev/null
}

ec root_a
openssl req -new -x509 -key "$tmp/root_a.key" -subj "/O=SOS Test/CN=SOS Test Root A" \
    -days 36500 -sha256 -extensions root -config <(cat /etc/ssl/openssl.cnf "$tmp/ext.cnf") \
    -out "$out/root_a.pem"
ec inter_a
signed inter_a "/O=SOS Test/CN=SOS Test Intermediate A" inter_a root_a -days 36500
ec leaf_a
signed leaf_a "/CN=test.example" leaf_a inter_a -days 36500

rsa root_b
openssl req -new -x509 -key "$tmp/root_b.key" -subj "/O=SOS Test/CN=SOS Test Root B" \
    -days 36500 -sha256 -extensions root -config <(cat /etc/ssl/openssl.cnf "$tmp/ext.cnf") \
    -out "$out/root_b.pem"

# Root A's key and name, issued by root B.
cp "$tmp/root_a.key" "$tmp/cross_a.key"
signed cross_a "/O=SOS Test/CN=SOS Test Root A" ca root_b -days 36500

ec expired_a
signed expired_a "/O=SOS Test/CN=SOS Test Expired A" ca root_a \
    -not_before 20000101000000Z -not_after 20010101000000Z

ec root_p
openssl req -new -x509 -key "$tmp/root_p.key" -subj "/O=SOS Test/CN=SOS Test Root P" \
    -days 36500 -sha256 -extensions root_p -config <(cat /etc/ssl/openssl.cnf "$tmp/ext.cnf") \
    -out "$out/root_p.pem"
ec inter_p
signed inter_p "/O=SOS Test/CN=SOS Test Intermediate P" ca root_p -days 36500
ec leaf_p
signed leaf_p "/CN=p.example" leaf_p root_p -days 36500

# self <name> <subject> <section>: a self-signed certificate with that extension section.
self() {
    openssl req -new -x509 -key "$tmp/$1.key" -subj "$2" -days 36500 -sha256 -extensions "$3" \
        -config <(cat /etc/ssl/openssl.cnf "$tmp/ext.cnf") -out "$out/$1.pem"
}

ec dev_n
self dev_n "/CN=dev.example" dev_n
ec evil_n
signed evil_n "/CN=bank.example" evil_n dev_n -days 36500
ec ku_n
self ku_n "/O=SOS Test/CN=SOS Test Root N (no keyCertSign)" ku_n

openssl genpkey -algorithm RSA -pkeyopt rsa_keygen_bits:1024 -out "$tmp/weak_rsa.key" 2>/dev/null
self weak_rsa "/O=SOS Test/CN=SOS Test Weak RSA 1024" root
openssl genpkey -algorithm EC -pkeyopt ec_paramgen_curve:P-224 -out "$tmp/weak_ecc.key"
self weak_ecc "/O=SOS Test/CN=SOS Test Weak P-224" root

# Serial number 0 (#1145): RFC 5280 wants a positive one, and some roots in use have it.
ec root_z
openssl req -new -x509 -key "$tmp/root_z.key" -subj "/O=SOS Test/CN=SOS Test Root Z" \
    -set_serial 0 -days 36500 -sha256 -extensions root \
    -config <(cat /etc/ssl/openssl.cnf "$tmp/ext.cnf") -out "$out/root_z.pem"
ec leaf_z
signed leaf_z "/CN=z.example" leaf_z root_z -days 36500
ec zero_z
openssl req -new -key "$tmp/zero_z.key" -subj "/CN=zero.example" -out "$tmp/zero_z.csr"
openssl x509 -req -in "$tmp/zero_z.csr" -CA "$out/root_z.pem" -CAkey "$tmp/root_z.key" \
    -set_serial 0 -sha256 -extfile "$tmp/ext.cnf" -extensions zero_z -days 36500 \
    -out "$out/zero_z.pem" 2>/dev/null

for f in "$out"/*.pem; do
    printf '%-24s %s\n' "$(basename "$f")" "$(openssl x509 -in "$f" -noout -subject -nameopt oneline)"
done

# With -subj a '\' takes the next character as it is.
ec root_s
openssl req -new -x509 -key "$tmp/root_s.key" -subj '/O=SOS\/CN=Test/CN=SOS A\/B\+C\\D' \
    -days 36500 -sha256 -extensions root -config <(cat /etc/ssl/openssl.cnf "$tmp/ext.cnf") \
    -out "$out/root_s.pem"
