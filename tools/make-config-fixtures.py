#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# The configuration record fixtures in tests/data/config/: one record for each payload length
# a release has written (src/core/config.c record_lengths[]), plain (header version 1) and
# sealed (version 2), so tests can check that today's reader still loads every legacy record
# (docs/design/config-format.md §3.5, #351 stage 0).
#
#   tools/make-config-fixtures.py
#
# The files are committed; run this again only to change them. They are written from the byte
# offsets below, NOT from sos_config_t, so they keep describing the legacy formats after the
# struct changes. tests/config_fixtures.h holds the values each should load to: keep the two
# in step.
#
# Sealed records use the test key of tests/test_seal.c (0xa0, 0xa1, ... 0xbf) and a fixed nonce
# per file, through the system OpenSSL (ctypes), which shares no code with src/core/seal.c.
#
# Each file is the record as stored at the start of a slot: the 16-byte header, then the
# payload (plain: `length` bytes; sealed: 12-byte nonce, ciphertext, 16-byte tag).
#
# Format 3 records (docs/design/config-format.md §3.1, §4.1), the same configuration:
#   f3-s10-{plain,sealed}.bin        schema 10: stage 1's payload, the raw struct (2292 bytes)
#   f3-s11-{plain,sealed}.bin        schema 11: tag-length-value, encoded here from the tag table
#                                    in the design note (not from config_tlv.c)
#   f3-s12-{plain,sealed}.bin        schema 12, min_schema 11: as schema 11 less the retired SSH
#                                    user name (tag 4). Its trusted keys (tag 5) have no users
#   f3-s13-{plain,sealed}.bin        schema 13, min_schema 13: users and the keys listed for them
#                                    (tags 34 to 36, docs/design/users.md §4.3) in place of tag 5
#   f3-s14-{plain,sealed}.bin        schema 14, min_schema 11: as schema 11 plus three fields a
#                                    newer firmware added (ids 300, 301 SECRET, 302 PROVISION)
# Writer "fixture", saved_at 1764400000.
#
# One more, plain-v08-2184-junkpad.bin: the v08 record with out-of-range bytes in the three
# fields that took former padding bytes (rtc_offset, glitch_detector, temp_offset), as firmware
# from before those fields could have left them. They must load as their defaults.

import base64
import ctypes
import ctypes.util
import os
import struct
import sys
import zlib

MAGIC = 0x43534F53                  # "SOSC"
VERSION_PLAIN, VERSION_SEALED = 1, 2

# Payload lengths, oldest first (config.c record_lengths[]).
LENGTHS = [1540, 1606, 1638, 1640, 1644, 1676, 1796, 2184, 2188, 2292]

# The legacy layout: name -> (offset, size). Little-endian; everything not set is zero.
FIELDS = {
    "wifi_ssid": (0, 33),
    "wifi_password": (33, 64),
    "hostname": (97, 33),
    "ssh_user": (130, 33),
    "key_count": (163, 1),
    "keys": (164, 8 * 172),         # 8 x {u16 len @0, blob[128] @2, comment[41] @130, pad}
    "ntp_sync_hours": (1540, 2),
    "ntp_server": (1542, 64),
    "certs_hash": (1606, 32),
    "wifi_powersave": (1638, 1),
    "rtc_offset": (1639, 1),
    "wifi_country": (1640, 4),
    "owner_secret": (1644, 32),
    "console_iterations": (1676, 4),
    "console_salt": (1680, 16),
    "console_verifier": (1696, 32),
    "console_password": (1728, 65),
    "glitch_detector": (1793, 1),
    "temp_offset": (1794, 2),
    "wifi_extra": (1796, 4 * 97),   # 4 x {ssid[33], password[64]}
    "log_rotate_days": (2184, 2),
    "log_rotate_minute": (2186, 2),
    "tz_name": (2188, 40),
    "tz_rule": (2228, 64),
}
KEY_SIZE, NET_SIZE = 172, 97

# Fields only a sealed record carries, and the one only a plain record carries (config.c).
SEALED_ONLY = {"owner_secret", "console_iterations", "console_salt", "console_verifier"}
PLAIN_ONLY = {"console_password"}

# The same public keys as tests/test_config.c.
ED25519_B64 = "AAAAC3NzaC1lZDI1NTE5AAAAIJK3YOM3IDvlmN1xnYQm8HBTPfNlEa0FyWLOgTLqQt+x"
ECDSA_B64 = ("AAAAE2VjZHNhLXNoYTItbmlzdHAyNTYAAAAIbmlzdHAyNTYAAABBBBJYwefdIfYjG5Vfsih2eq16zeCC4jak"
             "EGQKVYqHlpaPeH1gxQ8yWgi4r8BeoggJql5W6m/HevYH2MLYXoo94v8=")


