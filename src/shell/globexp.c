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

// An option as it stands. A pattern isn't one: its matches get "./" in front.
static bool is_option(const words_t *w, int i) {
    return w->v[i][0] == '-' && !(w->kind[i] & WORD_GLOB);
}

// The arguments [s + 1, e) of a SHELL_GLOB command named w->v[s], with table flags f.
static void command_roles(const words_t *w, int s, int e, unsigned f, unsigned char *role) {
    const char *name = w->v[s];
    bool tar = !strcmp(name, "tar");
    int text = !strcmp(name, "grep") ? s + fileform_grep_text(e - s, &w->v[s]) : -1;
    // A mode word that is a pattern may come to have an f: it must match one name, and so must the next.
    bool mode = tar && s + 1 < e && (w->kind[s + 1] & WORD_GLOB);
    int archive = tar && s + 1 < e && (mode || tar_has_f(w->v[s + 1])) ? s + 2 : -1;
    int last = -1;                          // the last path word
    for (int j = s + 1; j < e; j++) {
        role[j] = j == archive || (mode && j == s + 1) ? GLOB_ROLE_ARCHIVE : GLOB_ROLE_MANY;
        if (j == text || (tar && j == s + 1))
            continue;                       // grep's text, tar's mode word: no path, but a word
        if (is_option(w, j)) {
            role[j] = GLOB_ROLE_MANY;
            if (tar && !strcmp(w->v[j], "-C") && j + 1 < e)
                role[++j] = GLOB_ROLE_DIRECTORY;
            continue;
        }
        last = j;
    }
    // cp's and mv's destination, even as the only path word: `cp *.txt` with two matches would
    // otherwise copy one over the other.
    if ((f & SHELL_GLOB_DEST) && last >= 0)
        role[last] = GLOB_ROLE_DEST;
}

// The next command, stage or redirect of the line from *i on: its words are [*i, the result). *after gets
// the operator before it (WORD_PLAIN: none), *i its first word.
static int next_part(const words_t *w, int *i, word_kind_t *after) {
    int e = *i;
    while (e < w->n && w->v[e])
        e++;
    *after = *i ? word_kind(w, *i - 1) : WORD_PLAIN;
    return e;
}

static bool is_path_of(word_kind_t after) {
    return after == WORD_REDIRECT || after == WORD_APPEND;
}

bool globexp_names(const words_t *w, globexp_what_fn what, void *ctx, unsigned char *role) {
    memset(role, GLOB_ROLE_NONE, (size_t)w->n);
    bool any = false;
    word_kind_t after;
    for (int i = 0, e; i < w->n; i = e + 1) {
        e = next_part(w, &i, &after);
        if (e == i || is_path_of(after) || !(w->kind[i] & WORD_GLOB) ||
            what(ctx, w->v[i], after == WORD_PIPE))
            continue;
        role[i] = GLOB_ROLE_ARG;
        any = true;
    }
    return any;
}

void globexp_roles(const words_t *w, globexp_what_fn what, void *ctx, unsigned char *role) {
    memset(role, GLOB_ROLE_NONE, (size_t)w->n);
    word_kind_t after;
    for (int i = 0, e; i < w->n; i = e + 1) {
        e = next_part(w, &i, &after);
        if (e == i)
            continue;
        if (is_path_of(after)) {            // the path, then (refused by the parser) nothing
            role[i] = GLOB_ROLE_REDIRECT;
            continue;
        }
        unsigned f = what(ctx, w->v[i], after == WORD_PIPE);
        if (f & SHELL_KEEPS && !(f & GLOBEXP_STAGE))
            continue;
        if (f & SHELL_GLOB && !(f & GLOBEXP_STAGE)) {
            command_roles(w, i, e, f, role);
            continue;
        }
        bool card = !f || (f & SHELL_PATH && !(f & GLOBEXP_STAGE));
        for (int j = i + 1; j < e; j++)
            role[j] = card ? GLOB_ROLE_ARG : GLOB_ROLE_TEXT;
        if (f & GLOBEXP_STAGE && !strcmp(w->v[i], "tee")) {     // its path: the word after any -a
            int j = i + 1;
            while (j < e && is_option(w, j))
                j++;
            if (j < e)
                role[j] = GLOB_ROLE_REDIRECT;
        }
    }
}

