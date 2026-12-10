// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// See globexp.h.

#include "shell/globexp.h"

#include "core/heaptag.h"
#include "shell/fileform.h"
#include "shell/shell.h"

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

// --- roles ---------------------------------------------------------------------------------------

// tar's mode word (tar.c's parse_mode()): an archive word follows when it has an f.
static bool tar_has_f(const char *mode) {
    if (*mode == '-')
        mode++;
    return strchr(mode, 'f') != NULL;
}

// The arguments [s + 1, e) of a SHELL_GLOB command named w->v[s], with table flags f.
static void command_roles(const words_t *w, int s, int e, unsigned f, unsigned char *role) {
    const char *name = w->v[s];
    bool tar = !strcmp(name, "tar");
    int text = !strcmp(name, "grep") ? s + fileform_grep_text(e - s, &w->v[s]) : -1;
    int archive = tar && s + 1 < e && tar_has_f(w->v[s + 1]) ? s + 2 : -1;
    int last = -1;                          // the last path word
    for (int j = s + 1; j < e; j++) {
        if (j == text || (tar && j == s + 1))
            continue;                       // grep's text, tar's mode word
        if (w->v[j][0] == '-') {            // an option is never expanded
            if (tar && !strcmp(w->v[j], "-C") && j + 1 < e)
                role[++j] = GLOB_ROLE_DIRECTORY;
            continue;
        }
        role[j] = j == archive ? GLOB_ROLE_ARCHIVE : GLOB_ROLE_MANY;
        last = j;
    }
    // cp's and mv's destination, even as the only path word: `cp *.txt` with two matches would
    // otherwise copy one over the other.
    if ((f & SHELL_GLOB_DEST) && last >= 0)
        role[last] = GLOB_ROLE_DEST;
}

void globexp_roles(const words_t *w, globexp_what_fn what, void *ctx, unsigned char *role) {
    memset(role, GLOB_ROLE_NONE, (size_t)w->n);
    int i = 0;
    bool after_pipe = false, after_redirect = false;
    while (i < w->n) {
        int e = i;                          // the plain words [i, e), then an operator or the end
        while (e < w->n && w->v[e])
            e++;
        if (after_redirect) {               // the path, then (refused by the parser) nothing
            if (e > i)
                role[i] = GLOB_ROLE_REDIRECT;
        } else if (e > i) {
            unsigned f = what(ctx, w->v[i], after_pipe);
            if (f & GLOBEXP_STAGE) {
                if (!strcmp(w->v[i], "tee")) {          // its path: the word after any -a
                    int j = i + 1;
                    while (j < e && w->v[j][0] == '-')
                        j++;
                    if (j < e)
                        role[j] = GLOB_ROLE_REDIRECT;
                }
            } else if (f & SHELL_GLOB) {
                command_roles(w, i, e, f, role);
            }
        }
        if (e >= w->n)
            break;
        word_kind_t k = word_kind(w, e);
        after_pipe = k == WORD_PIPE;
        after_redirect = k == WORD_REDIRECT || k == WORD_APPEND;
        i = e + 1;
    }
}

bool globexp_any(const words_t *w, const unsigned char *role) {
    for (int i = 0; i < w->n; i++)
        if (role[i] != GLOB_ROLE_NONE && w->v[i] && (w->kind[i] & WORD_GLOB))
            return true;
    return false;
}

// --- expansion -----------------------------------------------------------------------------------

// The block: the names, as NUL-terminated strings found by their offsets, then (once the line
// is built) the new word arrays. Offsets rather than pointers while it grows, since it moves.
// Offsets: the matches so far, and a pattern's partial paths while it is walked, so room for
// two lines' worth: a generation of directories and the names found in them (`*/*.log`).
#define GLOB_OFFS_MAX (2 * GLOB_WORDS_MAX)

typedef struct {
    uint16_t off[GLOB_OFFS_MAX];    // each match's (or partial path's) start in names
    size_t len;                     // bytes of names used
    size_t cap;                     // bytes of names allocated
    char names[];
} gbuf_t;

#define GBUF_FIRST 512              // names bytes allocated at first

typedef struct {
    gbuf_t *b;
    glob_fs_t *fs;
    const char *pat;                // the pattern being expanded, for messages
    char *cut;                      // the '/' made a NUL in pat while a part is matched
    unsigned scanned;               // directory entries counted so far (the line's)
    unsigned charge;                // counted for each directory opened past the first
    int n;                          // offsets in use
    const char *why;
} run_t;

