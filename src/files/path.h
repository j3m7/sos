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

// The protected paths, which only the console may change (files_write_allowed();
// docs/design/fs-layout.md §3, core/cardpaths.h):
// - /sys and everything in it: system data (the logs, so a session that gets in can't erase its
//   own traces; the manual pages; the time zone bundle). SOS's own commands write it from any
//   shell, but only from fixed sources (fs-layout.md §3.1); file commands only on the console.
// - /var itself, whose renaming or removal would take /var/conf along. The rest of /var (mail,
//   Lua scripts, the inbox) isn't protected: syncing mail from SSH writes it.
// - /var/conf and everything in it: the owner's settings (trusted roots, mail accounts), so a
//   session can't add a root or point an account at another server.
// Each is a valid 8.3 name, so FatFs gives it no short alias that would get past the check (a
// name like ".accounts" would get "~1.ACC", which opens the same directory). Names below a
// protected directory may be long: the rule covers everything under it, aliases included.
// On FAT32 a looked-up name also matches by its 8.3 form, made through the code page's
// upper-case table: the check compares names folded the same way (path.c).
#define PATH_SYS_DIR  "sys"
#define PATH_VAR_DIR  "var"
#define PATH_CONF_DIR "conf"

// True if `path` (absolute) is protected (see above), as FatFs would resolve it on a FAT32 or
// an exFAT card: '\' separates like '/', "." is followed, ".." goes up (FAT32) or stays where it
// is (exFAT, which has no ".." entries: "/sys/../x" is protected), names match
// case-insensitively, and trailing spaces and dots are ignored ("/SYS.", "/x/../Sys\\a",
// "/VAR/Conf./tls/roots.pem" are protected). Also true
// (refuse) for paths too long to check, for any ':' (a FatFs drive prefix) and for any control
// character (FatFs ends the path there, so "/sys\x01" is "/sys" to it).
bool path_is_protected(const char *path);

// True only if `path` (absolute) is in /sys or /var/conf (or is one of them) as FatFs resolves it
// on either card format: the place only the console writes, said positively. Unlike
// path_is_protected(), whose doubt means "refuse the write", this one's doubt means no: a ':' or a
// control character anywhere, /var itself, or a path too long to check is false. So is one that
// starts with '\' rather than '/', although FatFs would take it as absolute too: refusing is safe.
bool path_is_console_only(const char *path);

// Is `path` an entry in the log directory (/sys/log/<name>) as FatFs will follow it: the same
// spellings path_is_protected() takes for /sys, and "log" compared the same way? For
// files/logreaders.c, which decides by it whether a reader of the file holds a lock slot. False
// for paths too long to check.
bool path_is_in_log_dir(const char *path);

#endif
