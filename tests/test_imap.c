// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// apps/mail/proto/imap_parse.c, imap_cmd.c and mutf7.c: IMAP responses as servers send them (forms
// seen from Gmail, Fastmail, iCloud, Yahoo, Zoho, GMX and Posteo in email phase 0, #342), the
// command builder and folder-name encoding (docs/design/email.md §3.1, §6; #374).

#include <stdio.h>
#include <string.h>

#include "proto/imap.h"
#include "proto/mutf7.h"

#include "test.h"

// --- a transcript of the parser's calls ----------------------------------------------------------

static char tr[16384];
static size_t tr_len;

// Append "a b c\n" (empty parts left out) to the transcript.
static void say(const char *a, const char *b, const char *c) {
    int k = snprintf(tr + tr_len, sizeof(tr) - tr_len, "%s%s%s%s%s\n", a, *b ? " " : "", b,
                     *c ? " " : "", c);
    if (k > 0 && (size_t)k < sizeof(tr) - tr_len)
        tr_len += (size_t)k;
}

static const char *st_name(imap_status_t st) {
    static const char *const n[] = {"OK", "NO", "BAD", "BYE", "PREAUTH"};
    return n[st];
}

static void on_status(void *ctx, const char *tag, imap_status_t st, const char *code,
                      bool code_cut, const char *text) {
    (void)ctx;
    char t[32];
    snprintf(t, sizeof(t), "%s %s", *tag ? tag : "*", st_name(st));
    char line[600];
    snprintf(line, sizeof(line), "status %s [%s%s] %s", t, code, code_cut ? "..." : "", text);
    say(line, "", "");
}

static void on_cont(void *ctx, const char *text) {
    (void)ctx;
    char line[300];
    snprintf(line, sizeof(line), "cont %s", text);
    say(line, "", "");
}

static void on_cap(void *ctx, const char *cap) {
    (void)ctx;
    say("cap", cap, "");
}

static void on_number(void *ctx, uint32_t n, const char *what) {
    (void)ctx;
    char num[16];
    snprintf(num, sizeof(num), "%u", (unsigned)n);
    say(what, num, "");
}

static void on_list(void *ctx, unsigned attrs, char delim, const char *name, size_t name_len,
                    bool cut) {
    (void)ctx;
    char a[64], d[4], nm[300];
    snprintf(a, sizeof(a), "%x", attrs);
    snprintf(d, sizeof(d), "%c", delim ? delim : '0');
    snprintf(nm, sizeof(nm), "%.*s%s", (int)name_len, name, cut ? "..." : "");
    char line[400];
    snprintf(line, sizeof(line), "list %s %s %s", a, d, nm);
    say(line, "", "");
}

static void on_search(void *ctx, uint32_t n) {
    (void)ctx;
    char num[16];
    snprintf(num, sizeof(num), "%u", (unsigned)n);
    say("search", num, "");
}

static void on_status_item(void *ctx, const char *mailbox, const char *item, uint64_t value) {
    (void)ctx;
    char v[24];
    snprintf(v, sizeof(v), "%llu", (unsigned long long)value);
    char line[600];
    snprintf(line, sizeof(line), "statusitem %s %s %s", mailbox, item, v);
    say(line, "", "");
}

static void on_error(void *ctx, const char *what) {
    (void)ctx;
    say("error", what, "");
}

static void on_fetch(void *ctx, const imap_fetch_t *f) {
    (void)ctx;
    char line[1400];
    int k = snprintf(line, sizeof(line), "fetch %u", (unsigned)f->seq);
    if (f->has_uid)
        k += snprintf(line + k, sizeof(line) - (size_t)k, " uid=%u", (unsigned)f->uid);
    if (f->has_flags)
        k += snprintf(line + k, sizeof(line) - (size_t)k, " flags=%x+%u", f->flags, f->keywords);
    if (f->has_size)
        k += snprintf(line + k, sizeof(line) - (size_t)k, " size=%u", (unsigned)f->size);
    if (f->has_modseq)
        k += snprintf(line + k, sizeof(line) - (size_t)k, " modseq=%llu",
                      (unsigned long long)f->modseq);
    if (f->has_date)
        k += snprintf(line + k, sizeof(line) - (size_t)k, " date=%s", f->internaldate);
    if (f->has_envelope)
        snprintf(line + k, sizeof(line) - (size_t)k, " env=[%s|%s|%s|%s %u|%u|%s|%s]",
                 f->env.date, f->env.subject, f->env.from, f->env.to, f->env.to_count,
                 f->env.cc_count, f->env.message_id, f->env.in_reply_to);
    say(line, "", "");
}

static void on_part(void *ctx, uint32_t seq, const imap_part_t *pt) {
    (void)ctx;
    char line[600];
    snprintf(line, sizeof(line), "part %u %s %s/%s cs=%s enc=%s size=%u name=%s disp=%s",
             (unsigned)seq, pt->section, pt->type, pt->subtype, pt->charset, pt->encoding,
             (unsigned)pt->size, pt->name, pt->disposition);
    say(line, "", "");
}

// Body data is gathered and shown whole when done: how it was split mustn't matter.
static char body_buf[4096];
static size_t body_len;

static void on_body(void *ctx, uint32_t seq, const char *section, const uint8_t *data, size_t n,
                    bool done) {
    (void)ctx;
    if (n && body_len + n <= sizeof(body_buf)) {
        memcpy(body_buf + body_len, data, n);
        body_len += n;
    }
    if (done) {
        char line[4400];
        snprintf(line, sizeof(line), "body %u %s [%.*s]", (unsigned)seq, section, (int)body_len,
                 body_buf);
        say(line, "", "");
        body_len = 0;
    }
}

static const imap_handler_t handler = {
    .status = on_status, .cont = on_cont, .capability = on_cap, .number = on_number,
    .list = on_list, .search = on_search, .status_item = on_status_item, .error = on_error,
    .fetch = on_fetch, .part = on_part, .body = on_body,
};