static char why_buf[96 + SHELL_LINE_MAX];

// r->why: `before`, the word, `after`.
static void say(run_t *r, const char *before, const char *word, const char *after) {
    if (r->cut && word == r->pat)
        *r->cut = '/';                      // the whole pattern
    snprintf(why_buf, sizeof(why_buf), "%s%s%s", before, word, after);
    if (r->cut && word == r->pat)
        *r->cut = '\0';
    r->why = why_buf;
}

// Room for `need` more bytes of names; false (r->why set) at the limit or with no memory.
static bool room(run_t *r, size_t need) {
    gbuf_t *b = r->b;
    if (b->len + need <= b->cap)
        return true;
    if (b->len + need > GLOB_BYTES_MAX) {
        say(r, "too many matches: ", r->pat, " (8 KB of names in a line at most)");
        return false;
    }
    size_t cap = b->cap * 2;
    while (cap < b->len + need)
        cap *= 2;
    if (cap > GLOB_BYTES_MAX)
        cap = GLOB_BYTES_MAX;
    // In the pool it grows within the pool, never into SRAM (psram.md §4.2); in SRAM it leaves
    // HEAP_RESERVE (#541). Refused either way, the same message, and b is still there.
    gbuf_t *nb = heap_realloc_or_reclaim(HEAP_EDIT, b, offsetof(gbuf_t, names) + cap);
    if (!nb) {
        say(r, "not enough free memory to expand ", r->pat, "");
        return false;
    }
    nb->cap = cap;
    r->b = nb;
    return true;
}

// Append a new string: the string at offset `prefix` (or none, -1), a '/' if both it and `name`
// are non-empty and it doesn't end in one, `name` (nlen bytes), then `tail`. Its offset joins
// the list. False (r->why set) at a limit.
static bool push(run_t *r, int prefix, const char *name, size_t nlen, const char *tail) {
    size_t plen = prefix >= 0 ? strlen(r->b->names + prefix) : 0;
    bool slash = plen && nlen && r->b->names[prefix + (int)plen - 1] != '/';
    size_t tlen = strlen(tail);
    if (r->n >= GLOB_OFFS_MAX) {
        say(r, "too many matches: ", r->pat, " (256 words in a line at most)");
        return false;
    }
    if (!room(r, plen + slash + nlen + tlen + 1))
        return false;
    gbuf_t *b = r->b;                       // after room(): it may have moved
    char *d = b->names + b->len;
    if (plen)
        memmove(d, b->names + prefix, plen);    // from earlier in the block: never overlapping
    d[plen] = '/';
    memcpy(d + plen + slash, name, nlen);
    memcpy(d + plen + slash + nlen, tail, tlen + 1);
    b->off[r->n++] = (uint16_t)b->len;
    b->len += plen + slash + nlen + tlen + 1;
    return true;
}

// Offsets [from, r->n) replace [first, from): the strings of the new generation are moved down
// over the old one's, which come just before them in the block.
static void replace(run_t *r, int first, int from) {
    if (from == first)
        return;
    gbuf_t *b = r->b;
    size_t dst = b->off[first];
    size_t src = from < r->n ? b->off[from] : b->len;
    size_t delta = src - dst;
    memmove(b->names + dst, b->names + src, b->len - src);
    b->len -= delta;
    for (int k = from; k < r->n; k++)
        b->off[first + k - from] = (uint16_t)(b->off[k] - delta);
    r->n = first + (r->n - from);
}

static bool all_digits(const char *s) {
    if (!*s)
        return false;
    for (; *s; s++)
        if (*s < '0' || *s > '9')
            return false;
    return true;
}

// Match g as "./<match>": a new string, the old one left unused.
static bool dot_slash(run_t *r, int g) {
    size_t mlen = strlen(r->b->names + r->b->off[g]);
    if (!room(r, mlen + 3))
        return false;
    gbuf_t *b = r->b;
    char *d = b->names + b->len;
    memmove(d + 2, b->names + b->off[g], mlen + 1);     // from before it: never overlapping
    d[0] = '.';
    d[1] = '/';
    b->off[g] = (uint16_t)b->len;
    b->len += mlen + 3;
    return true;
}

