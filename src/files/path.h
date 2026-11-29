// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Path handling for the file commands. Pure C (no FatFs), so it's unit tested on the host.

#ifndef SOS_PATH_H
#define SOS_PATH_H

#include <stdbool.h>
#include <stddef.h>

// Resolve `path` against the working directory `cwd` (absolute, e.g. "/" or "/docs") into an
// absolute, normalized path: '\\' separates like '/' (as in FatFs), "." and empty components
// dropped, ".." goes up (never above "/"), no trailing '/'; the result has only '/' and no "."
// or ".." components. Returns false if the result doesn't fit in `out` (size `n`).
bool path_resolve(const char *cwd, const char *path, char *out, size_t n);

// The last component of a normalized path ("" for "/").
const char *path_basename(const char *path);

// Append "/<name>" to the directory `dir` (absolute, normalized) in `out`; false if too long.
bool path_join(const char *dir, const char *name, char *out, size_t n);

// Check one file name (a single component, as UTF-8) that came from outside, such as the name a
// download's URL suggests, before anything is created under it. Returns NULL if FatFs can store
// it as given, or why not: empty, "." or "..", a '/' or '\\', control characters, one of
// "*:<>?|, ending in a space or a dot (FatFs would drop those, so the file would be named
// otherwise), invalid UTF-8, or over 255 UTF-16 units (FF_MAX_LFN).
const char *path_name_check(const char *name);

// The protected paths, which only the console may change (files_write_allowed()):
// - /certs: the TLS trust anchors (root certificates);
// - /var/log: the log files (core/logfile.h), so a session that gets in can't erase its own
//   traces; and /var itself, whose renaming or removal would take /var/log along (the rest of
//   /var isn't protected);
// - /mail/_accts: the mail accounts (src/mail/, docs/design/email-sync.md §2), so a session
//   can't point an account at another server; and /mail itself, for the same reason as /var (the
//   rest of /mail, the mail and its sync state, isn't protected: syncing from SSH writes it).
//   "_accts" is a valid 8.3 name, so FatFs gives it no short alias (a name like ".accounts" would
//   get "~1.ACC", which opens the same directory and isn't the protected name).
#define PATH_PROTECTED_DIR "certs"
#define PATH_LOG_PARENT    "var"
#define PATH_LOG_DIR       "log"
#define PATH_MAIL_PARENT   "mail"
#define PATH_MAIL_ACCOUNTS "_accts"

// True if `path` (absolute) is protected (see above), as FatFs would resolve it on a FAT32 or
// an exFAT card: '\' separates like '/', "." is followed, ".." goes up (FAT32) or stays where it
// is (exFAT, which has no ".." entries: "/certs/../x" is protected), names match
// case-insensitively, and trailing spaces and dots are ignored ("/CERTS.", "/x/../Certs\\a",
// "/VAR/Log./auth.log" are protected). Also true
// (refuse) for paths too long to check, for any ':' (a FatFs drive prefix) and for any control
// character (FatFs ends the path there, so "/certs\x01" is "/certs" to it).
bool path_is_protected(const char *path);

#endif