static imap_parser_t parser;

// Parse `in` whole; the transcript.
static const char *parse(const char *in) {
    tr_len = 0;
    tr[0] = '\0';
    imap_init(&parser, &handler, NULL);
    imap_feed(&parser, (const uint8_t *)in, strlen(in));
    return tr;
}

static bool same(const char *in, const char *want) {
    const char *got = parse(in);
    if (strcmp(got, want) != 0) {
        fprintf(stderr, "  input %s\n  got:\n%s  want:\n%s", in, got, want);
        return false;
    }
    return true;
}

// --- a hold (#439): a handler stops the parser right after the response it is handling -----------

static void hold_on_fetch(void *ctx, const imap_fetch_t *f) {
    on_fetch(ctx, f);
    imap_hold(&parser);
}

TEST(a_hold_stops_after_the_response) {
    static const imap_handler_t holding = {
        .status = on_status, .fetch = hold_on_fetch, .body = on_body,
    };
    const char *in = "* 1 FETCH (UID 7 BODY[] {3}\r\nabc)\r\n"
                     "* 2 FETCH (BODY[] {2}\r\nde UID 9)\r\n"
                     "a1 OK done\r\n";
    size_t n = strlen(in), first = strlen("* 1 FETCH (UID 7 BODY[] {3}\r\nabc)\r\n");
    tr_len = 0;
    tr[0] = '\0';
    imap_init(&parser, &holding, NULL);
    size_t used = imap_feed_some(&parser, (const uint8_t *)in, n);
    CHECK_EQ(used, first);                              // right after the first one's CRLF
    CHECK(strstr(tr, "uid=7") && !strstr(tr, "uid=9") && !strstr(tr, "OK"));
    CHECK_EQ(imap_feed_some(&parser, (const uint8_t *)in + used, n - used), 0);    // still held
    parser.hold = false;
    size_t more = imap_feed_some(&parser, (const uint8_t *)in + used, n - used);
    CHECK(more > 0 && used + more < n);                 // the second one, then held again
    CHECK(strstr(tr, "body 2 BODY[] [de]") && strstr(tr, "uid=9") && !strstr(tr, "OK"));
    parser.hold = false;
    CHECK_EQ(imap_feed_some(&parser, (const uint8_t *)in + used + more, n - used - more),
             n - used - more);
    CHECK(strstr(tr, "a1 OK"));
    CHECK(!imap_failed(&parser));
    // imap_feed() itself ignores a hold: everything in one call.
    tr_len = 0;
    tr[0] = '\0';
    imap_init(&parser, &holding, NULL);
    CHECK(imap_feed(&parser, (const uint8_t *)in, n));
    CHECK(strstr(tr, "uid=9") && strstr(tr, "a1 OK"));
}

// --- responses -----------------------------------------------------------------------------------

TEST(greeting_and_tagged_status) {
    CHECK(same("* OK [CAPABILITY IMAP4rev1 SASL-IR AUTH=PLAIN] Dovecot ready.\r\n",
               "status * OK [CAPABILITY IMAP4rev1 SASL-IR AUTH=PLAIN] Dovecot ready.\n"));
    CHECK(same("a1 OK Thats all she wrote! 41be03b00d\r\n",
               "status a1 OK [] Thats all she wrote! 41be03b00d\n"));
    CHECK(same("a4 OK [READ-ONLY] INBOX selected. (Success)\r\n",
               "status a4 OK [READ-ONLY] INBOX selected. (Success)\n"));
    CHECK(same("a2 NO [AUTHENTICATIONFAILED] Invalid credentials (Failure)\r\n",
               "status a2 NO [AUTHENTICATIONFAILED] Invalid credentials (Failure)\n"));
    CHECK(same("a9 bad Unknown command\r\n", "status a9 BAD [] Unknown command\n"));
    CHECK(same("* BYE LOGOUT Requested\r\n", "status * BYE [] LOGOUT Requested\n"));
    CHECK(same("* PREAUTH\r\n", "status * PREAUTH [] \n"));
    CHECK(same("a3 OK\r\n", "status a3 OK [] \n"));
}

TEST(response_codes_and_their_numbers) {
    CHECK(same("* OK [UIDVALIDITY 626565732] UIDs valid.\r\n",
               "status * OK [UIDVALIDITY 626565732] UIDs valid.\n"));
    uint32_t v;
    CHECK(imap_code_number("UIDVALIDITY 626565732", "UIDVALIDITY", &v));
    CHECK_EQ(v, 626565732);
    CHECK(imap_code_number("uidnext 39131", "UIDNEXT", &v));
    CHECK_EQ(v, 39131);
    CHECK(!imap_code_number("UIDNEXT x", "UIDNEXT", &v));
    CHECK(!imap_code_number("UIDNEXT 4294967296", "UIDNEXT", &v));
    CHECK(!imap_code_number("UIDNEXTX 1", "UIDNEXT", &v));
    const char *args;
    CHECK(imap_code_is("PERMANENTFLAGS (\\Seen \\*)", "PERMANENTFLAGS", &args));
    CHECK(!strcmp(args, "(\\Seen \\*)"));
    CHECK(imap_code_is("READ-ONLY", "READ-ONLY", &args));
    CHECK(!strcmp(args, ""));
    CHECK(same("* OK [PERMANENTFLAGS ()] Flags permitted.\r\n",
               "status * OK [PERMANENTFLAGS ()] Flags permitted.\n"));
}

TEST(continuation) {
    CHECK(same("+ \r\n", "cont \n"));
    CHECK(same("+\r\n", "cont \n"));
    CHECK(same("+ idling\r\n", "cont idling\n"));
}

TEST(capabilities) {
    CHECK(same("* CAPABILITY IMAP4rev1 UNSELECT IDLE literal+ AUTH=PLAIN\r\n",
               "cap IMAP4REV1\ncap UNSELECT\ncap IDLE\ncap LITERAL+\ncap AUTH=PLAIN\n"));
}