// Count n directory entries read; false (r->why set) past GLOB_SCAN_MAX.
static bool counted(run_t *r, unsigned n) {
    r->scanned += n;
    if (r->scanned <= GLOB_SCAN_MAX)
        return true;
    say(r, "too many names to read: ", r->pat, " (1024 directory entries in a line at most)");
    return false;
}

// Each directory opened by the walk past the first is counted as this many entries: FatFs
// finds it again from the root through its ancestors, which it caches only in part. A rough
// price, so `*/*.c` over a few dozen directories still runs; the reader's 2 s stop is what
// bounds the time (§4.5).
#define GLOB_OPEN_COST 16

// Read the directory at offset `dir` for the names matching `comp` (NUL-terminated), pushed
// after it. `dirs`: directories only; `slash`: with a '/' after them.
static bool read_dir(run_t *r, int dir, const char *comp, bool dirs, bool slash) {
    glob_fs_t *fs = r->fs;
    if (!counted(r, r->charge))
        return false;
    r->charge = GLOB_OPEN_COST;
    glob_open_t o = fs->open(fs, r->b->names + r->b->off[dir]);
    if (o == GLOB_OPEN_FAILED) {
        say(r, "", fs->why, "");
        return false;
    }
    if (o == GLOB_OPEN_NONE)
        return true;                        // no such directory: no matches from it (§3.4)
    bool ok = true, is_dir = false;
    const char *name;
    while (ok && (name = fs->next(fs, &is_dir)) != NULL) {
        if (!counted(r, 1))
            ok = false;
        else if (!strcmp(name, "?") || !strcmp(name, ".") || !strcmp(name, ".."))
            continue;                       // "?": a name too long for FatFs to return (§3.2)
        else if ((!dirs || is_dir) && glob_match(comp, name, fs->fold))
            ok = push(r, r->b->off[dir], name, strlen(name), slash ? "/" : "");
    }
    if (ok && fs->why) {                    // a read error: never a partial list
        say(r, "", fs->why, "");
        ok = false;
    }
    fs->close(fs);
    return ok;
}

static void sort(run_t *r, int first) {
    gbuf_t *b = r->b;
    for (int i = first + 1; i < r->n; i++) {
        uint16_t o = b->off[i];
        int j = i;
        for (; j > first && glob_compare(b->names + b->off[j - 1], b->names + o, r->fs->fold) > 0;
             j--)
            b->off[j] = b->off[j - 1];
        b->off[j] = o;
    }
}

// Expand the pattern `pat` (a word of the line, written to but put back): its matches are the
// offsets [first, r->n), sorted. False (r->why set) at a limit or a read error.
//
// The parts before the first wildcard are joined as typed. From the first wildcard on, every
// part is matched by reading its directory, a part without wildcards too (case folded, as an
// open would find it), but for "." and "..", joined as typed. GLOB_SCAN_MAX counts the entries
// read and a fixed price for each directory opened past the first (§4.5). It doesn't count
// what FatFs reads to find a directory again (its ancestors, from the root) or the deleted
// entries it skips: the reader's 2 s stop (glob_fs.c) is the bound on time under the watchdog.
static bool expand(run_t *r, char *pat, int first) {
    r->pat = pat;
    r->cut = NULL;
    bool dir_only = pat[strlen(pat) - 1] == '/';
    if (!push(r, -1, pat[0] == '/' ? "/" : "", pat[0] == '/', ""))
        return false;
    char *p = pat;
    while (*p == '/')
        p++;
    bool wild = false;
    r->charge = 0;                          // the first directory opened is free
    while (*p) {
        char *end = strchr(p, '/');
        char *next = end ? end : p + strlen(p);
        while (*next == '/')
            next++;
        bool last = !*next;
        if (end) {
            *end = '\0';                    // the part, NUL-terminated for the matcher
            r->cut = end;
        }
        int from = r->n;
        bool ok = true;
        wild = wild || glob_has_wildcard(p);
        bool dots = !strcmp(p, ".") || !strcmp(p, "..");    // no entries of their own (exFAT)
        if (wild && !dots) {
            for (int g = first; ok && g < from; g++)
                ok = read_dir(r, g, p, !last || dir_only, last && dir_only);
        } else {
            for (int g = first; ok && g < from; g++)
                ok = push(r, r->b->off[g], p, strlen(p), "");
        }
        if (end)
            *end = '/';
        r->cut = NULL;
        if (!ok)
            return false;
        replace(r, first, from);
        if (r->n == first)
            return true;                    // nothing left to follow
        p = next;
    }
    sort(r, first);                         // by the names, before any ./ (§3.3)
    // A relative match that reads as an option or a count: ./ in front (§3.3).
    for (int g = first; pat[0] != '/' && g < r->n; g++) {
        const char *m = r->b->names + r->b->off[g];
        if ((m[0] == '-' || all_digits(m)) && !dot_slash(r, g))
            return false;
    }
    return true;
}