def cstr(s, size):
    b = s.encode()
    assert len(b) < size, s
    return b + bytes(size - len(b))


def key_entry(b64, comment):
    blob = base64.b64decode(b64)
    return struct.pack("<H", len(blob)) + blob.ljust(128, b"\0") + cstr(comment, 41) + b"\0"


def net_entry(ssid, password):
    return cstr(ssid, 33) + cstr(password, 64)


# Every field set to a distinctive valid value (tests/config_fixtures.h checks these).
VALUES = {
    "wifi_ssid": cstr("fixture-net", 33),
    "wifi_password": cstr("correct horse", 64),
    "hostname": cstr("fixture", 33),
    "ssh_user": cstr("julio", 33),
    "key_count": bytes([2]),
    "keys": (key_entry(ED25519_B64, "alice@laptop") + key_entry(ECDSA_B64, "bob@desk")
             + bytes(6 * KEY_SIZE)),
    "ntp_sync_hours": struct.pack("<H", 24),
    "ntp_server": cstr("nts.example.org", 64),
    "certs_hash": bytes(range(0x40, 0x60)),
    "wifi_powersave": bytes([1]),
    "rtc_offset": struct.pack("<b", -5),
    "wifi_country": cstr("ES", 4),
    "owner_secret": bytes(range(0x80, 0xA0)),
    "console_iterations": struct.pack("<I", 5000),
    "console_salt": bytes(range(0xC0, 0xD0)),
    "console_verifier": bytes(range(0xD0, 0xF0)),
    "console_password": cstr("provision-pw", 65),
    "glitch_detector": bytes([6]),
    "temp_offset": struct.pack("<h", -23),
    "wifi_extra": (net_entry("second-net", "") + net_entry("third-net", "another passphrase")
                   + bytes(2 * NET_SIZE)),
    "log_rotate_days": struct.pack("<H", 3),
    "log_rotate_minute": struct.pack("<H", 90),
    "tz_name": cstr("Europe/Madrid", 40),
    "tz_rule": cstr("CET-1CEST,M3.5.0,M10.5.0/3", 64),
}
assert set(VALUES) == set(FIELDS)
for name, (off, size) in FIELDS.items():
    assert len(VALUES[name]) == size, name


# Out-of-range values in the former padding bytes (junkpad fixture).
JUNK = {
    "rtc_offset": struct.pack("<b", 127),       # -64..63 allowed
    "glitch_detector": bytes([0xEE]),           # 0..9 allowed
    "temp_offset": struct.pack("<h", 0x7FFF),   # -150..150 allowed
}


def payload(length, sealed, junk=False):
    p = bytearray(length)
    for name, (off, size) in FIELDS.items():
        if off + size > length:
            continue                # a field is either wholly in a record or not at all
        if name in (PLAIN_ONLY if sealed else SEALED_ONLY):
            continue                # what that kind of record never holds: zero
        p[off:off + size] = JUNK[name] if junk and name in JUNK else VALUES[name]
    return bytes(p)


# --- AES-256-GCM through libcrypto --------------------------------------------------------------

_lib = ctypes.CDLL(ctypes.util.find_library("crypto") or "libcrypto.so")
_lib.EVP_CIPHER_CTX_new.restype = ctypes.c_void_p
_lib.EVP_aes_256_gcm.restype = ctypes.c_void_p
for f in ("EVP_EncryptInit_ex", "EVP_CIPHER_CTX_ctrl", "EVP_EncryptUpdate",
          "EVP_EncryptFinal_ex"):
    getattr(_lib, f).restype = ctypes.c_int
_lib.EVP_EncryptInit_ex.argtypes = [ctypes.c_void_p] * 5
_lib.EVP_CIPHER_CTX_ctrl.argtypes = [ctypes.c_void_p, ctypes.c_int, ctypes.c_int, ctypes.c_void_p]
_lib.EVP_EncryptUpdate.argtypes = [ctypes.c_void_p, ctypes.c_void_p,
                                   ctypes.POINTER(ctypes.c_int), ctypes.c_char_p, ctypes.c_int]
_lib.EVP_EncryptFinal_ex.argtypes = [ctypes.c_void_p, ctypes.c_void_p,
                                     ctypes.POINTER(ctypes.c_int)]