TEST(numbers) {
    CHECK(same("* 24019 EXISTS\r\n* 0 RECENT\r\n* 3 expunge\r\n",
               "EXISTS 24019\nRECENT 0\nEXPUNGE 3\n"));
    CHECK(same("* 4294967296 EXISTS\r\n", "error a message number that isn't one\n"));
    CHECK(same("* 12ab EXISTS\r\n", "error a message number that isn't one\n"));
}

TEST(list_responses) {
    CHECK(same("* LIST (\\HasNoChildren) \"/\" \"INBOX\"\r\n", "list 8 / INBOX\n"));
    CHECK(same("* LIST (\\HasChildren \\Noselect) \"/\" \"[Gmail]\"\r\n", "list 5 / [Gmail]\n"));
    CHECK(same("* LIST (\\All \\HasNoChildren) \"/\" \"[Gmail]/All Mail\"\r\n",
               "list 28 / [Gmail]/All Mail\n"));
    CHECK(same("* LIST (\\Sent) \".\" Sent\r\n", "list 400 . Sent\n"));
    CHECK(same("* LIST () NIL \"Notes\"\r\n", "list 0 0 Notes\n"));
    CHECK(same("* LSUB (\\Junk) \"/\" {4}\r\nSpam\r\n", "list 200 / Spam\n"));
    CHECK(same("* LIST (\\Drafts) \"/\" \"Entw&APw-rfe\"\r\n", "list 80 / Entw&APw-rfe\n"));
    CHECK(same("* LIST (\\HasNoChildren) \"/\"\r\n", "error a LIST response cut short\n"));
    CHECK(same("* LIST \\Sent \"/\" x\r\n", "error LIST attributes that aren't a list\n"));
    CHECK(same("* LIST () \"//\" x\r\n", "error a LIST delimiter that isn't one character\n"));
}

TEST(search_and_status) {
    CHECK(same("* SEARCH 2 84 882\r\n", "search 2\nsearch 84\nsearch 882\n"));
    CHECK(same("* SEARCH\r\n", ""));
    CHECK(same("* SEARCH 1 (MODSEQ 917162500)\r\n", "search 1\n"));
    CHECK(same("* SEARCH 1 x\r\n", "search 1\nerror a SEARCH result that isn't a number\n"));
    CHECK(same("* STATUS INBOX (MESSAGES 231 UIDNEXT 44292 HIGHESTMODSEQ 18446744073709551615)\r\n",
               "statusitem INBOX MESSAGES 231\nstatusitem INBOX UIDNEXT 44292\n"
               "statusitem INBOX HIGHESTMODSEQ 18446744073709551615\n"));
    CHECK(same("* STATUS \"My Folder\" (UNSEEN 3)\r\n", "statusitem My Folder UNSEEN 3\n"));
    CHECK(same("* STATUS x (UNSEEN y)\r\n", "error a STATUS value that isn't a number\n"));
}

// Responses this parser doesn't read are skipped whole; a literal's bytes (CR LF, parentheses,
// quotes) never look like the next response, in a skipped response or in a body section.
TEST(literals_never_look_like_the_next_response) {
    CHECK(same("* FLAGS (\\Answered \\Flagged $Forwarded)\r\n* ID NIL\r\na1 OK done\r\n",
               "status a1 OK [] done\n"));
    CHECK(same("* ID (\"name\" {9}\r\na2 OK x\r\n)\r\na1 OK done\r\n",
               "status a1 OK [] done\n"));
    CHECK(same("* 1 FETCH (BODY[] {15}\r\nab)c\r\na2 OK x\r\n UID 7)\r\na1 OK done\r\n",
               "body 1 BODY[] [ab)c\r\na2 OK x\r\n]\nfetch 1 uid=7\nstatus a1 OK [] done\n"));
    CHECK(same("* 2 FETCH (BODY[HEADER.FIELDS (SUBJECT FROM)] {0}\r\n)\r\na1 OK y\r\n",
               "body 2 BODY[HEADER.FIELDS (SUBJECT FROM)] []\nfetch 2\nstatus a1 OK [] y\n"));
    CHECK(same("* 3 FETCH (BINARY[1] ~{3}\r\n\x01\x02\x03)\r\na1 OK z\r\n",
               "body 3 BINARY[1] [\x01\x02\x03]\nfetch 3\nstatus a1 OK [] z\n"));
}

// --- FETCH (phase 1b) ----------------------------------------------------------------------------

TEST(fetch_envelope_as_gmail_sends_it) {
    CHECK(same("* 24019 FETCH (UID 39130 RFC822.SIZE 12312 ENVELOPE (\"Sun, 29 Nov 2026 16:13:08 "
               "GMT\" \"Security alert\" ((\"Google\" NIL \"no-reply\" \"accounts.google.com\")) "
               "((\"Google\" NIL \"no-reply\" \"accounts.google.com\")) ((\"Google\" NIL "
               "\"no-reply\" \"accounts.google.com\")) ((NIL NIL \"someone\" \"example.com\")) NIL NIL "
               "NIL \"<abc@mail.gmail.com>\"))\r\n",
               "fetch 24019 uid=39130 size=12312 env=[Sun, 29 Nov 2026 16:13:08 GMT|Security "
               "alert|Google <no-reply@accounts.google.com>|someone@example.com 1|0|"
               "<abc@mail.gmail.com>|]\n"));
}

TEST(fetch_envelope_details) {
    // Several recipients and Cc, a group (counted out), a literal subject, In-Reply-To.
    CHECK(same("* 7 FETCH (ENVELOPE (NIL {9}\r\nRe: (hi)\" ((NIL NIL \"a\" \"x.org\")) NIL NIL "
               "((NIL NIL \"team\" NIL)(\"B\" NIL \"b\" \"y.org\")(NIL NIL \"c\" \"y.org\")(NIL NIL NIL NIL)) "
               "((NIL NIL \"d\" \"z.org\")) NIL \"<p@x>\" \"<q@x>\"))\r\n",
               "fetch 7 env=[|Re: (hi)\"|a@x.org|B <b@y.org> 2|1|<q@x>|<p@x>]\n"));
}

