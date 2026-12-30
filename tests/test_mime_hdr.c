// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// apps/mail/proto/mime_hdr.c: RFC 2047 header values, parameters (RFC 2231) and save names.

#include <string.h>

#include "files/path.h"
#include "proto/mime.h"

#include "test.h"

static char out[256];

static const char *dec(const char *in) {
    mime_hdr_decode(in, out, sizeof(out));
    return out;
}

static const char *par(const char *value, const char *name) {
    if (!mime_hdr_param(value, name, out, sizeof(out)))
        return NULL;
    return out;
}

static int str_eq(const char *a, const char *b) {
    return a && !strcmp(a, b);
}

#define STR_EQ(a, b) CHECK(str_eq((a), (b)))

TEST(rfc2047_examples) {
    // RFC 2047 §8.
    STR_EQ(dec("=?US-ASCII?Q?Keith_Moore?= <moore@cs.utk.edu>"), "Keith Moore <moore@cs.utk.edu>");
    STR_EQ(dec("=?ISO-8859-1?Q?Keld_J=F8rn_Simonsen?= <keld@dkuug.dk>"),
           "Keld J\xc3\xb8rn Simonsen <keld@dkuug.dk>");
    STR_EQ(dec("=?ISO-8859-1?Q?Andr=E9?= Pirard <PIRARD@vm1.ulg.ac.be>"),
           "Andr\xc3\xa9 Pirard <PIRARD@vm1.ulg.ac.be>");
    STR_EQ(dec("=?ISO-8859-1?B?SWYgeW91IGNhbiByZWFkIHRoaXMgeW8=?=\r\n"
               "    =?ISO-8859-2?B?dSB1bmRlcnN0YW5kIHRoZSBleGFtcGxlLg==?="),
           "If you can read this you understand the example.");
    STR_EQ(dec("(=?ISO-8859-1?Q?a?=)"), "(a)");
    STR_EQ(dec("(=?ISO-8859-1?Q?a?= b)"), "(a b)");
    STR_EQ(dec("(=?ISO-8859-1?Q?a?= =?ISO-8859-1?Q?b?=)"), "(ab)");
    STR_EQ(dec("(=?ISO-8859-1?Q?a?=  =?ISO-8859-1?Q?b?=)"), "(ab)");
    STR_EQ(dec("(=?ISO-8859-1?Q?a?=\r\n    =?ISO-8859-1?Q?b?=)"), "(ab)");
    STR_EQ(dec("(=?ISO-8859-1?Q?a_b?=)"), "(a b)");
    STR_EQ(dec("(=?ISO-8859-1?Q?a?= =?ISO-8859-2?Q?_b?=)"), "(a b)");
    // RFC 2231 §5: a language in the charset.
    STR_EQ(dec("=?US-ASCII*EN?Q?Keith_Moore?="), "Keith Moore");
    // Lower-case encodings, and words stuck to text (real mailers do it).
    STR_EQ(dec("Re:=?utf-8?q?caf=C3=A9?=!"), "Re:caf\xc3\xa9!");
    STR_EQ(dec("=?utf-8?b?Y2Fmw6kg4oKs?="), "caf\xc3\xa9 \xe2\x82\xac");
    STR_EQ(dec("=?utf-8?q?" "?="), "");
}

TEST(rfc2047_split_char) {
    // U+20AC (E2 82 AC) split across two words in the same charset comes out whole.
    STR_EQ(dec("=?UTF-8?B?4oI=?= =?UTF-8?B?rA==?="), "\xe2\x82\xac");
    STR_EQ(dec("=?utf-8?q?=E2=82?=\r\n =?UTF-8?Q?=AC?= x"), "\xe2\x82\xac x");
    STR_EQ(dec("=?utf-8?q?=E2?==?utf8?q?=82=AC?="), "\xe2\x82\xac");      // utf8: an alias
    // Not adjacent (text between), or another charset: the cut sequence is U+FFFD.
    STR_EQ(dec("=?UTF-8?Q?=E2=82?= - =?UTF-8?Q?=AC?="), "\xef\xbf\xbd - \xef\xbf\xbd");
    STR_EQ(dec("=?UTF-8?Q?=E2=82?= =?ISO-8859-1?Q?=AC?="), "\xef\xbf\xbd\xc2\xac");
}

