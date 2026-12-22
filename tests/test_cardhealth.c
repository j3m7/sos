// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/files/cardhealth.c: `sd health`'s dump, the argument's parsing and the vendor decoders,
// against synthetic blocks built from the layouts sdmon (github.com/Ognian/sdmon) publishes:
// each decoder runs only for its signature, says what it was decoded per, and a block of
// another kind (or all 0x00 or 0xFF) decodes to nothing.

#include <stdio.h>
#include <string.h>

#include "files/cardhealth.h"
#include "test.h"

#define CHECK_STR(actual, expected) do {                                                    \
        if (strcmp((actual), (expected)) != 0)                                              \
            fprintf(stderr, "got \"%s\"\n", (actual));                                     \
        CHECK(strcmp((actual), (expected)) == 0);                                           \
    } while (0)

#define MAXLINES 24
typedef struct {
    unsigned n;
    char text[MAXLINES][CARDHEALTH_LINE_MAX];
} lines_t;

static void collect(void *ctx, const char *text) {
    lines_t *l = ctx;
    if (l->n < MAXLINES)
        snprintf(l->text[l->n], CARDHEALTH_LINE_MAX, "%s", text);
    l->n++;
}

// Is `want` one of the lines (a part of one)?
static bool has(const lines_t *l, const char *want) {
    for (unsigned i = 0; i < l->n && i < MAXLINES; i++)
        if (strstr(l->text[i], want))
            return true;
    return false;
}

static void put_le(uint8_t *b, unsigned off, unsigned size, uint64_t v) {
    for (unsigned i = 0; i < size; i++)
        b[off + i] = (uint8_t)(v >> (8 * i));
}

static void put_be(uint8_t *b, unsigned off, unsigned size, uint64_t v) {
    for (unsigned i = 0; i < size; i++)
        b[off + i] = (uint8_t)(v >> (8 * (size - 1 - i)));
}

TEST(the_dump_is_offset_hex_and_ascii) {
    uint8_t b[CARDHEALTH_BLOCK];
    for (unsigned i = 0; i < sizeof b; i++)
        b[i] = (uint8_t)i;
    memcpy(b + 32, "SanDisk health!\x7f", 16);
    char line[CARDHEALTH_LINE_MAX];
    cardhealth_dump_line(b, 0, line, sizeof line);
    CHECK_STR(line, "0000: 00 01 02 03 04 05 06 07 08 09 0a 0b 0c 0d 0e 0f  |................|");
    cardhealth_dump_line(b, 2, line, sizeof line);
    CHECK_STR(line, "0020: 53 61 6e 44 69 73 6b 20 68 65 61 6c 74 68 21 7f  |SanDisk health!.|");
    cardhealth_dump_line(b, 31, line, sizeof line);
    CHECK_STR(line, "01f0: f0 f1 f2 f3 f4 f5 f6 f7 f8 f9 fa fb fc fd fe ff  |................|");
}

TEST(a_blank_block_is_all_zero_or_all_ff) {
    uint8_t b[CARDHEALTH_BLOCK];
    memset(b, 0, sizeof b);
    CHECK(cardhealth_blank(b));
    memset(b, 0xFF, sizeof b);
    CHECK(cardhealth_blank(b));
    b[511] = 0xFE;
    CHECK(!cardhealth_blank(b));
    memset(b, 0, sizeof b);
    b[200] = 1;
    CHECK(!cardhealth_blank(b));
}

TEST(the_argument_is_one_to_eight_hex_digits) {
    uint32_t v = 0;
    CHECK(cardhealth_parse_arg("1", &v) && v == 1);
    CHECK(cardhealth_parse_arg("0x110005fb", &v) && v == 0x110005fbu);
    CHECK(cardhealth_parse_arg("110005FB", &v) && v == 0x110005fbu);
    CHECK(cardhealth_parse_arg("ffffffff", &v) && v == 0xffffffffu);
    CHECK(cardhealth_parse_arg("0x00000001", &v) && v == 1);
    CHECK(!cardhealth_parse_arg("", &v));
    CHECK(!cardhealth_parse_arg("0x", &v));
    CHECK(!cardhealth_parse_arg("123456789", &v));
    CHECK(!cardhealth_parse_arg("12g", &v));
    CHECK(!cardhealth_parse_arg("-1", &v));
    CHECK(!cardhealth_parse_arg(NULL, &v));
}

// sdmon's SanDisk fields: signature 'D' 'S' (or 'W'), made YYMMDD at 2, health status at 8,
// feature revision at 11, generation at 14, power-on count (3 bytes, big endian) at 24, the
// product string (32 bytes) at 49.
static void sandisk_block(uint8_t *b) {
    memset(b, 0, CARDHEALTH_BLOCK);
    b[0] = 0x44;
    b[1] = 0x53;
    memcpy(b + 2, "230514", 6);
    b[8] = 0x07;
    b[11] = 0x02;
    b[14] = 0x03;
    put_be(b, 24, 3, 1234);
    memcpy(b + 49, "SD  SDSDQAF3-016G-I", 19);
}