TEST(fetch_flags_uid_modseq_date) {
    CHECK(same("* 3 FETCH (FLAGS (\\Seen \\Answered $Forwarded \\Recent) UID 7 MODSEQ (12345) "
               "INTERNALDATE \"29-Nov-2026 16:13:08 +0000\")\r\n",
               "fetch 3 uid=7 flags=23+1 modseq=12345 date=29-Nov-2026 16:13:08 +0000\n"));
    CHECK(same("* 4 FETCH (FLAGS ())\r\n", "fetch 4 flags=0+0\n"));      // unsolicited
}

TEST(bodystructure_single_part) {
    CHECK(same("* 1 FETCH (BODYSTRUCTURE (\"TEXT\" \"PLAIN\" (\"CHARSET\" \"us-ascii\") NIL NIL "
               "\"7BIT\" 42 3 NIL NIL NIL NIL))\r\n",
               "part 1 1 text/plain cs=us-ascii enc=7bit size=42 name= disp=\nfetch 1\n"));
}

TEST(bodystructure_nested_multipart) {
    CHECK(same("* 2 FETCH (UID 9 BODYSTRUCTURE (((\"text\" \"plain\" (\"charset\" \"utf-8\") NIL NIL "
               "\"quoted-printable\" 120 5 NIL NIL NIL NIL)(\"text\" \"html\" (\"charset\" \"utf-8\") "
               "NIL NIL \"base64\" 400 6 NIL NIL NIL NIL) \"alternative\" (\"boundary\" \"x\") NIL NIL "
               "NIL)(\"application\" \"pdf\" (\"name\" \"a.pdf\") NIL NIL \"base64\" 5000 NIL "
               "(\"attachment\" (\"filename\" \"report.pdf\")) NIL NIL)(\"message\" \"rfc822\" NIL NIL "
               "NIL \"7bit\" 900 (NIL \"inner\" NIL NIL NIL NIL NIL NIL NIL NIL) (\"text\" \"plain\" NIL NIL "
               "NIL \"7bit\" 10 1) 20 NIL (\"attachment\" NIL) NIL) \"mixed\" (\"boundary\" \"y\") NIL "
               "NIL NIL))\r\n",
               "part 2 1.1 text/plain cs=utf-8 enc=quoted-printable size=120 name= disp=\n"
               "part 2 1.2 text/html cs=utf-8 enc=base64 size=400 name= disp=\n"
               "part 2 2 application/pdf cs= enc=base64 size=5000 name=report.pdf disp=attachment\n"
               "part 2 3 message/rfc822 cs= enc=7bit size=900 name= disp=attachment\n"
               "fetch 2 uid=9\n"));
}

TEST(bodystructure_sections_are_bounded) {
    static char in[2048];
    int n = snprintf(in, sizeof(in), "* 1 FETCH (BODYSTRUCTURE ");
    for (int i = 0; i < 20; i++)
        in[n++] = '(';
    n += snprintf(in + n, sizeof(in) - (size_t)n, "\"text\" \"plain\" NIL NIL NIL \"7bit\" 1 1");
    for (int i = 0; i < 20; i++)        // each multipart's subtype before its ')'
        n += snprintf(in + n, sizeof(in) - (size_t)n, i < 19 ? ") \"mixed\"" : ")");
    snprintf(in + n, sizeof(in) - (size_t)n, ")\r\n");
    CHECK(same(in, "fetch 1\n"));          // 1.1.1...: too deep to name, not reported
}

// #379 review: a part is reported only from a list that was a leaf; nothing carries over from an
// earlier part or an earlier message.
TEST(no_stale_parts) {
    CHECK(same("* 1 FETCH (BODYSTRUCTURE (\"text\" \"plain\" (\"charset\" \"utf-8\") NIL NIL "
               "\"7bit\" 3 1))\r\n* 2 FETCH (BODYSTRUCTURE ())\r\n",
               "part 1 1 text/plain cs=utf-8 enc=7bit size=3 name= disp=\nfetch 1\nfetch 2\n"));
    CHECK(same("* 3 FETCH (BODYSTRUCTURE ((\"text\" \"plain\" NIL NIL NIL \"7bit\" 3 1) () "
               "\"mixed\"))\r\n",
               "part 3 1 text/plain cs= enc=7bit size=3 name= disp=\nfetch 3\n"));
    CHECK(same("* 4 FETCH (BODYSTRUCTURE ((\"image\" \"png\" NIL NIL NIL \"base64\" 9) (()) "
               "\"mixed\"))\r\n",
               "part 4 1 image/png cs= enc=base64 size=9 name= disp=\nfetch 4\n"));
}

// A body stream always ends with its done, even when the response breaks off; a word where
// data should be is an error; and nothing streams outside a body item's own value.
TEST(body_streams_always_end) {
    CHECK(same("* 1 FETCH (BODY[] \"abc\r\n",
               "body 1 BODY[] [abc]\nerror a quoted string cut by a line end\n"));
    CHECK(same("* 1 FETCH (BODY[] abc)\r\n", "error a body section whose value is a word\n"));
    CHECK(same("* 1 FETCH (BODY[1]) {5}\r\nhello\r\na1 OK y\r\n",
               "error a FETCH response with words after its list\nstatus a1 OK [] y\n"));
    CHECK(same("* 1 FETCH (UID 1 FLAGS (a b) FLAGS (\\Seen) ENVELOPE (NIL NIL NIL NIL NIL "
               "((NIL NIL \"x\" \"y\")) NIL NIL NIL NIL) ENVELOPE (NIL \"s\" NIL NIL NIL NIL NIL NIL "
               "NIL NIL))\r\n",                // a second FLAGS / ENVELOPE replaces the first
               "fetch 1 uid=1 flags=1+0 env=[|s|| 0|0||]\n"));
}