TEST(rfc2047_not_words) {
    STR_EQ(dec("=?utf-8?x?abc?="), "=?utf-8?x?abc?=");      // no such encoding
    STR_EQ(dec("=?utf-8?q?a b?="), "=?utf-8?q?a b?=");      // a blank inside
    STR_EQ(dec("=??q?abc?="), "=??q?abc?=");                // no charset
    STR_EQ(dec("=?utf-8?q?abc"), "=?utf-8?q?abc");          // not ended
    STR_EQ(dec("a =? b ?= c"), "a =? b ?= c");
    STR_EQ(dec("=?utf-8?q?a=3?="), "a=3");                  // a bad "=" stays as written
    STR_EQ(dec("=?utf-8?q?a=G1?="), "a=G1");
    // 200 bytes is the longest word taken (D9).
    char w[260] = "=?utf-8?q?";
    while (strlen(w) < 198)
        strcat(w, "a");
    strcat(w, "?=");
    CHECK_EQ(strlen(w), 200);
    CHECK_EQ(mime_hdr_decode(w, out, sizeof(out)), 200 - 12);
    char w2[260];
    memcpy(w2, w, 198);
    strcpy(w2 + 198, "a?=");
    CHECK_EQ(mime_hdr_decode(w2, out, sizeof(out)), 201);  // as written
    CHECK(!strncmp(out, "=?utf-8?q?", 10));
}

TEST(rfc2047_charsets) {
    STR_EQ(dec("=?koi8-r?b?8sXT?="), "???");                 // unknown: '?' for 8-bit
    STR_EQ(dec("=?us-ascii?q?a=E9?="), "a?");
    STR_EQ(dec("=?windows-1252?q?=93q=94?="), "\xe2\x80\x9cq\xe2\x80\x9d");
    STR_EQ(dec("=?iso-8859-1?q?=80?="), "\xe2\x82\xac");    // read as Windows-1252 (D5)
    STR_EQ(dec("=?iso-8859-15?q?=A4?="), "\xe2\x82\xac");
    STR_EQ(dec("=?utf-8?q?=FF?="), "\xef\xbf\xbd");
    // Text outside words: Windows-1252, but UTF-8 stays UTF-8.
    STR_EQ(dec("caf\xe9"), "caf\xc3\xa9");
    STR_EQ(dec("caf\xc3\xa9"), "caf\xc3\xa9");
}

TEST(rfc2047_safe) {
    STR_EQ(dec("a\x1b[31mb"), "a.[31mb");
    STR_EQ(dec("=?utf-8?q?=1B]0;x=07?="), ".]0;x.");
    STR_EQ(dec("=?utf-8?b?wps=?="), ".");                   // C1 CSI, U+009B
    STR_EQ(dec("a\tb\r\n c"), "a b  c");                    // line breaks and tabs: blanks
    STR_EQ(dec("=?utf-8?q?a=0D=0Ab=09c=7F?="), "a b c.");
    STR_EQ(dec("a\rb"), "a b");
    STR_EQ(dec(""), "");
    CHECK_EQ(mime_hdr_decode(NULL, out, sizeof(out)), 0);
    CHECK(!out[0]);
}

