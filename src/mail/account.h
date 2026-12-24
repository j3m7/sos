// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A mail account file, /var/conf/mail/<uid>/<name> (CARD_MAIL_ACCOUNTS, core/cardpaths.h;
// docs/design/email-sync.md §2, permissions.md §9): its format, parsed strictly, and the bytes its
// sealed password is bound to. Pure C, host-tested and fuzzed. The sealing itself is
// mail/mailkey.h's.
//
// The file, one "key=value" line each, in this order, each ending in '\n', nothing else:
//
//   v=3                    the format's version (this file has its own; #351's doesn't cover it);
//                          4 in a file with the line smtp_tls, and only there
//   host=imap.gmail.com    the IMAP server: lower-case letters, digits, '-' and '.', 1-63
//   port=993               1-65535, no leading zero
//   smtp=smtp.gmail.com    the SMTP submission server (email-send.md §6), as host=
//   smtp_port=465          as port=
//   smtp_tls=starttls      only with v=4: the SMTP server is asked for TLS in the clear (STARTTLS,
//                          email.md §10). Without the line, TLS from the start
//   user=me@example.com    the login name: printable ASCII without spaces, 1-128
//   from=me@example.com    the From address: printable ASCII without spaces, 1-200
//   sent=server            server | append: who keeps the copy in Sent (D-4-3)
//   cap=500                messages kept per folder, 1-2000, no leading zero (P1)
//   secret=<hex>           the sealed app password: nonce (12) | ciphertext | tag (16), lower-
//                          case hex; the password itself is 1-128 bytes
//
// Every value has one spelling (no case folding, no spaces, no leading zeros), so a file that
// parses formats back to exactly its own bytes, and the associated data the password is sealed
// with (mail_account_aad(): v, owner, name, host, port, smtp, smtp_port, smtp_tls if there, user, from,
// as stored) is what the file says: change any of them and the password no longer opens. The servers are bound so
// the file can't send the password elsewhere, `from` so it can't send mail under another
// identity, the owner's uid so that a file moved into another user's directory opens nothing (the
// uid is the directory's, never a line of the file). `sent` and `cap` aren't bound: changing them
// sends nothing anywhere. Versions 1 and 2 (before sending; before accounts were per user) don't
// parse: no backward compatibility is owed yet, and the account is added again.

#ifndef SOS_MAIL_ACCOUNT_H
#define SOS_MAIL_ACCOUNT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "core/sealer.h"

#define MAIL_NAME_MAX       16
#define MAIL_HOST_MAX       63
#define MAIL_USER_MAX       128
#define MAIL_FROM_MAX       200
#define MAIL_PASSWORD_MAX   128
#define MAIL_CAP_DEFAULT    500
#define MAIL_CAP_MAX        2000
#define MAIL_SEALED_MAX     (MAIL_PASSWORD_MAX + SEALER_OVERHEAD)
#define MAIL_ACCOUNT_FILE_MAX 1024          // a file larger than this isn't an account
#define MAIL_AAD_MAX        (112 + MAIL_NAME_MAX + 2 * MAIL_HOST_MAX + MAIL_USER_MAX + MAIL_FROM_MAX)

typedef struct {
    uint16_t owner;                         // the user it is the account of: its directory's name,
                                            // not stored inside the file
    char name[MAIL_NAME_MAX + 1];           // the file's name, not stored inside it
    char host[MAIL_HOST_MAX + 1];
    uint16_t port;
    char smtp[MAIL_HOST_MAX + 1];
    uint16_t smtp_port;
    bool smtp_starttls;                     // smtp_tls=starttls
    char user[MAIL_USER_MAX + 1];
    char from[MAIL_FROM_MAX + 1];
    bool sent_append;                       // sent=append: the board APPENDs to Sent (§5.3)
    unsigned cap;
    uint8_t sealed[MAIL_SEALED_MAX];
    size_t sealed_len;                      // 0: no secret yet (before sealing)
} mail_account_t;

// An account name: 1-16 of a-z, 0-9 and '-' (so never a reserved name such as "_state", never
// a path).
bool mail_name_ok(const char *name);

// A host name as the file keeps it: lower case, letters, digits, '-' and '.', 1-63, no empty
// label, not starting or ending with '.' or '-'.
bool mail_host_ok(const char *host);

// The fields' rules (all but the secret's presence): NULL if they hold, else what's wrong.
const char *mail_account_check(const mail_account_t *a);

// The From address is one mail send can send from (draft_addr_ok(): local@domain), as `mail add`
// asks before saving (#527, F045). Not part of mail_account_check(): an account saved before
// this still loads and syncs; only its sends are refused, as they always were.
bool mail_account_from_ok(const char *from);

// Parse the file `name` of user `owner` (n bytes of text). NULL and *a filled, or what's wrong (a is then
// unspecified).
const char *mail_account_parse(uint16_t owner, const char *name, const char *text, size_t n,
                               mail_account_t *a);

// Write the file for `a` (with its secret) into out. Its length, or 0 if `a` fails the checks,
// has no secret, or it doesn't fit.
size_t mail_account_format(const mail_account_t *a, char *out, size_t cap);

// The associated data `a`'s password is sealed with: "v=3\nowner=...\nname=...\nhost=...\nport=...\n
// smtp=...\nsmtp_port=...\nuser=...\nfrom=...\n", the stored lines (v=4 and smtp_tls=starttls after
// smtp_port with STARTTLS). Its length, or 0 if `a`
// fails the checks or it doesn't fit.
size_t mail_account_aad(const mail_account_t *a, char *out, size_t cap);

#endif