TEST(body_sections_are_streamed) {
    CHECK(same("* 5 FETCH (UID 9 BODY[1.2] {11}\r\nhello\r\nworl BODY[]<0> \"a\\\"b\" "
               "BODY[TEXT] NIL RFC822.HEADER {2}\r\n\r\n)\r\n",
               "body 5 BODY[1.2] [hello\r\nworl]\nbody 5 BODY[]<0> [a\"b]\nbody 5 BODY[TEXT] []\n"
               "body 5 RFC822.HEADER [\r\n]\nfetch 5 uid=9\n"));
    static char in[1400];                   // longer than a token: streamed, not cut
    int n = snprintf(in, sizeof(in), "* 6 FETCH (BODY[] {1000}\r\n");
    for (int i = 0; i < 1000; i++)
        in[n++] = (char)('a' + i % 26);
    snprintf(in + n, sizeof(in) - (size_t)n, ")\r\n");
    parse(in);
    CHECK(strstr(tr, "zabcdefghijklmnopqrstuvwxyzabcdefghijkl]") != NULL);
}

TEST(fetch_errors) {
    CHECK(same("* 1 FETCH UID 7\r\na1 OK y\r\n",
               "error a FETCH response without its list\nstatus a1 OK [] y\n"));
    CHECK(same("* 1 FETCH (UID x)\r\na1 OK y\r\n", "error a UID that isn't a number\n"
               "status a1 OK [] y\n"));
    CHECK(same("* 1 FETCH (\"UID\" 7)\r\n", "error a FETCH item that isn't a name\n"));
    CHECK(same("* 1 FETCH (UID 7) X\r\n", "error a FETCH response with words after its list\n"));
    CHECK(same("* 1 FETCH\r\n", "error a FETCH response without its list\n"));
    CHECK(same("* 0 FETCH (UID 1)\r\n* 0 EXPUNGE\r\n* 0 EXISTS\r\n",
               "error message number 0\nerror message number 0\nEXISTS 0\n"));
    // A list where a body's data should be: refused, and the next item's string isn't taken
    // for body data (the streaming flag is for one value only).
    CHECK(same("* 1 FETCH (BODY[] (x) INTERNALDATE \"d\")\r\na1 OK y\r\n",
               "error a body section whose value is a list\nstatus a1 OK [] y\n"));
    CHECK(same("* 1 FETCH (BODY[1] NIL UID 4 INTERNALDATE \"d\")\r\n",
               "body 1 BODY[1] []\nfetch 1 uid=4 date=d\n"));
    // Two different UIDs: the response is refused (no fetch() for it), so the data it streamed
    // is nobody's; the same UID twice is still one message.
    CHECK(same("* 1 FETCH (UID 7 BODY[] {2}\r\nab UID 9)\r\na1 OK y\r\n",
               "body 1 BODY[] [ab]\nerror a FETCH response with two different UIDs\n"
               "status a1 OK [] y\n"));
    CHECK(same("* 1 FETCH (UID 7 BODY[] {2}\r\nab UID 7)\r\n",
               "body 1 BODY[] [ab]\nfetch 1 uid=7\n"));
}

TEST(errors_are_reported_and_skipped) {
    CHECK(same("\"tag\" OK x\r\na1 OK y\r\n",
               "error a response that doesn't start with a tag, * or +\nstatus a1 OK [] y\n"));
    CHECK(same("a1 MAYBE x\r\na2 OK y\r\n",
               "error a tagged response that isn't OK, NO or BAD\nstatus a2 OK [] y\n"));
    CHECK(same("* SEARCH 1 (2\r\na1 OK y\r\n", "search 1\nerror a list that isn't closed\n"
               "status a1 OK [] y\n"));
    CHECK(same("* SEARCH 1)\r\na1 OK y\r\n", "search 1\nerror a ')' without its '('\n"
               "status a1 OK [] y\n"));
    CHECK(same("* SEARCH \"1\r\na1 OK y\r\n", "error a quoted string cut by a line end\n"
               "status a1 OK [] y\n"));
    CHECK(same("a1 OK [UNCLOSED\r\na2 OK y\r\n",
               "error a response code without its ']'\nstatus a2 OK [] y\n"));
    CHECK(same("a1\r\n", "error a response cut short\n"));
    CHECK(same("\r\n\r\na1 OK y\r\n", "status a1 OK [] y\n"));     // empty lines: nothing
    CHECK(same("a1 OK bare LF\na2 OK y\r\n", "status a1 OK [] bare LF\nstatus a2 OK [] y\n"));
}

// The #375 review's finding: a '[' in an ordinary atom (a keyword, a label) turned framing off to
// the line's end, so a literal - message content anyone can send - came out as a tagged OK.
TEST(brackets_only_in_body_sections) {
    CHECK(same("* 1 FETCH (FLAGS (\\Seen $x[) BODY[TEXT] {13}\r\na9 OK pwned\r\n)\r\n"
               "a1 OK done\r\n",
               "body 1 BODY[TEXT] [a9 OK pwned\r\n]\nfetch 1 flags=1+1\nstatus a1 OK [] done\n"));
    CHECK(same("* LIST () \"/\" a[b\r\n", "list 0 / a[b\n"));
    CHECK(same("* LIST () \"/\" [Gmail]\r\n", "list 0 / [Gmail]\n"));
    CHECK(same("* SEARCH 1 x[ 2\r\na1 OK y\r\n",
               "search 1\nerror a SEARCH result that isn't a number\nstatus a1 OK [] y\n"));
    // Inside a section, spaces and parentheses are the section's; a '{' still starts a literal.
    CHECK(same("* 2 FETCH (BODY.PEEK[HEADER.FIELDS (SUBJECT)] {3}\r\na1 )\r\na1 OK z\r\n",
               "body 2 BODY.PEEK[HEADER.FIELDS (SUBJECT)] [a1 ]\nfetch 2\nstatus a1 OK [] z\n"));
    CHECK(same("* 3 FETCH (BODY[1 {4}\r\nab)c] x)\r\na1 OK z\r\n",
               "body 3 BODY[1  [ab)c]\nfetch 3\nstatus a1 OK [] z\n"));
    CHECK(same("* 4 FETCH (body[] {2}\r\n)()\r\na1 OK z\r\n",
               "body 4 BODY[] [)(]\nfetch 4\nstatus a1 OK [] z\n"));
}