TEST(rfc2047_cut) {
    char small[8];
    CHECK_EQ(mime_hdr_decode("hello world", small, sizeof(small)), 7);
    STR_EQ(small, "hell...");
    CHECK_EQ(mime_hdr_decode("hello w", small, sizeof(small)), 7);    // fits: not cut
    STR_EQ(small, "hello w");
    // On a UTF-8 boundary.
    CHECK_EQ(mime_hdr_decode("\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9", small, sizeof(small)),
             7);
    STR_EQ(small, "\xc3\xa9\xc3\xa9...");
    CHECK_EQ(mime_hdr_decode("=?utf-8?q?=E2=82=AC=E2=82=AC=E2=82=AC?=", small, sizeof(small)),
             6);
    STR_EQ(small, "\xe2\x82\xac...");
    char one[1];
    CHECK_EQ(mime_hdr_decode("abc", one, 1), 0);
    CHECK(!one[0]);
    char three[3];
    CHECK_EQ(mime_hdr_decode("abcd", three, 3), 2);
    STR_EQ(three, "..");
    // D9: 1 KB per field shown.
    char big[3000], shown[1024];
    memset(big, 'x', sizeof(big) - 1);
    big[sizeof(big) - 1] = '\0';
    CHECK_EQ(mime_hdr_decode(big, shown, sizeof(shown)), 1023);
    CHECK(!strcmp(shown + 1020, "..."));
}

TEST(params) {
    STR_EQ(par("text/plain; charset=us-ascii", "charset"), "us-ascii");
    STR_EQ(par("text/plain;charset=\"UTF-8\"", "CharSet"), "UTF-8");
    STR_EQ(par("text/plain; format=flowed; charset=x; delsp=yes", "charset"), "x");
    STR_EQ(par("attachment; filename=\"a \\\"b\\\" \\\\c.txt\"", "filename"), "a \"b\" \\c.txt");
    STR_EQ(par("attachment; filename=my file.pdf ; size=3", "filename"), "my file.pdf");
    STR_EQ(par("attachment; filename=\"\"", "filename"), "");
    STR_EQ(par("text/plain;\r\n\tcharset=utf-8", "charset"), "utf-8");
    STR_EQ(par("text/plain; charset = utf-8", "charset"), "utf-8");
    STR_EQ(par("x/y; a=\"1;2\"; b=3", "b"), "3");           // ';' inside quotes
    STR_EQ(par("x/y; (a comment) b=3", "b"), "3");
    STR_EQ(par("x/y; junk; =; b=3", "b"), "3");
    STR_EQ(par("x/y; b=1; b=2", "b"), "1");                 // the first counts
    STR_EQ(par("x/y; b*00=z; b=3", "b"), "3");              // a leading zero isn't a piece
    CHECK(!par("text/plain", "charset"));
    CHECK(!par("text/plain; charsetx=1", "charset"));
    CHECK(!par("text/plain; xcharset=1", "charset"));
    CHECK(!par("text/plain; charset", "charset"));
    CHECK(!par("", "charset"));
    CHECK(!mime_hdr_param(NULL, "charset", out, sizeof(out)));
    // A value with RFC 2047 words (as some mailers send names).
    STR_EQ(par("attachment; filename=\"=?UTF-8?B?4oKsLnBkZg==?=\"", "filename"),
           "\xe2\x82\xac.pdf");
    STR_EQ(par("attachment; filename==?iso-8859-1?q?caf=E9?=.txt", "filename"),
           "caf\xc3\xa9.txt");
    // Made safe.
    STR_EQ(par("a; filename=\"x\x1b[2Jy\"", "filename"), "x.[2Jy");
    char small[6];
    CHECK(mime_hdr_param("a; n=abcdefgh", "n", small, sizeof(small)));
    STR_EQ(small, "ab...");
}

TEST(param_raw) {
    char raw[16];
    CHECK(mime_hdr_param_raw("multipart/mixed; boundary=\"=?x?q?a?=\"", "boundary", raw,
                             sizeof(raw)));
    STR_EQ(raw, "=?x?q?a?=");                               // not decoded
    CHECK(mime_hdr_param_raw("m/x; Boundary=\"a\\\"b\x01\xe9\"", "boundary", raw, sizeof(raw)));
    STR_EQ(raw, "a\"b\x01\xe9");                             // escapes only; bytes as written
    CHECK(mime_hdr_param_raw("m/x; (c) b=tok; b=2", "b", raw, sizeof(raw)));
    STR_EQ(raw, "tok");
    CHECK(!mime_hdr_param_raw("m/x; b*=utf-8''x", "b", raw, sizeof(raw)));  // 2231 forms skipped
    CHECK(!mime_hdr_param_raw("m/x; b*0=x", "b", raw, sizeof(raw)));
    CHECK(!mime_hdr_param_raw("m/x", "b", raw, sizeof(raw)));
    CHECK(!mime_hdr_param_raw(NULL, "b", raw, sizeof(raw)));
    CHECK(!mime_hdr_param_raw("m/x; b=0123456789abcdef", "b", raw, sizeof(raw)));  // no cut
    STR_EQ(raw, "");
    CHECK(mime_hdr_param_raw("m/x; b=0123456789abcde", "b", raw, sizeof(raw)));    // 15 fits
    CHECK(!mime_hdr_param_raw("m/x; b=1", "b", raw, 0));
}

