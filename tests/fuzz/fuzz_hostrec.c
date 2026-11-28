// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/ssh/hostkey_record.c: the SSH host key's record, read back from a flash page. On an open
// board anyone with USB access can write that page, so its contents are untrusted (the same
// kind of input as fuzz_config's record).
//
// Input: a selector byte, then the page. Random bytes would almost never make a record, so the
// selector can put a valid magic, a version and a length in range, and a right check over a
// plain key into the header; the rest of the page is the input's. A fake sealer stands in for
// AES-GCM (the cryptography isn't what is tested here): it checks that the blob it is given
// lies inside the page and "opens" it when the selector says so. Then:
//   - hostrec_kind() and hostrec_open() must stay inside the page and the key buffer (both are
//     allocated at their exact size, so ASan sees one byte over);
//   - an opened key has a length in range and nothing after it; a refused one leaves the
//     buffer zeroed; refuse_plain refuses every plain record;
//   - an opened key seals into a record that opens to the same key.

#include <stdlib.h>
#include <string.h>

#include "ssh/hostkey_record.h"

#include "fuzz.h"

// The page the fake sealer may read, and whether its open succeeds.
static const uint8_t *page_lo, *page_hi;
static bool open_ok;

static bool fake_seal(void *ctx, const uint8_t *aad, size_t aad_len, const uint8_t *plain,
                      size_t len, uint8_t *out) {
    (void)ctx; (void)aad; (void)aad_len;
    memset(out, 0x5a, SEALER_NONCE_LEN);
    memcpy(out + SEALER_NONCE_LEN, plain, len);
    memset(out + SEALER_NONCE_LEN + len, 0xa5, SEALER_TAG_LEN);
    return true;
}

static bool fake_open(void *ctx, const uint8_t *aad, size_t aad_len, const uint8_t *sealed,
                      size_t sealed_len, uint8_t *plain) {
    (void)ctx;
    if (aad < page_lo || aad + aad_len > page_hi || sealed < page_lo ||
        sealed_len < SEALER_OVERHEAD || sealed + sealed_len > page_hi)
        abort();                                    // a length taken from the page unchecked
    size_t len = sealed_len - SEALER_OVERHEAD;
    if (!open_ok) {
        memset(plain, 0, len);
        return false;
    }
    memcpy(plain, sealed + SEALER_NONCE_LEN, len);
    return true;
}

static const sealer_t sealer = {fake_seal, fake_open, NULL};

static void put_le32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

static uint32_t fnv1a(const uint8_t *p, uint32_t n) {
    uint32_t h = 2166136261u;
    while (n--) {
        h ^= *p++;
        h *= 16777619u;
    }
    return h;
}

// Selector: bit 0 a valid magic; bits 1-2 the version (as is, 1, 2, 3); bit 3 a length in
// range for that version (from the page's own length byte); bit 4 the plain check right;
// bit 5 the sealer opens; bit 6 refuse_plain; bit 7 open with no sealer.
static void build_page(uint8_t *page, uint8_t sel) {
    if (sel & 0x01)
        put_le32(page, 0x4b534f53u);                // "SOSK"
    unsigned version = (sel >> 1) & 3;
    if (version)
        put_le32(page + 4, version);
    if (sel & 0x08) {
        uint32_t max = version == 1 ? HOSTREC_PAGE - 16 : HOSTREC_MAX_KEY;
        put_le32(page + 8, 1 + page[8] % max);      // 1 .. max
    }
    if (sel & 0x10) {
        uint32_t n = page[8] | (uint32_t)page[9] << 8 | (uint32_t)page[10] << 16 |
                     (uint32_t)page[11] << 24;
        if (n <= HOSTREC_PAGE - 16)
            put_le32(page + 12, fnv1a(page + 16, n));
    }
}

static bool all_zero(const uint8_t *p, size_t n) {
    for (size_t i = 0; i < n; i++)
        if (p[i])
            return false;
    return true;
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    uint8_t sel = fuzz_byte(&data, &size);
    uint8_t *page = malloc(HOSTREC_PAGE), *der = malloc(HOSTREC_PAGE);
    uint8_t *again = malloc(HOSTREC_PAGE), *der2 = malloc(HOSTREC_PAGE);
    if (!page || !der || !again || !der2)
        abort();
    memset(page, 0xff, HOSTREC_PAGE);               // erased flash past the input
    memcpy(page, data, size < HOSTREC_PAGE ? size : HOSTREC_PAGE);
    build_page(page, sel);
    page_lo = page;
    page_hi = page + HOSTREC_PAGE;
    open_ok = sel & 0x20;
    bool refuse_plain = sel & 0x40;
    const sealer_t *s = (sel & 0x80) ? NULL : &sealer;

    int kind = hostrec_kind(page);
    if (kind < HOSTREC_NONE || kind > HOSTREC_SEALED_OLD)
        abort();
    for (int k = HOSTREC_NONE; k <= HOSTREC_SEALED_OLD + 1; k++)
        for (unsigned b = 0; b < 16; b++)
            if (hostrec_decide(k, b & 1, b & 2, b & 4) > HOSTKEY_NONE_NO_OWNER)
                abort();

    memset(der, 0xee, HOSTREC_PAGE);                // so "zeroed" means something
    uint32_t len = 12345;
    bool ok = hostrec_open(page, s, refuse_plain, der, &len);
    if (!ok) {
        if (len != 0 || !all_zero(der, HOSTREC_PAGE))
            abort();
        goto out;
    }
    if (kind == HOSTREC_NONE || (kind == HOSTREC_PLAIN && refuse_plain) ||
        (kind != HOSTREC_PLAIN && (!s || !open_ok)))
        abort();                                    // opened what it shouldn't have
    if (len == 0 || len > (kind == HOSTREC_PLAIN ? HOSTREC_PAGE - 16u : (uint32_t)HOSTREC_MAX_KEY) ||
        !all_zero(der + len, HOSTREC_PAGE - len))
        abort();

    // What opened seals again and opens to the same key (a plain key longer than a sealed
    // record holds is refused, as hostkey.c then makes a new key).
    page_lo = again;
    page_hi = again + HOSTREC_PAGE;
    open_ok = true;
    if (!hostrec_seal(again, &sealer, der, len)) {
        if (len <= HOSTREC_MAX_KEY || !all_zero(again, HOSTREC_PAGE))
            abort();
        goto out;
    }
    uint32_t len2 = 0;
    if (hostrec_kind(again) != HOSTREC_SEALED || !hostrec_open(again, &sealer, true, der2, &len2) ||
        len2 != len || memcmp(der, der2, len))
        abort();
out:
    free(page);
    free(der);
    free(again);
    free(der2);
    return 0;
}