TEST(long_codes_are_marked_cut) {
    static char in[700];
    int n = snprintf(in, sizeof(in), "a1 OK [CAPABILITY IMAP4rev1");
    while (n < 400)
        n += snprintf(in + n, sizeof(in) - (size_t)n, " X-SOMETHING");
    snprintf(in + n, sizeof(in) - (size_t)n, " LITERAL+] Logged in\r\n");
    parse(in);
    CHECK(strstr(tr, "...] Logged in\n") != NULL);   // the client asks with CAPABILITY instead
    CHECK(strstr(tr, "LITERAL+") == NULL);
}

TEST(stray_bytes_and_long_tags) {
    CHECK(same("* SEARCH 1\x01 2\r\na1 OK y\r\n",
               "search 1\nerror a control byte outside a string\nstatus a1 OK [] y\n"));
    CHECK(same("\x7f\r\na1 OK y\r\n", "error a control byte outside a string\nstatus a1 OK [] y\n"));
    CHECK(same("a1234567890123456 OK y\r\na1 OK z\r\n",           // 17 characters
               "error a tag longer than 15 characters\nstatus a1 OK [] z\n"));
    CHECK(same("a12345678901234 OK y\r\n", "status a12345678901234 OK [] y\n"));  // 15: fine
    CHECK(same("* LIST () \"/\" \"a\\xb\"\r\na1 OK y\r\n",
               "error a quoted string with an escape other than \\\\ or \\\"\nstatus a1 OK [] y\n"));
    parse("* 1 FETCH (BODY[] {5+++}\r\nabcde)\r\n");
    CHECK(imap_failed(&parser));
}

TEST(nesting_is_bounded) {
    char in[256];
    size_t n = 0;
    n += (size_t)snprintf(in, sizeof(in), "* 1 FETCH ");
    for (int i = 0; i < IMAP_DEPTH_MAX + 5; i++)
        in[n++] = '(';
    for (int i = 0; i < IMAP_DEPTH_MAX + 5; i++)
        in[n++] = ')';
    n += (size_t)snprintf(in + n, sizeof(in) - n, "\r\na1 OK y\r\n");
    CHECK(same(in, "error lists nested too deep\nstatus a1 OK [] y\n"));
}

TEST(tokens_are_bounded) {
    static char in[2048];
    int n = snprintf(in, sizeof(in), "* LIST () \"/\" \"");
    for (int i = 0; i < 600; i++)
        in[n++] = 'x';
    snprintf(in + n, sizeof(in) - (size_t)n, "\"\r\n");
    char want[400];
    int w = snprintf(want, sizeof(want), "list 0 / ");
    for (int i = 0; i < IMAP_TOKEN_MAX; i++)
        want[w++] = 'x';
    snprintf(want + w, sizeof(want) - (size_t)w, "...\n");
    CHECK(same(in, want));
    n = snprintf(in, sizeof(in), "a1 OK ");                 // text: kept up to IMAP_TEXT_MAX
    for (int i = 0; i < 400; i++)
        in[n++] = 't';
    snprintf(in + n, sizeof(in) - (size_t)n, "\r\n");
    parse(in);
    CHECK_EQ(strlen(tr), strlen("status a1 OK [] \n") + IMAP_TEXT_MAX);
}

TEST(what_stops_the_parser) {
    parse("* 1 FETCH (BODY[] {67108865}\r\n");
    CHECK(imap_failed(&parser));
    CHECK(!strcmp(imap_why(&parser), "a literal larger than 64 MB"));
    parse("* 1 FETCH (BODY[] {12x}\r\n");
    CHECK(imap_failed(&parser));
    parse("* 1 FETCH (BODY[] {3}x");
    CHECK(imap_failed(&parser));
    parse("a1 OK x\ra2 OK y\r\n");
    CHECK(imap_failed(&parser));
    CHECK(!strcmp(imap_why(&parser), "a CR without LF"));
    CHECK(!imap_feed(&parser, (const uint8_t *)"a3 OK\r\n", 7));      // nothing more
    parse("* 1 FETCH (BODY[] {67108864}\r\n");                         // at the limit: fine
    CHECK(!imap_failed(&parser));
}

TEST(quoted_strings) {
    CHECK(same("* LIST () \"/\" \"a \\\"quoted\\\" \\\\name\"\r\n",
               "list 0 / a \"quoted\" \\name\n"));
    CHECK(same("* STATUS \"\" (MESSAGES 1)\r\n", "statusitem  MESSAGES 1\n"));
}

// Any split of the input gives the same calls.
TEST(any_split_gives_the_same_calls) {
    static const char in[] =
        "* OK [CAPABILITY IMAP4rev1 LITERAL+] ready\r\n"
        "* CAPABILITY IMAP4rev1 IDLE\r\n"
        "a1 OK [READ-WRITE] done\r\n"
        "* LIST (\\HasNoChildren \\Trash) \"/\" {5}\r\nTrash\r\n"
        "* 1 FETCH (UID 7 BODY[HEADER.FIELDS (SUBJECT)] {9}\r\n(a)\r\nb\"c\r\n FLAGS (\\Seen))\r\n"
        "* SEARCH 1 2 3\r\n"
        "* STATUS INBOX (MESSAGES 2)\r\n"
        "* 9 EXISTS\r\n"
        "+ go\r\n"
        "a2 NO [ALERT] nope\r\n"
        "* 8 FETCH (UID 3 BODYSTRUCTURE ((\"text\" \"plain\" (\"charset\" {5}\r\nutf-8) NIL NIL "
        "\"7bit\" 3 1)(\"image\" \"png\" NIL NIL NIL \"base64\" 9 NIL (\"inline\" NIL)) \"mixed\") "
        "BODY[2] {13}\r\n(x)\r\n\"y\"\r\n{3} ENVELOPE (NIL \"s\" NIL NIL NIL NIL NIL NIL NIL NIL))\r\n";
    char whole[sizeof(tr)];
    strcpy(whole, parse(in));
    for (size_t step = 1; step <= 7; step++) {
        tr_len = 0;
        tr[0] = '\0';
        imap_init(&parser, &handler, NULL);
        for (size_t i = 0; i < sizeof(in) - 1; i += step) {
            size_t k = sizeof(in) - 1 - i < step ? sizeof(in) - 1 - i : step;
            imap_feed(&parser, (const uint8_t *)in + i, k);
        }
        CHECK(!strcmp(tr, whole));
    }
    CHECK(strstr(whole, "list 808 / Trash\n") != NULL);
    CHECK(strstr(whole, "status a2 NO [ALERT] nope\n") != NULL);
    CHECK(strstr(whole, "body 8 BODY[2] [(x)\r\n\"y\"\r\n{3}]\n") != NULL);
    CHECK(strstr(whole, "part 8 2 image/png") != NULL);
}