static char name[MIME_SAVE_NAME_MAX + 1];

static const char *save(const char *raw, const char *part, const char *type) {
    memset(name, 'Z', sizeof(name));
    mime_save_name(raw, part, type, name);
    CHECK(memchr(name, '\0', sizeof(name)) != NULL);
    CHECK(strlen(name) <= MIME_SAVE_NAME_MAX);
    CHECK(path_remote_name_check(name) == NULL);
    CHECK(!strchr(name, '/') && !strchr(name, '\\'));
    CHECK(name[0] != '.' && name[0] != ' ');
    return name;
}

TEST(params_rfc2231) {
    // RFC 2231 §3, §4, §4.1.
    STR_EQ(par("message/external-body; access-type=URL;\r\n"
               " URL*0=\"ftp://\";\r\n URL*1=\"cs.utk.edu/pub/moore/bulk-mailer/bulk-mailer.tar\"",
               "url"),
           "ftp://cs.utk.edu/pub/moore/bulk-mailer/bulk-mailer.tar");
    STR_EQ(par("application/x-stuff;\r\n title*=us-ascii'en-us'This%20is%20%2A%2A%2Afun%2A%2A%2A",
               "title"),
           "This is ***fun***");
    STR_EQ(par("application/x-stuff;\r\n title*0*=us-ascii'en'This%20is%20even%20more%20;\r\n"
               " title*1*=%2A%2A%2Afun%2A%2A%2A%20;\r\n title*2=\"isn't it!\"", "title"),
           "This is even more ***fun*** isn't it!");
    // Pieces in any order; a UTF-8 character split across pieces comes out whole.
    STR_EQ(par("a; n*2=c; n*0*=utf-8''%E2%82; n*1*=%AC", "n"), "\xe2\x82\xac" "c");
    // Up to the first missing piece; 16 pieces at most.
    STR_EQ(par("a; n*0=a; n*2=c", "n"), "a");
    char v[600] = "a";
    for (int k = 0; k < 17; k++)
        snprintf(v + strlen(v), sizeof(v) - strlen(v), "; n*%d=%c", k, 'a' + k);
    STR_EQ(par(v, "n"), "abcdefghijklmnop");
    // Each of the 16 can be encoded. What the name says of a place, a NUL or a hidden file is left out of the name to save.
    static const char pieces[] = "a; n*0*=utf-8''a; n*1*=b; n*2*=c; n*3*=d; n*4*=e; n*5*=f; n*6*=g; n*7*=h; n*8*=%2E%2E; n*9*=%2Fetc;"
                                 " n*10*=%00; n*11*=%2F%2E%2E; n*12*=%2Fpass; n*13*=w%64; n*14*=%2Et; n*15*=%78t";
    STR_EQ(par(pieces, "n"), "abcdefgh../etc./../passwd.txt");
    STR_EQ(save(par(pieces, "n"), "2", NULL), "passwd.txt");
    STR_EQ(save(par("a; n*0*=utf-8''a; n*1=b; n*2=c; n*3=d; n*4=e; n*5=f; n*6=g; n*7=h; n*8*=%2F%2E%2E; n*9*=%2F%2E%2E%2F", "n"), "2", NULL),
           "part-2.bin");
    // Charsets.
    STR_EQ(par("a; filename*=UTF-8''%E2%82%AC.pdf", "filename"), "\xe2\x82\xac.pdf");
    STR_EQ(par("a; filename*=iso-8859-1'fr'caf%E9", "filename"), "caf\xc3\xa9");
    STR_EQ(par("a; filename*=''plain", "filename"), "plain");
    STR_EQ(par("a; filename*=noquotes%41", "filename"), "noquotesA");
    STR_EQ(par("a; filename*=utf-8''bad%zz%4", "filename"), "bad%zz%4");
    STR_EQ(par("a; filename*=utf-8''%FF", "filename"), "\xef\xbf\xbd");
    STR_EQ(par("a; filename*=utf-8''%1B%5B2J", "filename"), ".[2J");
    STR_EQ(par("a; filename*=utf-8''a%0D%0Ab", "filename"), "a b");
    // The 2231 form wins over the plain one, in either order.
    STR_EQ(par("a; filename=\"old.txt\"; filename*=UTF-8''new.txt", "filename"), "new.txt");
    STR_EQ(par("a; filename*=UTF-8''new.txt; filename=\"old.txt\"", "filename"), "new.txt");
    STR_EQ(par("a; filename*0=\"pie\"; filename=\"old.txt\"; filename*1=ces", "filename"),
           "pieces");
}