TEST(a_sandisk_block_is_decoded_by_its_signature) {
    uint8_t b[CARDHEALTH_BLOCK];
    sandisk_block(b);
    lines_t l = {0};
    CHECK_STR(cardhealth_decode(b, collect, &l), "SanDisk");
    CHECK(l.n >= 6);
    CHECK(strstr(l.text[0], "decoded per sdmon; unverified on this card"));
    CHECK(strstr(l.text[0], "SanDisk"));
    CHECK(has(&l, "made (YYMMDD):      230514"));
    CHECK(has(&l, "health status:      7 (percent used"));
    CHECK(has(&l, "feature revision:   0x02"));
    CHECK(has(&l, "generation:         3"));
    CHECK(has(&l, "power-on count:     1234"));
    CHECK(has(&l, "product string:     SD  SDSDQAF3-016G-I"));
    // 'W' is the other signature sdmon takes.
    b[1] = 0x57;
    lines_t w = {0};
    CHECK_STR(cardhealth_decode(b, collect, &w), "SanDisk");
    // Not 'S' or 'W': not SanDisk's.
    b[1] = 0x58;
    lines_t x = {0};
    CHECK(cardhealth_decode(b, collect, &x) == NULL);
    CHECK_EQ(x.n, 0);
}

TEST(a_sandisk_product_string_that_isnt_text_is_shown_safely) {
    uint8_t b[CARDHEALTH_BLOCK];
    sandisk_block(b);
    memset(b + 49, 0xC3, 32);                   // no end, not text
    memcpy(b + 2, "23\x01\x02" "14", 6);
    lines_t l = {0};
    CHECK_STR(cardhealth_decode(b, collect, &l), "SanDisk");
    CHECK(has(&l, "made (YYMMDD):      23??14"));
    CHECK(has(&l, "????????????????????????????????"));
    for (unsigned i = 0; i < l.n && i < MAXLINES; i++)
        CHECK(strlen(l.text[i]) < CARDHEALTH_LINE_MAX - 1);
}

// sdmon's Longsys block (little endian, signature 0x70 0x58).
TEST(a_longsys_block_is_decoded_by_its_signature) {
    uint8_t b[CARDHEALTH_BLOCK];
    memset(b, 0, sizeof b);
    b[0] = 0x70;
    b[1] = 0x58;
    put_le(b, 16, 4, 11);                       // original bad blocks
    put_le(b, 20, 4, 3);                        // added bad blocks
    put_le(b, 32, 4, 480);                      // replace blocks left
    put_le(b, 36, 4, 12345);                    // degree of wear: 12.34 cycles
    put_le(b, 44, 4, 97);                       // remaining life %
    put_le(b, 56, 4, 3 * 1024 + 512);           // physical writes: 3.50 TB
    lines_t l = {0};
    CHECK_STR(cardhealth_decode(b, collect, &l), "Longsys");
    CHECK(strstr(l.text[0], "decoded per sdmon; unverified on this card"));
    CHECK(has(&l, "original bad blocks:  11"));
    CHECK(has(&l, "added bad blocks:     3"));
    CHECK(has(&l, "replace blocks left: 480"));
    CHECK(has(&l, "wear (cycles):        12.34"));
    CHECK(has(&l, "remaining life:       97%"));
    CHECK(has(&l, "written to NAND (TB): 3.50"));
}

// sdmon's Micron block: signature "ME", then bytes 7, 8 and 9.
TEST(a_micron_block_is_decoded_by_its_signature) {
    uint8_t b[CARDHEALTH_BLOCK];
    memset(b, 0, sizeof b);
    b[0] = 0x4d;
    b[1] = 0x45;
    b[7] = 4;
    b[8] = 5;
    b[9] = 6;
    lines_t l = {0};
    CHECK_STR(cardhealth_decode(b, collect, &l), "Micron");
    CHECK(strstr(l.text[0], "decoded per sdmon; unverified on this card"));
    CHECK(has(&l, "percentage step utilization: 4"));
    CHECK(has(&l, "TLC area utilization:        5"));
    CHECK(has(&l, "SLC area utilization:        6"));
}

TEST(any_other_block_decodes_to_nothing) {
    uint8_t b[CARDHEALTH_BLOCK];
    lines_t l = {0};
    memset(b, 0, sizeof b);
    CHECK(cardhealth_decode(b, collect, &l) == NULL);
    memset(b, 0xFF, sizeof b);
    CHECK(cardhealth_decode(b, collect, &l) == NULL);
    for (unsigned i = 0; i < sizeof b; i++)     // a pattern with none of the signatures
        b[i] = (uint8_t)(i * 5 + 1);
    CHECK(b[0] != 0x44 && b[0] != 0x70 && b[0] != 0x4d);
    CHECK(cardhealth_decode(b, collect, &l) == NULL);
    memcpy(b, "Tr", 2);                         // Transcend's: known to sdmon, not decoded here
    CHECK(cardhealth_decode(b, collect, &l) == NULL);
    memcpy(b, "ME", 2);                         // the signature is the first two bytes
    b[0] = 0x45;
    b[1] = 0x4d;
    CHECK(cardhealth_decode(b, collect, &l) == NULL);
    CHECK_EQ(l.n, 0);
}

TEST_MAIN(
    RUN(the_dump_is_offset_hex_and_ascii);
    RUN(a_blank_block_is_all_zero_or_all_ff);
    RUN(the_argument_is_one_to_eight_hex_digits);
    RUN(a_sandisk_block_is_decoded_by_its_signature);
    RUN(a_sandisk_product_string_that_isnt_text_is_shown_safely);
    RUN(a_longsys_block_is_decoded_by_its_signature);
    RUN(a_micron_block_is_decoded_by_its_signature);
    RUN(any_other_block_decodes_to_nothing);
)
