// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Path handling for the file commands. Pure C, so it's unit tested on the host.

#ifndef SOS_PATH_H
#define SOS_PATH_H

#include <stdbool.h>
#include <stddef.h>

// Resolve `path` against the working directory `cwd` (absolute, e.g. "/" or "/docs") into an
// absolute, normalized path: '/' separates ('\\' is a byte of a name, as on the card), "." and
// empty components dropped, ".." goes up (never above "/"), no trailing '/'; the result has no
// "." or ".." components. Returns false if the result doesn't fit in `out` (size `n`).
bool path_resolve(const char *cwd, const char *path, char *out, size_t n);

// The last component of a normalized path ("" for "/").
const char *path_basename(const char *path);

// Append "/<name>" to the directory `dir` (absolute, normalized) in `out`; false if too long.
bool path_join(const char *dir, const char *name, char *out, size_t n);

// Check one file name (a single component, as UTF-8) that came from outside, such as the name a
// download's URL suggests, before anything is created under it. Returns NULL if it can be
// created as given, or why not: empty, "." or "..", a '/', a ':' or control characters (C1 too;
// the layer refuses ':' and controls, decision 25), invalid UTF-8, or over 255 bytes (ext4's
// limit, which the layer refuses as FS_NAMETOOLONG). A '\\', one of "*<>?| and a space or dot at
// the end are a name's bytes like any other.
const char *path_name_check(const char *name);

// The protected paths, which only root may change (files_write_allowed();
// docs/design/fs-layout.md §3, core/cardpaths.h):
// - /sys and everything in it: system data (the logs, so a session that gets in can't erase its
//   own traces; the manual pages; the time zone bundle). SOS's own commands write it from any
//   shell, but only from fixed sources (fs-layout.md §3.1); file commands only by root.
// - /var itself, whose renaming or removal would take /var/conf along. The rest of /var (mail,
//   Lua scripts, the inbox) isn't protected: syncing mail from SSH writes it.
// - /var/conf and everything in it: the owner's settings (trusted roots, mail accounts), so a
//   session can't add a root or point an account at another server.
// A name is matched by its bytes, as the card (ext4) compares them (path.c).
#define PATH_SYS_DIR  "sys"
#define PATH_VAR_DIR  "var"
#define PATH_CONF_DIR "conf"

// True if `path` (absolute) is protected (see above), as the card resolves it and as
// path_resolve() would: '/' alone separates, "." is followed, ".." is taken both as going up
// (path_resolve()) and as staying where it is (as FatFs read it on exFAT, which had no ".."
// entries; kept to be conservative: "/sys/../x" is protected, refusing more, never less), and
// names match byte for byte ("/SYS", "/sys." and "/sys\\a" are other names, not protected). Also
// true (refuse) for paths too long to check, for any ':' and for any control character (names
// the layer refuses, decision 25).
bool path_is_protected(const char *path);

// True only if `path` (absolute) is in /sys or /var/conf (or is one of them) as the card
// resolves it, ".." taken both ways as above: the places only root writes
// (files_write_allowed(): root is the console and a login as root), said positively. Unlike
// path_is_protected(), whose doubt means "refuse the write", this one's doubt means no: a ':' or
// a control character anywhere, /var itself, or a path too long to check is false. So is one
// that doesn't start with '/'.
bool path_is_root_only(const char *path);

// The refusal's tail for a command that names a file it trusts (`man install --from`, `timectl
// zone install --from`, users.md §8.1): "<command>: <name>: " PATH_ROOT_ONLY_WHY "\n".
#define PATH_ROOT_ONLY_WHY                                                                     \
    "the file must be in /sys or /var/conf, where only root writes: copy it there first"

// Is `path` an entry in the log directory (/sys/log/<name>) as the card resolves it: the same
// spellings path_is_protected() takes for /sys, and "log" compared the same way? For the file
// layer (fs.c), which yields a log file's readers to its writer by it. False for paths too long
// to check.
bool path_is_in_log_dir(const char *path);

#endif