TEST(token) {
    char t[64];
    CHECK_EQ(mime_hdr_token("  Text/PLAIN ; charset=x", t, sizeof(t)), 10);
    STR_EQ(t, "text/plain");
    CHECK_EQ(mime_hdr_token("attachment;filename=x", t, sizeof(t)), 10);
    STR_EQ(t, "attachment");
    CHECK_EQ(mime_hdr_token("\r\n\tbase64", t, sizeof(t)), 6);
    CHECK_EQ(mime_hdr_token("", t, sizeof(t)), 0);
    CHECK_EQ(mime_hdr_token(";x", t, sizeof(t)), 0);
    CHECK_EQ(mime_hdr_token(NULL, t, sizeof(t)), 0);
    CHECK_EQ(mime_hdr_token("text/plain", t, 5), 4);
    STR_EQ(t, "text");
    CHECK_EQ(mime_hdr_token("te\x01xt", t, sizeof(t)), 2);
    CHECK_EQ(mime_hdr_token("te\xc3\xa9", t, sizeof(t)), 2);
}

TEST(save_names) {
    STR_EQ(save("report.pdf", "2", "application/pdf"), "report.pdf");
    STR_EQ(save("\xe2\x82\xac uro.pdf", "2", NULL), "\xe2\x82\xac uro.pdf");
    // Paths: the last component only.
    STR_EQ(save("../../sys/x", "2", NULL), "x");
    STR_EQ(save("C:\\a\\b", "2", NULL), "b");
    STR_EQ(save("/etc/passwd", "2", NULL), "passwd");
    STR_EQ(save("..\\..\\var/conf\\x.", "2", NULL), "x");
    STR_EQ(save("dir/", "3", "image/png"), "part-3.png");
    // Hidden, dots and blanks.
    STR_EQ(save(".ssh", "2", NULL), "ssh");
    STR_EQ(save("..", "2", NULL), "part-2.bin");
    STR_EQ(save("...", "1.2", "application/pdf"), "part-1-2.pdf");
    STR_EQ(save(" . a b . . ", "2", NULL), "a b");
    STR_EQ(save("    ", "2", "text/plain"), "part-2.txt");
    // Controls and DEL. The characters FAT refused are a name's bytes (#1426).
    STR_EQ(save("a\x01" "b\x7f.txt", "2", NULL), "a_b_.txt");
    STR_EQ(save("a*b?c<d>e|f\"g:h.txt", "2", NULL), "a*b?c<d>e|f\"g:h.txt");
    STR_EQ(save("\x1b[2J", "2", NULL), "_[2J");
    STR_EQ(save("a\tb\nc", "2", NULL), "a_b_c");
    // The card has no device names: con.txt is a file like any other.
    STR_EQ(save("con.txt", "2", NULL), "con.txt");
    STR_EQ(save("NUL", "2", NULL), "NUL");
    // Invalid UTF-8, overlong forms, surrogates and C1 controls: '_' for each byte.
    STR_EQ(save("a\xff\xfe" "b.txt", "2", NULL), "a__b.txt");
    STR_EQ(save("\xc0\xaf" "x", "2", NULL), "__x");
    STR_EQ(save("\xc2\x85" "x", "2", NULL), "__x");
    STR_EQ(save("\xed\xa0\x80" "x", "2", NULL), "___x");
    STR_EQ(save("x\xe2\x82", "2", NULL), "x__");
    STR_EQ(save("\xf4\x90\x80\x80", "2", NULL), "____");
    // Fallbacks.
    STR_EQ(save(NULL, "1", "text/plain"), "part-1.txt");
    STR_EQ(save("", "2.1", "TEXT/HTML"), "part-2-1.html");
    STR_EQ(save(NULL, "3", "message/rfc822"), "part-3.eml");
    STR_EQ(save(NULL, "3", "application/x-unknown"), "part-3.bin");
    STR_EQ(save(NULL, "3", NULL), "part-3.bin");
    STR_EQ(save(NULL, NULL, NULL), "part.bin");
    STR_EQ(save(NULL, "../1/x", "image/jpeg"), "part---1.jpg");
}