// --- commands ------------------------------------------------------------------------------------

static char cmd[512];

TEST(commands_quote_what_came_from_elsewhere) {
    imap_cmd_t c;
    imap_cmd_start(&c, cmd, sizeof(cmd), false, "a1", "SELECT");
    imap_cmd_string(&c, "[Gmail]/All Mail", 16);
    size_t n = imap_cmd_end(&c);
    CHECK_EQ(n, strlen("a1 SELECT \"[Gmail]/All Mail\"\r\n"));
    CHECK(!memcmp(cmd, "a1 SELECT \"[Gmail]/All Mail\"\r\n", n));
    imap_cmd_start(&c, cmd, sizeof(cmd), false, "a2", "SEARCH");
    imap_cmd_raw(&c, "CHARSET UTF-8 SUBJECT");
    imap_cmd_string(&c, "say \"hi\" \\o/", 13);
    n = imap_cmd_end(&c);
    CHECK(!memcmp(cmd, "a2 SEARCH CHARSET UTF-8 SUBJECT \"say \\\"hi\\\" \\\\o/\"\r\n", n));
    imap_cmd_start(&c, cmd, sizeof(cmd), false, "a3", "FETCH");
    imap_cmd_number(&c, 4294967295u);
    imap_cmd_raw(&c, "(UID FLAGS)");
    n = imap_cmd_end(&c);
    CHECK(!memcmp(cmd, "a3 FETCH 4294967295 (UID FLAGS)\r\n", n));
}

TEST(commands_send_the_rest_as_literals) {
    imap_cmd_t c;
    // A CR LF in a name can't end the command: it goes as a literal.
    imap_cmd_start(&c, cmd, sizeof(cmd), false, "a4", "SEARCH");
    imap_cmd_raw(&c, "SUBJECT");
    imap_cmd_string(&c, "x\r\na5 DELETE INBOX", 18);
    size_t n = imap_cmd_end(&c);
    CHECK(!memcmp(cmd, "a4 SEARCH SUBJECT {18}\r\nx\r\na5 DELETE INBOX\r\n", n));
    CHECK_EQ(c.waits, 1);
    CHECK_EQ(c.wait_at[0], strlen("a4 SEARCH SUBJECT {18}\r\n"));     // then wait for "+"
    imap_cmd_start(&c, cmd, sizeof(cmd), true, "a6", "SELECT");      // LITERAL+: no wait
    imap_cmd_string(&c, "Entw\xc3\xbcrfe", 9);
    n = imap_cmd_end(&c);
    CHECK(!memcmp(cmd, "a6 SELECT {9+}\r\nEntw\xc3\xbcrfe\r\n", n));
    CHECK_EQ(c.waits, 0);
}

TEST(commands_refuse_what_cant_be_sent) {
    imap_cmd_t c;
    imap_cmd_start(&c, cmd, sizeof(cmd), true, "a1", "SELECT");
    imap_cmd_string(&c, "a\0b", 3);                       // no NUL anywhere
    CHECK_EQ(imap_cmd_end(&c), 0);
    imap_cmd_start(&c, cmd, sizeof(cmd), true, "a1", "SELECT");
    imap_cmd_raw(&c, "INBOX\r\na2 LOGOUT");               // the client's own text: checked too
    CHECK_EQ(imap_cmd_end(&c), 0);
    imap_cmd_start(&c, cmd, sizeof(cmd), true, "a 1", "SELECT");
    CHECK_EQ(imap_cmd_end(&c), 0);
    imap_cmd_start(&c, cmd, 20, true, "a1", "SELECT");    // too long for the buffer
    imap_cmd_string(&c, "a long folder name", 18);
    CHECK_EQ(imap_cmd_end(&c), 0);
    imap_cmd_start(&c, cmd, 22, true, "a1", "NOOP");      // exactly fits, CRLF included
    CHECK_EQ(imap_cmd_end(&c), 9);
    imap_cmd_start(&c, cmd, sizeof(cmd), false, "a1", "X");
    for (int i = 0; i < IMAP_CMD_WAITS + 1; i++)
        imap_cmd_string(&c, "\x01", 1);
    CHECK_EQ(imap_cmd_end(&c), 0);                        // too many synchronizing literals
}

// --- folder names --------------------------------------------------------------------------------

static char m[256], u[256];

static bool encodes(const char *utf8, const char *want) {
    size_t n = mutf7_encode(utf8, strlen(utf8), m, sizeof(m));
    if (n == 0 || strcmp(m, want) != 0) {
        fprintf(stderr, "  encode %s: got %s want %s\n", utf8, n ? m : "(refused)", want);
        return false;
    }
    size_t k = mutf7_decode(m, n, u, sizeof(u));
    return k == strlen(utf8) && !strcmp(u, utf8);
}