_lib.EVP_CIPHER_CTX_free.argtypes = [ctypes.c_void_p]
EVP_CTRL_GCM_SET_IVLEN, EVP_CTRL_GCM_GET_TAG = 0x9, 0x10

TEST_KEY = bytes(0xA0 + i for i in range(32))       # tests/test_seal.c start()


def gcm_seal(key, nonce, aad, plain):
    c = _lib.EVP_CIPHER_CTX_new()
    n = ctypes.c_int(0)
    out = ctypes.create_string_buffer(len(plain) + 16)
    tag = ctypes.create_string_buffer(16)
    try:
        ok = _lib.EVP_EncryptInit_ex(c, _lib.EVP_aes_256_gcm(), None, None, None) == 1
        ok = ok and _lib.EVP_CIPHER_CTX_ctrl(c, EVP_CTRL_GCM_SET_IVLEN, 12, None) == 1
        ok = ok and _lib.EVP_EncryptInit_ex(c, None, None, key, nonce) == 1
        ok = ok and _lib.EVP_EncryptUpdate(c, None, ctypes.byref(n), aad, len(aad)) == 1
        ok = ok and _lib.EVP_EncryptUpdate(c, out, ctypes.byref(n), plain, len(plain)) == 1
        m = ctypes.c_int(0)
        ok = ok and _lib.EVP_EncryptFinal_ex(c, ctypes.byref(out, n.value), ctypes.byref(m)) == 1
        ok = ok and n.value + m.value == len(plain)
        ok = ok and _lib.EVP_CIPHER_CTX_ctrl(c, EVP_CTRL_GCM_GET_TAG, 16, tag) == 1
    finally:
        _lib.EVP_CIPHER_CTX_free(c)
    if not ok:
        sys.exit("make-config-fixtures: AES-256-GCM through libcrypto failed")
    return out.raw[:len(plain)] + tag.raw


# --- records ------------------------------------------------------------------------------------

def record(index, length, sealed, junk=False):
    seq = index + 1
    version = VERSION_SEALED if sealed else VERSION_PLAIN
    aad = struct.pack("<IHHI", MAGIC, version, length, seq)
    body = payload(length, sealed, junk)
    if sealed:
        nonce = bytes((0x10 + index + i) & 0xFF for i in range(12))
        body = nonce + gcm_seal(TEST_KEY, nonce, aad, body)
    crc = zlib.crc32(aad + body) & 0xFFFFFFFF
    return aad + struct.pack("<I", crc) + body


# --- format 3 ------------------------------------------------------------------------------------

SECRET, PROVISION = 0x8000, 0x4000

# The tag table of design §4.1: (id | flags, field, kind). Kinds: "str", "u8", "i8", "u16",
# "i16", "u32", "bytes", "keys", "nets".
TAGS = [
    (1, "wifi_ssid", "str"), (2, "wifi_password", "str"), (3, "hostname", "str"),
    (4, "ssh_user", "str"), (5, "keys", "keys"), (6, "ntp_sync_hours", "u16"),
    (7, "ntp_server", "str"), (8, "certs_hash", "bytes"), (9, "wifi_powersave", "u8"),
    (10, "rtc_offset", "i8"), (11, "wifi_country", "str"),
    (12 | SECRET, "owner_secret", "bytes"), (13 | SECRET, "console_iterations", "u32"),
    (14 | SECRET, "console_salt", "bytes"), (15 | SECRET, "console_verifier", "bytes"),
    (16 | PROVISION, "console_password", "str"), (17, "glitch_detector", "u8"),
    (18, "temp_offset", "i16"), (19, "wifi_extra", "nets"), (20, "log_rotate_days", "u16"),
    (21, "log_rotate_minute", "u16"), (22, "tz_name", "str"), (23, "tz_rule", "str"),
]
# Users and the keys' users (schema 13): (uid, name) and, for each of the two keys of VALUES, the
# uids it is listed for. next_uid is the uid after the last one given out.
USERS = [(1000, b"alice"), (1001, b"bob")]
NEXT_UID = 1002
KEY_UIDS = [[0, 1000], [1001]]
NEWER_FIELDS = [(300, b"a newer setting"), (301 | SECRET, b"a newer secret"),
                (302 | PROVISION, b"provision me")]


def tlv(tag, value):
    return struct.pack("<HH", tag, len(value)) + value


def allowed(tag, sealed):
    if tag & SECRET:
        return sealed
    if tag & PROVISION:
        return not sealed
    return True