// #529 (F025): a character the terminal shows as '.' and the line editor won't take becomes one
// '_' in the saved name: "invoice<U+202E>fdp.exe" can't pass for "invoice.exe.pdf", and the name
// can be typed. Accented and CJK names stay as they are.
TEST(save_names_without_hidden_characters) {
    STR_EQ(save("invoice\xe2\x80\xae" "fdp.exe", "2", NULL), "invoice_fdp.exe");    // U+202E
    STR_EQ(save("a\xe2\x80\x8b" "b.txt", "2", NULL), "a_b.txt");                    // U+200B
    STR_EQ(save("caf\xc3\xa9.txt", "2", NULL), "caf\xc3\xa9.txt");
    STR_EQ(save("\xe6\x97\xa5\xe6\x9c\xac.pdf", "2", NULL), "\xe6\x97\xa5\xe6\x9c\xac.pdf");
}

TEST(save_names_long) {
    char raw[400];
    // 300 bytes: cut to 100, the extension kept.
    memset(raw, 'a', 296);
    strcpy(raw + 296, ".pdf");
    CHECK_EQ(strlen(save(raw, "2", NULL)), 100);
    CHECK(!strcmp(name + 96, ".pdf") && name[95] == 'a');
    // Cut on a UTF-8 boundary.
    for (int i = 0; i < 150; i++)
        memcpy(raw + 2 * i, "\xc3\xa9", 2);
    strcpy(raw + 300, ".jpeg");
    save(raw, "2", NULL);
    CHECK_EQ(strlen(name), 99);                 // 47 of them, then the extension
    CHECK(!strcmp(name + 94, ".jpeg"));
    // A long extension isn't one: the name is cut, and a cut ending in a dot loses it.
    memset(raw, 'a', 99);
    raw[99] = '.';
    memset(raw + 100, 'b', 20);
    raw[120] = '\0';
    CHECK_EQ(strlen(save(raw, "2", NULL)), 99);
    CHECK(!strchr(name, '.'));
    // Exactly 100 bytes stays.
    memset(raw, 'c', 100);
    raw[100] = '\0';
    CHECK_EQ(strlen(save(raw, "2", NULL)), 100);
    // A long name of invalid bytes.
    memset(raw, 0xff, 300);
    raw[300] = '\0';
    CHECK_EQ(strlen(save(raw, "2", NULL)), 100);
    CHECK(name[0] == '_');
}

TEST_MAIN(
    RUN(rfc2047_examples);
    RUN(rfc2047_split_char);
    RUN(rfc2047_not_words);
    RUN(rfc2047_charsets);
    RUN(rfc2047_safe);
    RUN(rfc2047_cut);
    RUN(params);
    RUN(params_rfc2231);
    RUN(param_raw);
    RUN(token);
    RUN(save_names);
    RUN(save_names_long);
    RUN(save_names_without_hidden_characters);
)