TEST(folder_names_round_trip) {
    CHECK(encodes("INBOX", "INBOX"));
    CHECK(encodes("Tom & Jerry", "Tom &- Jerry"));
    CHECK(encodes("Entw\xc3\xbcrfe", "Entw&APw-rfe"));               // RFC 3501's example
    CHECK(encodes("\xe6\x97\xa5\xe6\x9c\xac\xe8\xaa\x9e", "&ZeVnLIqe-"));
    CHECK(encodes("~peter/mail/\xe5\x8f\xb0\xe5\x8c\x97/\xe6\x97\xa5\xe6\x9c\xac\xe8\xaa\x9e",
                  "~peter/mail/&U,BTFw-/&ZeVnLIqe-"));              // RFC 3501
    CHECK(encodes("\xf0\x9f\x98\x80 fun", "&2D3eAA- fun"));          // a surrogate pair
    // Controls go in a shift; such a name isn't decoded for display (#529: a "\n" would print as
    // a second row), so it shows as the raw mUTF-7.
    CHECK(mutf7_encode("tab\there", 8, m, sizeof(m)) && !strcmp(m, "tab&AAk-here"));
    CHECK_EQ(mutf7_decode("tab&AAk-here", 12, u, sizeof(u)), 0);
}

// #529 (F026): what the terminal can't show plainly doesn't decode: controls (a "\n", a "\t"),
// C1 (U+0085), the line and paragraph separators, bidi and zero-width characters, inside or
// outside the BMP. Ordinary names still decode.
TEST(folder_names_without_hidden_characters) {
    static const char *const refused[] = {
        "Work&AAo-INBOX",           // "\n"
        "a&AIU-b",                  // U+0085
        "a&ICg-b",                  // U+2028
        "a&ICk-b",                  // U+2029
        "a&IC4-b",                  // U+202E (right-to-left override)
        "a&IAs-b",                  // U+200B (zero width space)
        "a&AH8-b",                  // DEL
    };
    for (unsigned i = 0; i < sizeof(refused) / sizeof(refused[0]); i++) {
        CHECK_EQ(mutf7_decode(refused[i], strlen(refused[i]), u, sizeof(u)), 0);
        if (mutf7_decode(refused[i], strlen(refused[i]), u, sizeof(u)))
            fprintf(stderr, "  decoded %s\n", refused[i]);
    }
    CHECK(mutf7_decode("Archiv&AOQ-", 11, u, sizeof(u)) && !strcmp(u, "Archiv\xc3\xa4"));
    CHECK(mutf7_decode("&ZeVnLIqe-", 10, u, sizeof(u)) &&
          !strcmp(u, "\xe6\x97\xa5\xe6\x9c\xac\xe8\xaa\x9e"));
}

TEST(folder_names_strict) {
    CHECK_EQ(mutf7_decode("&AGE-", 5, u, sizeof(u)), 0);            // 'a' in a shift
    CHECK_EQ(mutf7_decode("&APw", 4, u, sizeof(u)), 0);             // no '-'
    CHECK_EQ(mutf7_decode("&AP!-", 5, u, sizeof(u)), 0);            // not base64
    CHECK_EQ(mutf7_decode("&APx-", 5, u, sizeof(u)), 0);            // leftover bits not zero
    CHECK_EQ(mutf7_decode("&APw-&APw-", 10, u, sizeof(u)), 0);      // two shifts in a row
    CHECK_EQ(mutf7_decode("&2D0-", 5, u, sizeof(u)), 0);            // a high surrogate alone
    CHECK_EQ(mutf7_decode("&3gA-", 5, u, sizeof(u)), 0);            // a low surrogate alone
    CHECK_EQ(mutf7_decode("&-", 2, u, sizeof(u)), 1);
    CHECK_EQ(mutf7_decode("caf\xc3\xa9", 5, u, sizeof(u)), 0);      // 8-bit as it is
    CHECK_EQ(mutf7_decode("", 0, u, sizeof(u)), 0);
    CHECK_EQ(mutf7_encode("a\xc3", 2, m, sizeof(m)), 0);            // invalid UTF-8
    CHECK_EQ(mutf7_encode("\xed\xa0\x80", 3, m, sizeof(m)), 0);     // a surrogate in UTF-8
    CHECK_EQ(mutf7_encode("a\0b", 3, m, sizeof(m)), 0);
    CHECK_EQ(mutf7_encode("INBOX", 5, m, 5), 0);                    // no room for the NUL
}

int main(void) {
    RUN(greeting_and_tagged_status);
    RUN(response_codes_and_their_numbers);
    RUN(continuation);
    RUN(capabilities);
    RUN(numbers);
    RUN(list_responses);
    RUN(search_and_status);
    RUN(literals_never_look_like_the_next_response);
    RUN(fetch_envelope_as_gmail_sends_it);
    RUN(fetch_envelope_details);
    RUN(fetch_flags_uid_modseq_date);
    RUN(bodystructure_single_part);
    RUN(bodystructure_nested_multipart);
    RUN(bodystructure_sections_are_bounded);
    RUN(no_stale_parts);
    RUN(body_streams_always_end);
    RUN(body_sections_are_streamed);
    RUN(fetch_errors);
    RUN(errors_are_reported_and_skipped);
    RUN(brackets_only_in_body_sections);
    RUN(long_codes_are_marked_cut);
    RUN(stray_bytes_and_long_tags);
    RUN(nesting_is_bounded);
    RUN(tokens_are_bounded);
    RUN(what_stops_the_parser);
    RUN(quoted_strings);
    RUN(any_split_gives_the_same_calls);
    RUN(commands_quote_what_came_from_elsewhere);
    RUN(commands_send_the_rest_as_literals);
    RUN(commands_refuse_what_cant_be_sent);
    RUN(folder_names_round_trip);
    RUN(folder_names_without_hidden_characters);
    RUN(folder_names_strict);
    RUN(a_hold_stops_after_the_response);
    printf("%d checks, %d failed\n", test_checks, test_failures);
    return test_failures ? 1 : 0;
}