def tlv_payload(sealed, newer=False, schema=11):
    out = b""
    for tag, name, kind in TAGS:
        if not allowed(tag, sealed):
            continue
        if schema >= 12 and tag == 4:
            continue                    # the SSH user name, retired in schema 12
        if schema >= 13 and tag == 5:
            continue                    # the keys of schema 12 had no users: gone in 13
        v = VALUES[name]
        if kind == "str":
            text = v.split(b"\0", 1)[0]
            if text:
                out += tlv(tag, text)
        elif kind in ("u8", "i8", "u16", "i16", "u32", "bytes"):
            if any(v):
                out += tlv(tag, v)
        elif kind == "keys":
            for k in range(VALUES["key_count"][0]):
                e = v[k * KEY_SIZE:(k + 1) * KEY_SIZE]
                blen = struct.unpack("<H", e[0:2])[0]
                comment = e[130:171].split(b"\0", 1)[0]
                out += tlv(tag, bytes([blen]) + e[2:2 + blen] + comment)
        elif kind == "nets":
            for n in range(4):
                e = v[n * NET_SIZE:(n + 1) * NET_SIZE]
                ssid = e[0:33].split(b"\0", 1)[0]
                if not ssid:
                    break
                password = e[33:97].split(b"\0", 1)[0]
                out += tlv(tag, bytes([len(ssid)]) + ssid + password)
    if schema >= 13:
        # The table's last three fields, after tag 23 (and the zero ones between): the users,
        # the next uid, the keys with their uids.
        for uid, name in USERS:
            out += tlv(34, struct.pack("<H", uid) + name)
        out += tlv(35, struct.pack("<H", NEXT_UID))
        v = VALUES["keys"]
        for k in range(VALUES["key_count"][0]):
            e = v[k * KEY_SIZE:(k + 1) * KEY_SIZE]
            blen = struct.unpack("<H", e[0:2])[0]
            comment = e[130:171].split(b"\0", 1)[0]
            out += tlv(36, bytes([blen]) + e[2:2 + blen] + bytes([len(comment)]) + comment
                       + b"".join(struct.pack("<H", u) for u in KEY_UIDS[k]))
    if newer:
        for tag, value in NEWER_FIELDS:
            if allowed(tag, sealed):
                out += tlv(tag, value)
    return out


def record3(seq, schema, min_schema, sealed, body, nonce_base):
    stored = len(body) + (28 if sealed else 0)
    aad = struct.pack("<IHHIHHI8sI", MAGIC, 3, 1 if sealed else 0, seq, schema, min_schema,
                      stored, b"fixture", 1764400000)
    assert len(aad) == 32
    if sealed:
        nonce = bytes((nonce_base + i) & 0xFF for i in range(12))
        body = nonce + gcm_seal(TEST_KEY, nonce, aad, body)
    crc = zlib.crc32(aad + body) & 0xFFFFFFFF
    return aad + struct.pack("<I", crc) + body


def main():
    root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    out = os.path.join(root, "tests", "data", "config")
    os.makedirs(out, exist_ok=True)
    for i, length in enumerate(LENGTHS):
        for sealed in (False, True):
            name = "%s-v%02d-%d.bin" % ("sealed" if sealed else "plain", i + 1, length)
            with open(os.path.join(out, name), "wb") as f:
                f.write(record(i, length, sealed))
    with open(os.path.join(out, "plain-v08-2184-junkpad.bin"), "wb") as f:
        f.write(record(7, 2184, False, junk=True))
    n = 2 * len(LENGTHS) + 1
    for sealed in (False, True):
        kind = "sealed" if sealed else "plain"
        files = {
            "f3-s10-%s.bin" % kind: record3(20, 10, 10, sealed, payload(2292, sealed), 0x40),
            "f3-s11-%s.bin" % kind: record3(21, 11, 11, sealed, tlv_payload(sealed), 0x50),
            "f3-s12-%s.bin" % kind: record3(23, 12, 11, sealed,
                                            tlv_payload(sealed, schema=12), 0x70),
            "f3-s13-%s.bin" % kind: record3(24, 13, 13, sealed,
                                            tlv_payload(sealed, schema=13), 0x80),
            "f3-s14-%s.bin" % kind: record3(22, 14, 11, sealed, tlv_payload(sealed, True), 0x60),
        }
        for name, data in files.items():
            with open(os.path.join(out, name), "wb") as f:
                f.write(data)
            n += 1
    print("wrote %d records to %s" % (n, os.path.relpath(out, root)))


if __name__ == "__main__":
    main()
