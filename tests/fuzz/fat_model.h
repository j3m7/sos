// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// How FatFs reads a path, for the fuzz targets that check what reaches it (fuzz_sftp_fs.c,
// fuzz_path.c, and memcard.c, the SFTP targets' card). Written apart from src/files/path.c,
// from ff.c itself (get_ldnumber, follow_path, create_name, dir_find) with SOS's
// config/fatfs/ffconf.h: 4 volumes, numeric drive prefixes only (FF_STR_VOLUME_ID 0), relative
// paths (FF_FS_RPATH 2), long names, exFAT.
//
//   - a drive prefix "N:" (N one digit, the ':' before the end) picks volume N; an f_rename's
//     new name has it cut off and lives on the old name's volume;
//   - '/' and '\' both separate; the path ends at the first control character (< 0x20);
//   - "*:<>|\"?" and DEL are invalid in a name;
//   - "." and ".." count only as exactly that; other names lose trailing spaces and dots (a
//     name of only those is invalid), and compare with ASCII letters folded (ff_wtoupper folds
//     nothing outside ASCII into ASCII);
//   - "." stays where it is. ".." depends on the volume: on FAT32 a subdirectory has real "."
//     and ".." entries, so ".." goes to the parent, and at the root (no dot entries) it stays;
//     exFAT directories have no dot entries at all, and follow_path (FF_FS_RPATH) takes a dot
//     name it can't find as "stay here", so ".." never goes up ("/var/log/../x" is /var/log/x);
//   - a path whose last name is "." or ".." names nothing FatFs will change: f_open, f_unlink,
//     f_rename and f_mkdir all refuse it (NS_DOT or NS_NONAME, or FR_EXIST).
// The model is lexical: it doesn't know which directories exist, so on FAT32 it takes every
// ".." below the root as going up, as it does when the directory is there.

#ifndef SOS_FAT_MODEL_H
#define SOS_FAT_MODEL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

typedef enum { FAT_FAT32, FAT_EXFAT } fat_fs_t;

static inline bool fat_sep(char c) {
    return c == '/' || c == '\\';
}

// The volume-0 path FatFs would act on, written to out (n bytes; strlen(p) + 2 always
// suffices) as "/a/b" with names lower case and trimmed, "/" for the root. False where FatFs
// would fail: another or no such volume, an invalid name, a last name "." or "..", or out too
// small. new_name: p is f_rename's new name (any valid drive prefix is cut off).
static inline bool fat_path(const char *p, fat_fs_t fs, bool new_name, char *out, size_t n) {
    if (n < 2)
        return false;
    // get_ldnumber(): a ':' before the end (a character < ' ') ends a drive prefix.
    const char *t = p;
    while ((unsigned char)*t >= ' ' && *t != ':')
        t++;
    if (*t == ':') {
        if (t - p == 1 && p[0] >= '0' && p[0] <= '3') {
            if (p[0] != '0' && !new_name)
                return false;             // another volume: not the card
            p = t + 1;
        } else if (!new_name) {
            return false;                 // FR_INVALID_DRIVE
        }                                 // (f_rename keeps a bad prefix: ':' fails below)
    }
    // follow_path(): the current directory is the root (SOS never calls f_chdir).
    size_t len = 0;                       // out holds "" for "/" while building
    while (fat_sep(*p))
        p++;
    while ((unsigned char)*p >= ' ') {
        const char *name = p;
        while ((unsigned char)*p >= ' ' && !fat_sep(*p)) {
            if (strchr("*:<>|\"?\x7f", *p))
                return false;             // FR_INVALID_NAME
            p++;
        }
        size_t nlen = (size_t)(p - name);
        while (fat_sep(*p))
            p++;
        bool last = (unsigned char)*p < ' ';
        if ((nlen == 1 && name[0] == '.') || (nlen == 2 && name[0] == '.' && name[1] == '.')) {
            if (last)
                return false;             // names the directory itself: nothing to change
            if (nlen == 2 && fs == FAT_FAT32) {
                while (len > 0 && out[len - 1] != '/')
                    len--;                // the ".." entry: the parent (at the root, no entry)
                if (len > 0)
                    len--;
            }
            continue;                     // exFAT ".." and any ".": not found, stay
        }
        while (nlen && (name[nlen - 1] == ' ' || name[nlen - 1] == '.'))
            nlen--;
        if (!nlen)
            return false;                 // FR_INVALID_NAME
        if (len + 1 + nlen + 1 > n)
            return false;
        out[len++] = '/';
        for (size_t i = 0; i < nlen; i++)
            out[len++] = (name[i] >= 'A' && name[i] <= 'Z') ? (char)(name[i] + 32) : name[i];
    }
    if (len == 0)
        out[len++] = '/';
    out[len] = '\0';
    return true;
}

// Is a fat_path() result protected: /certs and below, /var/log and below, /var itself,
// /mail/.accounts and below, and /mail itself?
static inline bool fat_protected(const char *fp) {
    const char *first = fp + 1;
    size_t first_len = strcspn(first, "/");
    if (first_len == 5 && !strncmp(first, "certs", 5))
        return true;
    if (first_len == 4 && !strncmp(first, "mail", 4)) {
        if (!first[4])
            return true;
        return !strncmp(first + 5, ".accounts", 9) && (first[14] == '\0' || first[14] == '/');
    }
    if (first_len != 3 || strncmp(first, "var", 3))
        return false;
    if (!first[3])
        return true;
    return !strncmp(first + 4, "log", 3) && (first[7] == '\0' || first[7] == '/');
}

// Would FatFs change a protected path for p on a FAT32 card or on an exFAT one? SOS cards may
// be either.
static inline bool fat_path_protected(const char *p, bool new_name) {
    size_t n = strlen(p) + 2;             // all fat_path() ever needs
    char *fp = malloc(n);
    if (!fp)
        abort();
    bool hit = false;
    for (int fs = FAT_FAT32; fs <= FAT_EXFAT && !hit; fs++)
        hit = fat_path(p, (fat_fs_t)fs, new_name, fp, n) && fat_protected(fp);
    free(fp);
    return hit;
}

#endif
