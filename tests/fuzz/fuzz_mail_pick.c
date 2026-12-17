// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// mail_folder_pick() (src/mail/folder.c) over any LIST: what a sync pushes to (email-sync.md
// §6a). The input builds up to 12 LIST entries, each with attributes and a name (near misses of
// "Trash" and the targets: prefixes, case, a trailing space, CR, LF or NUL inside, or raw input
// bytes), packed back to back in one buffer of exactly their size with no NUL between them, as
// mail_cmd keeps LIST's names; then up to 5 wanted target names (or NULL).
//
// abort() unless the answer equals a model of the contract in folder.h:
// - trash: the first entry marked \Trash that can be chosen (trash_marked true), else the first
//   named exactly "Trash", else exactly "[Gmail]/Trash" (trash_marked false), else -1;
// - targets[i]: the first entry named exactly wanted[i], or -1 (and -1 for NULL);
// - an entry that holds only folders (\Noselect, \NonExistent), is empty, or holds CR, LF or NUL
//   is never chosen; no name is read past its len bytes (ASan, with the buffer exactly sized).
//
// Input: [n] then per entry [attrs][kind]([len][bytes...] for raw), then [nwanted] and per
// wanted name [kind]([len][bytes...]).

#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include "mail/folder.h"
#include "mail/imap.h"

#include "fuzz.h"
#include "fs_fold_fat.h"

#define ENTRIES_MAX 12
#define WANTED_MAX  5
#define NAME_MAX_   24

static const uint8_t *in;
static size_t in_left;

static uint8_t byte(void) {
    return fuzz_byte(&in, &in_left);
}

// Names that meet the contract's edges; lengths are explicit, so NUL can sit inside.
static const struct {
    const char *s;
    size_t len;
} dict[] = {
    {"Trash", 5},          {"[Gmail]/Trash", 13}, {"Tras", 4},     {"Trash ", 6},
    {"trash", 5},          {"Trash\r", 6},        {"Tr\nash", 6},  {"Tra\0sh", 6},
    {"[Gmail]/Tras", 12},  {"Archive", 7},        {"Archiv", 6},   {"INBOX", 5},
    {"Caf\xc3\xa9", 5},    {"", 0},               {"Trash/Sub", 9}, {"\"Trash\"", 7},
};
#define NDICT (sizeof(dict) / sizeof(dict[0]))

// A name into out (at most NAME_MAX_ bytes); its length.
static size_t name(char *out) {
    uint8_t k = byte();
    if (k % (NDICT + 1) < NDICT) {
        memcpy(out, dict[k % (NDICT + 1)].s, dict[k % (NDICT + 1)].len);
        return dict[k % (NDICT + 1)].len;
    }
    size_t len = byte() % (NAME_MAX_ + 1);
    for (size_t i = 0; i < len; i++)
        out[i] = (char)byte();
    return len;
}

static bool can_pick(const mail_list_entry_t *e) {
    if (!e->len || (e->attrs & (IMAP_LIST_NOSELECT | IMAP_LIST_NONEXISTENT)))
        return false;
    for (size_t i = 0; i < e->len; i++)
        if (e->name[i] == '\r' || e->name[i] == '\n' || e->name[i] == '\0')
            return false;
    return true;
}

static int first_named(const mail_list_entry_t *l, unsigned n, const char *s) {
    size_t k = strlen(s);
    for (unsigned i = 0; i < n; i++)
        if (can_pick(&l[i]) && l[i].len == k && !memcmp(l[i].name, s, k))
            return (int)i;
    return -1;
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    static bool ready;
    if (!ready) {
        fs_fold_fat_init();                     // mail_folder_same() folds as the board's FatFs
        ready = true;
    }
    in = data;
    in_left = size;
    static const unsigned attr_bits[] = {IMAP_LIST_TRASH,       IMAP_LIST_NOSELECT,
                                         IMAP_LIST_NONEXISTENT, IMAP_LIST_HASCHILDREN,
                                         IMAP_LIST_ARCHIVE,     IMAP_LIST_JUNK,
                                         IMAP_LIST_NOINFERIORS, IMAP_LIST_SENT};
    unsigned n = byte() % (ENTRIES_MAX + 1);
    char names[ENTRIES_MAX][NAME_MAX_];
    size_t lens[ENTRIES_MAX], total = 0;
    unsigned attrs[ENTRIES_MAX];
    for (unsigned i = 0; i < n; i++) {
        uint8_t a = byte();
        attrs[i] = 0;
        for (unsigned bit = 0; bit < 8; bit++)
            if (a & (1u << bit))
                attrs[i] |= attr_bits[bit];
        lens[i] = name(names[i]);
        total += lens[i];
    }
    // Packed, exactly sized: reading past the last name is an ASan error.
    char *packed = malloc(total ? total : 1);
    if (!packed)
        abort();
    mail_list_entry_t list[ENTRIES_MAX] = {0};
    size_t at = 0;
    for (unsigned i = 0; i < n; i++) {
        memcpy(packed + at, names[i], lens[i]);
        list[i] = (mail_list_entry_t){.name = packed + at, .len = lens[i], .attrs = attrs[i]};
        at += lens[i];
    }

    unsigned nwanted = byte() % (WANTED_MAX + 1);
    char wbuf[WANTED_MAX][NAME_MAX_ + 1];
    const char *wanted[WANTED_MAX] = {0};
    for (unsigned i = 0; i < nwanted; i++) {
        uint8_t k = byte();
        if (k == 0xff) {
            wanted[i] = NULL;
            continue;
        }
        size_t len = name(wbuf[i]);
        wbuf[i][len] = '\0';                // a targets-file name: NUL-terminated (cut at a NUL)
        wanted[i] = wbuf[i];
    }

    int trash = -2, targets[WANTED_MAX];
    bool marked = true;
    for (unsigned i = 0; i < WANTED_MAX; i++)
        targets[i] = -2;
    mail_folder_pick(list, n, wanted, nwanted, &trash, &marked, targets);

    // The model.
    int want_trash = -1;
    bool want_marked = false;
    for (unsigned i = 0; i < n && want_trash < 0; i++)
        if ((attrs[i] & IMAP_LIST_TRASH) && can_pick(&list[i])) {
            want_trash = (int)i;
            want_marked = true;
        }
    if (want_trash < 0)
        want_trash = first_named(list, n, "Trash");
    if (want_trash < 0)
        want_trash = first_named(list, n, "[Gmail]/Trash");
    if (trash != want_trash || marked != want_marked)
        abort();
    for (unsigned i = 0; i < nwanted; i++)
        if (targets[i] != (wanted[i] ? first_named(list, n, wanted[i]) : -1))
            abort();
    for (unsigned i = nwanted; i < WANTED_MAX; i++)
        if (targets[i] != -2)               // nothing written past nwanted
            abort();
    // Whatever was chosen can be chosen (the model and the contract agree on this too).
    if (trash >= 0 && !can_pick(&list[trash]))
        abort();
    for (unsigned i = 0; i < nwanted; i++)
        if (targets[i] >= 0 && !can_pick(&list[targets[i]]))
            abort();
    free(packed);
    return 0;
}