static const char *noun(unsigned char role) {
    return role == GLOB_ROLE_ARCHIVE     ? "archive"
           : role == GLOB_ROLE_DIRECTORY ? "directory"
           : role == GLOB_ROLE_DEST      ? "destination"
                                         : "redirect";
}

const char *globexp_run(words_t *w, const unsigned char *role, glob_fs_t *fs, void **block) {
    *block = NULL;
    run_t r = {.fs = fs};
    // Bulk (docs/design/psram.md §5): names and the line's new words, read by the commands on
    // core 0's main loop; the jobs that keep a name copy it, so the block is never a file's
    // buffer (§3.2). In the pool it grows there; a fallback leaves HEAP_RESERVE (#541), as before.
    r.b = heap_alloc_or_reclaim_in(HEAP_EDIT, HEAP_BULK, offsetof(gbuf_t, names) + GBUF_FIRST);
    if (!r.b)
        return "not enough free memory to expand the line's patterns";
    r.b->len = 0;
    r.b->cap = GBUF_FIRST;
    int first[SHELL_WORDS_MAX], count[SHELL_WORDS_MAX];
    int total = 0, matched = 0;
    for (int i = 0; i < w->n; i++) {
        first[i] = -1;
        count[i] = 0;
        if (role[i] == GLOB_ROLE_NONE || !w->v[i] || !(w->kind[i] & WORD_GLOB)) {
            total++;
            continue;
        }
        if (w->kind[i] & WORD_GLOB_QUOTED) {
            say(&r, "mixes a quoted * or ? with a wildcard: ", w->v[i], "");
            break;
        }
        int at = r.n;
        if (!expand(&r, w->v[i], at))
            break;
        int m = r.n - at;
        if (m > 1 && role[i] != GLOB_ROLE_MANY) {
            snprintf(why_buf, sizeof(why_buf), "ambiguous %s: %s", noun(role[i]), w->v[i]);
            r.why = why_buf;
            break;
        }
        if (m) {
            first[i] = at;
            count[i] = m;
            matched++;
        }
        total += m ? m : 1;                 // no match: the word as typed (§3.4)
        if (total > GLOB_WORDS_MAX) {
            say(&r, "too many matches: ", w->v[i], " (256 words in a line at most)");
            break;
        }
    }
    if (!r.why && total > GLOB_WORDS_MAX)   // plain words count too (§6)
        say(&r, "too many words once expanded", "", " (256 in a line at most)");
    if (r.why || !matched) {
        heap_release(HEAP_EDIT, r.b);
        return r.why;
    }
    // The new arrays after the names: v (cap + 1 pointers), then kind (cap bytes), with the
    // three words fileform_rewrite() adds.
    int cap = total + 3;
    size_t at = (r.b->len + sizeof(char *) - 1) & ~(sizeof(char *) - 1);
    size_t size = offsetof(gbuf_t, names) + at + (size_t)(cap + 1) * sizeof(char *) + (size_t)cap;
    gbuf_t *b = heap_realloc_or_reclaim(HEAP_EDIT, r.b, size);
    if (!b) {
        heap_release(HEAP_EDIT, r.b);
        return "not enough free memory to expand the line's patterns";
    }
    char **v = (char **)(void *)(b->names + at);    // aligned above
    unsigned char *kind = (unsigned char *)(v + cap + 1);
    int n = 0;
    for (int i = 0; i < w->n; i++) {
        if (first[i] < 0) {
            v[n] = w->v[i];
            kind[n++] = w->kind[i];
            continue;
        }
        for (int k = 0; k < count[i]; k++) {
            v[n] = b->names + b->off[first[i] + k];
            kind[n++] = WORD_PLAIN;         // plain words, never patterns again (§3.3)
        }
    }
    v[n] = NULL;
    w->v = v;
    w->kind = kind;
    w->n = n;
    w->cap = cap;
    *block = b;
    return NULL;
}
