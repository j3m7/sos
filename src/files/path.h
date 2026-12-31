// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Path handling for the file commands. Pure C, so it's unit tested on the host.

#ifndef SOS_PATH_H
#define SOS_PATH_H

#include <stdbool.h>
#include <stddef.h>
#include <string.h>

// Resolve `path` against the working directory `cwd` (absolute, e.g. "/" or "/docs") into an
// absolute, normalized path: '/' separates ('\\' is a byte of a name, as on the card), "." and
// empty components dropped, ".." goes up (never above "/"), no trailing '/'; the result has no
// "." or ".." components. Returns false if the result doesn't fit in `out` (size `n`).
bool path_resolve(const char *cwd, const char *path, char *out, size_t n);

// path_resolve() of the first `len` bytes of `path`.
bool path_resolve_n(const char *cwd, const char *path, size_t len, char *out, size_t n);

// path_resolve() drops how a path ends and takes ".." off as text, so a command asks about the
// path as typed (asdir.h). True if it names a directory and nothing else, as on Linux: it
// ends in '/', or its last component is "." or "..".
bool path_names_dir(const char *path);

// True if its last component, trailing '/' aside, is "." or "..": nothing may be removed or
// moved by such a name.
bool path_ends_in_dots(const char *path);

// The last component of a normalized path ("" for "/").
const char *path_basename(const char *path);

// Where the last part of `path` begins, in a copy that kept its first `kept` bytes; `kept` if it isn't in there.
// Here, not in path.c: scripts ask it in an image without a card too, which has no path.c.
static inline size_t path_name_at(const char *path, size_t kept) {
    const char *slash = strrchr(path, '/');
    size_t at = slash ? (size_t)(slash - path) + 1 : 0;
    return at < kept ? at : kept;
}

// Append "/<name>" to the directory `dir` (absolute, normalized) in `out`; false if too long.
bool path_join(const char *dir, const char *name, char *out, size_t n);

// Check one file name (a single component) that a user or an archive gives, before anything is
// created under it. Returns NULL if it can be created as given, or why not, by Linux's rules
// (#1426): empty, "." or "..", a '/', or over 255 bytes (ext4's limit, which the layer refuses as
// FS_NAMETOOLONG). Every other byte is a name's: ':', control characters, invalid UTF-8.
const char *path_name_check(const char *name);

// The same for a name a remote server or a sender suggests (a download's URL, a mail attachment,
// an IMAP folder), which nobody here chose: control characters (C0, DEL, C1 as UTF-8 or as a
// byte alone) are refused too, as wget and mail clients keep them out.
const char *path_remote_name_check(const char *name);

// The protected paths (docs/design/fs-layout.md §3, core/cardpaths.h), whose changes by root are
// recorded (files_note_change(); permissions.md §7: a list of what to record, no longer a rule,
// since owners and modes keep the others out) and whose contents the editor keeps out of PSRAM:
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
// names match byte for byte ("/SYS", "/sys.", "/sys:", "/sys\\a" and "/sys\x01" are other names, not
// protected). Also true (refuse) for paths too long to check.
bool path_is_protected(const char *path);

// Is `path` an entry in the log directory (/sys/log/<name>) as the card resolves it: the same
// spellings path_is_protected() takes for /sys, and "log" compared the same way? For the file
// layer (fs.c), which yields a log file's readers to its writer by it. False for paths too long
// to check.
bool path_is_in_log_dir(const char *path);

#endif