unsigned globexp_need(const words_t *w, const unsigned char *role) {
    unsigned most = GLOB_ROLE_NONE;
    for (int i = 0; i < w->n; i++)
        if (role[i] > most && w->v[i] && (w->kind[i] & WORD_GLOB))
            most = role[i];
    return most;
}

// --- expansion -----------------------------------------------------------------------------------

// The block: the names, as NUL-terminated strings found by their offsets, then (once the line
// is built) the new word arrays. Offsets rather than pointers while it grows, since it moves.
// Offsets: the matches so far, and a pattern's partial paths while it is walked, so room for
// two lines' worth: a generation of directories and the names found in them (`*/*.log`).
#define GLOB_OFFS_MAX (2 * GLOB_WORDS_MAX)

typedef struct {
    void *under;                    // NULL, for the line runner (globexp.h)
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

// Each directory opened by the walk past the first is counted as this many entries: the card
// finds it again from the root through its ancestors, a lookup in each. A rough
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
        else if (!strcmp(name, ".") || !strcmp(name, ".."))
            continue;
        else if ((!dirs || is_dir) && glob_match(comp, name))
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
        for (; j > first && glob_compare(b->names + b->off[j - 1], b->names + o) > 0;
             j--)
            b->off[j] = b->off[j - 1];
        b->off[j] = o;
    }
}

// Expand the pattern `pat` (a word of the line, written to but put back): its matches are the
// offsets [first, r->n), sorted. False (r->why set) at a limit or a read error.
//
// The parts before the first wildcard are joined as typed. From the first wildcard on, every
// part is matched by reading its directory, a part without wildcards too (by its bytes, as an
// open would find it), but for "." and "..", joined as typed. GLOB_SCAN_MAX counts the entries
// read and a fixed price for each directory opened past the first (§4.5). It doesn't count
// what the card reads to find a directory again (its ancestors, from the root) or the deleted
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
        bool dots = !strcmp(p, ".") || !strcmp(p, "..");    // never listed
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
    r.b->under = NULL;
    r.b->len = 0;
    r.b->cap = GBUF_FIRST;
    // The words that matched: of those typed, so SHELL_WORDS_MAX at most, though the line may have more
    // by now (a command's name was a pattern).
    struct {
        int16_t word, first, count;
    } hit[SHELL_WORDS_MAX];
    int hits = 0, total = w->n;             // no match: the word as typed (§3.4)
    for (int i = 0; i < w->n && !r.why; i++) {
        if (role[i] == GLOB_ROLE_NONE || !w->v[i] || !(w->kind[i] & WORD_GLOB) || hits == SHELL_WORDS_MAX)
            continue;
        const bool soft = role[i] < GLOB_ROLE_MANY;
        const int at = r.n;
        const size_t len = r.b->len;
        int m = 0;
        if (w->kind[i] & WORD_GLOB_QUOTED) {
            say(&r, "mixes a quoted * or ? with a wildcard: ", w->v[i], "");
        } else if (expand(&r, w->v[i], at)) {
            m = r.n - at;
            if (m > 1 && role[i] > GLOB_ROLE_MANY) {
                snprintf(why_buf, sizeof(why_buf), "ambiguous %s: %s", noun(role[i]), w->v[i]);
                r.why = why_buf;
            } else if (m && total + m - 1 > GLOB_WORDS_MAX) {
                say(&r, "too many matches: ", w->v[i], " (256 words in a line at most)");
            }
        }
        if (r.why && soft) {                // as typed, and what was read of it dropped
            r.why = fs->why = NULL;
            r.n = at;
            r.b->len = len;
        } else if (m && !r.why) {
            hit[hits].word = (int16_t)i;
            hit[hits].first = (int16_t)at;
            hit[hits++].count = (int16_t)m;
            total += m - 1;
        }
    }
    if (r.why || !hits) {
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
    for (int i = 0, h = 0; i < w->n; i++) {
        if (h == hits || hit[h].word != i) {
            v[n] = w->v[i];
            kind[n++] = w->kind[i];
            continue;
        }
        const int from = hit[h].first, count = hit[h].count;
        h++;
        for (int k = 0; k < count; k++) {
            v[n] = b->names + b->off[from + k];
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
