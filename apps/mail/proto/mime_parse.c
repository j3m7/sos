// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The part structure of a stored message (see mime.h; docs/design/email-mime.md §3). The walker
// reads the stream a line at a time and never holds more than one header line.
//
// It keeps a stack of open containers ("frames"): the message itself at the bottom, then each
// multipart and message/rfc822 part it is inside. A frame that is a message (the bottom one, or
// a message/rfc822 part) first reads its inner message's header; if that says multipart, the
// frame takes its boundary and its parts are the frame's children (IMAP numbers them n.1, n.2),
// else the inner body is one leaf, n.1. A multipart part pushes a frame of its own. A boundary
// line ends whatever is open above the frame it belongs to (a missing inner close is forgiven).
// A multipart's body runs to the boundary that ends it in its parent (its epilogue included),
// so it is reported then, after its children.

#include "proto/mime.h"

#include <stdio.h>
#include <string.h>

#define CAND_MAX  (2 + MIME_BOUNDARY_MAX + 2)   // "--" boundary "--": what a boundary line holds
#define POOL_SIZE 256                           // the frames' type, charset and name strings
#define TYPE_KEPT 24                            // a container's type bytes always room for

enum { M_HDR, M_BODY, M_SKIP };                         // what the current line is
enum { F_ENV_HDR, F_ENV_LEAF, F_PRE, F_IN, F_EPI };     // a frame's state

typedef struct {
    uint64_t body_start;
    uint32_t children;
    uint16_t pool_at;           // its type, charset and name in the pool, NUL-terminated
    uint8_t numlen;             // its number is fnum[0..numlen)
    uint8_t depth, state, blen, cte;
    bool attachment, multipart, digest;
    char boundary[MIME_BOUNDARY_MAX + 1];
} frame_t;

struct mime_parse {
    mime_part_fn on_part;
    void *arg;
    uint64_t pos;               // the stream offset of the next byte
    uint64_t prev_break;        // where the line break before the current line started
    frame_t f[MIME_DEPTH_MAX];
    uint8_t nf;                 // frames open
    uint8_t mode;
    bool hdr_inner;             // the header read is the top frame's inner message's
    bool have_ct, name_from_cd;
    bool done;
    uint8_t sblen;              // the boundary the header named (in the frame it'd go to)
    mime_part_t cur;            // the entity whose header or body is being read
    char fnum[MIME_PART_NUM_MAX];
    uint16_t pool_n;
    char pool[POOL_SIZE];
    // The current line.
    bool last_cr;               // the byte before was CR
    bool at_bol;                // at a line start (header mode)
    bool field_on;              // a header field is pending in line[]
    bool dead;                  // the line can't be a boundary line
    uint8_t phys;               // bytes in the line, up to 2
    uint8_t cand_n, cand_trim;  // the line's first bytes; trim: up to the last non-blank
    char cand[CAND_MAX];
    uint16_t line_n;
    char line[MIME_HDR_LINE_MAX];
};

_Static_assert(POOL_SIZE >= MIME_DEPTH_MAX * (3 + TYPE_KEPT) + 32, "the pool holds the types");

size_t mime_parse_size(void) {
    return sizeof(mime_parse_t);
}

// --- frames -------------------------------------------------------------------------------------

// Stores s in the pool, cut on a UTF-8 boundary if need be, leaving room for `later` more NULs
// of this frame and, for every frame that could still open above it, three NULs and
// TYPE_KEPT bytes of its type: every container's type is kept (cut at worst), names and
// charsets as room allows.
static void pool_put(mime_parse_t *p, const char *s, size_t later, size_t index) {
    size_t reserve = 1 + later + (3 + TYPE_KEPT) * (MIME_DEPTH_MAX - 1 - index);
    size_t room = POOL_SIZE - p->pool_n;
    size_t n = strlen(s), avail = room > reserve ? room - reserve : 0;
    if (n > avail) {
        n = avail;
        while (n > 0 && ((uint8_t)s[n] & 0xc0) == 0x80)
            n--;
    }
    memcpy(p->pool + p->pool_n, s, n);
    p->pool_n = (uint16_t)(p->pool_n + n);
    p->pool[p->pool_n++] = '\0';
}

// The frame's strings from cur.
static void frame_strings(mime_parse_t *p, frame_t *fr, size_t index) {
    p->pool_n = (uint16_t)fr->pool_at;
    pool_put(p, p->cur.type, 2, index);
    pool_put(p, p->cur.charset, 1, index);
    pool_put(p, p->cur.name, 0, index);
}

static void copy_str(char *dst, size_t cap, const char *src) {
    size_t n = strlen(src);
    if (n >= cap)
        n = cap - 1;
    memcpy(dst, src, n);
    dst[n] = '\0';
}

static uint64_t max64(uint64_t a, uint64_t b) {
    return a > b ? a : b;
}

// Reports the top frame, its body ending at `end` (or its start); returns where it ended.
static uint64_t pop_frame(mime_parse_t *p, uint64_t end) {
    frame_t *fr = &p->f[p->nf - 1];
    mime_part_t r;
    memset(&r, 0, sizeof(r));
    memcpy(r.num, p->fnum, fr->numlen);
    const char *s = p->pool + fr->pool_at;
    copy_str(r.type, sizeof(r.type), s);
    s += strlen(s) + 1;
    copy_str(r.charset, sizeof(r.charset), s);
    s += strlen(s) + 1;
    copy_str(r.name, sizeof(r.name), s);
    r.cte = (mime_cte_t)fr->cte;
    r.attachment = fr->attachment;
    r.multipart = fr->multipart;
    r.depth = fr->depth;
    r.body_start = fr->body_start;
    r.body_end = max64(fr->body_start, end);
    p->pool_n = fr->pool_at;
    p->nf--;
    p->on_part(p->arg, &r);
    return r.body_end;
}

// The number "<prefix>.<k>" (or "<k>" under the message) into cur.num; false if it doesn't fit.
static bool child_num(mime_parse_t *p, const frame_t *fr, uint32_t k) {
    char *num = p->cur.num;
    memcpy(num, p->fnum, fr->numlen);
    int n = snprintf(num + fr->numlen, sizeof(p->cur.num) - fr->numlen, "%s%lu",
                     fr->numlen ? "." : "", (unsigned long)k);
    return n > 0 && (size_t)n < sizeof(p->cur.num) - fr->numlen;
}

// Ready cur for a new entity's header.
static void cur_reset(mime_parse_t *p, const char *type, uint8_t depth) {
    memset(&p->cur, 0, sizeof(p->cur));
    copy_str(p->cur.type, sizeof(p->cur.type), type);
    p->cur.depth = depth;
    p->have_ct = p->name_from_cd = false;
    p->sblen = 0;
    p->mode = M_HDR;
    p->field_on = false;
    p->line_n = 0;
    p->at_bol = true;
}

static void start_child(mime_parse_t *p, frame_t *fr) {
    fr->children++;
    cur_reset(p, fr->digest ? "message/rfc822" : "text/plain", (uint8_t)(fr->depth + 1));
    if (!child_num(p, fr, fr->children))
        p->cur.opaque = true;           // a number too long to name it: not opened
    p->hdr_inner = false;
}

// Where the boundary the header names goes: the frame the entity would open (none at the depth
// limit), or for an inner message, the frame waiting for it.
static frame_t *boundary_slot(mime_parse_t *p) {
    if (p->hdr_inner)
        return &p->f[p->nf - 1];
    return p->nf < MIME_DEPTH_MAX ? &p->f[p->nf] : NULL;
}

static void report_leaf(mime_parse_t *p, uint64_t end) {
    p->cur.body_end = max64(p->cur.body_start, end);
    p->mode = M_SKIP;
    p->on_part(p->arg, &p->cur);
}

static bool is_multipart(const char *type) {
    return !strncmp(type, "multipart/", 10);
}

static bool is_message(const char *type) {
    return !strcmp(type, "message/rfc822") || !strcmp(type, "message/global");
}

// The header just read ends; the body starts at `at`.
static void header_end(mime_parse_t *p, uint64_t at) {
    mime_part_t *c = &p->cur;
    bool mp = is_multipart(c->type) && p->sblen > 0;
    if (p->hdr_inner && p->nf > 0) {    // (an inner header always has its frame)
        uint8_t index = (uint8_t)(p->nf - 1);
        frame_t *fr = &p->f[index];
        p->hdr_inner = false;
        if (index == 0) {               // the message itself: described by this header
            fr->body_start = at;
            fr->cte = (uint8_t)c->cte;
            fr->attachment = c->attachment;
            fr->multipart = mp;
            frame_strings(p, fr, index);
        }
        if (mp) {
            fr->state = F_PRE;
            fr->blen = p->sblen;
            fr->digest = !strcmp(c->type, "multipart/digest");
            p->mode = M_SKIP;
            return;
        }
        fr->state = F_ENV_LEAF;
        if (!child_num(p, fr, 1))
            c->opaque = true;
        c->depth = (uint8_t)(fr->depth + 1);
        c->body_start = at;
        p->mode = M_BODY;
        return;
    }
    bool msg = is_message(c->type);
    if ((mp || msg) && !c->opaque && p->nf < MIME_DEPTH_MAX) {
        uint8_t index = p->nf;
        frame_t *fr = &p->f[index];
        fr->body_start = at;
        fr->children = 0;
        fr->depth = c->depth;
        fr->cte = (uint8_t)c->cte;
        fr->attachment = c->attachment;
        fr->multipart = true;
        fr->numlen = (uint8_t)strlen(c->num);
        memcpy(p->fnum, c->num, fr->numlen);
        fr->pool_at = p->pool_n;
        frame_strings(p, fr, index);
        p->nf++;
        if (mp) {
            fr->state = F_PRE;
            fr->blen = p->sblen;
            fr->digest = !strcmp(c->type, "multipart/digest");
            p->mode = M_SKIP;
        } else {
            fr->state = F_ENV_HDR;
            fr->blen = 0;
            fr->digest = false;
            cur_reset(p, "text/plain", 0);
            p->hdr_inner = true;
        }
        return;
    }
    if (!c->opaque)                     // a container past the depth limit isn't opened
        c->opaque = (is_multipart(c->type) || msg) && p->nf >= MIME_DEPTH_MAX;
    c->body_start = at;
    p->mode = M_BODY;
}

// --- header fields ------------------------------------------------------------------------------

static bool field_is(const char *line, size_t n, const char *name) {
    size_t k = strlen(name);
    if (n < k)
        return false;
    for (size_t i = 0; i < k; i++) {
        char ch = line[i];
        if ((ch >= 'A' && ch <= 'Z' ? ch - 'A' + 'a' : ch) != name[i])
            return false;
    }
    return true;
}

// The pending field in line[]: Content-Type, Content-Transfer-Encoding and
// Content-Disposition into cur; the rest ignored.
static void apply_field(mime_parse_t *p) {
    if (!p->field_on || !p->line_n)
        return;
    p->field_on = false;
    p->line[p->line_n] = '\0';
    char *colon = memchr(p->line, ':', p->line_n);
    if (!colon)
        return;
    size_t n = (size_t)(colon - p->line);
    while (n && (p->line[n - 1] == ' ' || p->line[n - 1] == '\t'))
        n--;
    const char *v = colon + 1;
    mime_part_t *c = &p->cur;
    char tok[64];
    if (n == 12 && field_is(p->line, n, "content-type")) {
        if (p->have_ct)
            return;                     // the first one counts
        p->have_ct = true;
        if (!mime_hdr_token(v, tok, sizeof(tok)) || !strchr(tok, '/') || tok[0] == '/')
            return;                     // not a type: the default stands (RFC 2045 §5.2)
        copy_str(c->type, sizeof(c->type), tok);
        if (!mime_hdr_param(v, "charset", c->charset, sizeof(c->charset)))
            c->charset[0] = '\0';
        if (!p->name_from_cd && !mime_hdr_param(v, "name", c->name, sizeof(c->name)))
            c->name[0] = '\0';
        frame_t *slot = boundary_slot(p);
        char b[MIME_BOUNDARY_MAX + 2];
        if (slot && mime_hdr_param_raw(v, "boundary", b, sizeof(b))) {
            size_t bl = strlen(b);
            while (bl && (b[bl - 1] == ' ' || b[bl - 1] == '\t'))
                b[--bl] = '\0';        // RFC 2046 forbids it; lines are matched trimmed
            if (bl && bl <= MIME_BOUNDARY_MAX) {
                memcpy(slot->boundary, b, bl + 1);
                p->sblen = (uint8_t)bl;
            }
        }
    } else if (n == 25 && field_is(p->line, n, "content-transfer-encoding")) {
        mime_hdr_token(v, tok, sizeof(tok));
        c->cte = !strcmp(tok, "7bit") ? MIME_CTE_7BIT : !strcmp(tok, "8bit") ? MIME_CTE_8BIT
               : !strcmp(tok, "binary") ? MIME_CTE_BINARY
               : !strcmp(tok, "quoted-printable") ? MIME_CTE_QP
               : !strcmp(tok, "base64") ? MIME_CTE_BASE64 : MIME_CTE_OTHER;
        if (!tok[0])
            c->cte = MIME_CTE_7BIT;
    } else if (n == 19 && field_is(p->line, n, "content-disposition")) {
        mime_hdr_token(v, tok, sizeof(tok));
        c->attachment = !strcmp(tok, "attachment");
        char name[sizeof(c->name)];
        if (mime_hdr_param(v, "filename", name, sizeof(name))) {
            memcpy(c->name, name, sizeof(name));
            p->name_from_cd = true;
        }
    }
}

// --- lines --------------------------------------------------------------------------------------

// The innermost open multipart whose boundary the line is: its index, or -1.
static int match_boundary(const mime_parse_t *p, bool *close) {
    if (p->dead || p->cand_trim < 3)
        return -1;
    size_t t = p->cand_trim;
    for (int k = p->nf - 1; k >= 0; k--) {
        const frame_t *fr = &p->f[k];
        if (fr->state != F_PRE && fr->state != F_IN)
            continue;
        size_t bl = fr->blen;
        if ((t == bl + 2 || (t == bl + 4 && p->cand[bl + 2] == '-' && p->cand[bl + 3] == '-'))
            && !memcmp(p->cand + 2, fr->boundary, bl)) {
            *close = t == bl + 4;
            return k;
        }
    }
    return -1;
}

// The line is frame k's boundary; the line break before it starts at pb. What ends here ends at
// pb (an empty body where it starts), and each container holds what ended inside it.
static void on_boundary(mime_parse_t *p, int k, bool close, uint64_t pb) {
    // A header cut short: the entity has no body (twice for a message/rfc822 part: its own
    // header, then its message's).
    while (p->mode == M_HDR) {
        p->field_on = false;
        p->line_n = 0;
        header_end(p, max64(pb, p->f[p->nf - 1].body_start));
    }
    uint64_t end = pb;
    if (p->mode == M_BODY) {
        report_leaf(p, end);
        end = max64(end, p->cur.body_end);
    }
    while (p->nf - 1 > k)
        end = pop_frame(p, end);
    frame_t *fr = &p->f[k];
    if (close) {
        fr->state = F_EPI;
        p->mode = M_SKIP;
    } else {
        fr->state = F_IN;
        start_child(p, fr);
    }
}

// The line ends; its line break starts at brk (p->pos is past it).
static void line_end(mime_parse_t *p, uint64_t brk) {
    bool close = false;
    int k = match_boundary(p, &close);
    if (k >= 0) {
        on_boundary(p, k, close, p->prev_break);
    } else if (p->mode == M_HDR) {
        if (p->phys == 0 || (p->phys == 1 && p->last_cr)) {    // the empty line
            apply_field(p);
            p->line_n = 0;
            header_end(p, p->pos);
        } else if (p->field_on && p->line_n && p->last_cr && p->line[p->line_n - 1] == '\r') {
            p->line_n--;                // unfolding drops the line break
        }
    }
    p->at_bol = true;
    p->prev_break = brk;
    p->phys = 0;
    p->cand_n = p->cand_trim = 0;
    p->dead = false;
}

static void hdr_byte(mime_parse_t *p, uint8_t c) {
    if (p->at_bol) {
        p->at_bol = false;
        if (c != ' ' && c != '\t') {    // not a continuation: a new field
            apply_field(p);
            p->line_n = 0;
            p->field_on = true;
        }
    }
    if (p->field_on && c && p->line_n < MIME_HDR_LINE_MAX - 1)
        p->line[p->line_n++] = (char)c;
}

static void byte(mime_parse_t *p, uint8_t c) {
    if (p->phys < 2)
        p->phys++;
    if (!p->dead) {
        if (p->cand_n < 2) {
            if (c == '-')
                p->cand[p->cand_n++] = '-';
            else
                p->dead = true;
        } else if (c == ' ' || c == '\t' || c == '\r') {
            if (p->cand_n < CAND_MAX)
                p->cand[p->cand_n++] = (char)c;
        } else if (p->cand_n < CAND_MAX) {
            p->cand[p->cand_n++] = (char)c;
            p->cand_trim = p->cand_n;
        } else {
            p->dead = true;
        }
    }
    if (p->mode == M_HDR)
        hdr_byte(p, c);
}

// --- the interface ------------------------------------------------------------------------------

void mime_parse_init(mime_parse_t *p, mime_part_fn on_part, void *arg) {
    memset(p, 0, sizeof(*p));
    p->on_part = on_part;
    p->arg = arg;
    p->nf = 1;
    p->f[0].state = F_ENV_HDR;
    cur_reset(p, "text/plain", 0);
    p->hdr_inner = true;
}

void mime_parse_feed(mime_parse_t *p, const uint8_t *in, size_t n) {
    if (p->done)
        return;
    size_t i = 0;
    while (i < n) {
        uint8_t c = in[i];
        if (c == '\n') {
            uint64_t brk = p->last_cr ? p->pos - 1 : p->pos;
            p->pos++;
            i++;
            line_end(p, brk);
            p->last_cr = false;
            continue;
        }
        if (p->dead && p->mode != M_HDR) {
            // A body line that can't be a boundary: on to its end.
            const uint8_t *lf = memchr(in + i, '\n', n - i);
            size_t k = lf ? (size_t)(lf - in) : n;
            p->last_cr = in[k - 1] == '\r';
            p->pos += k - i;
            p->phys = 2;
            i = k;
            continue;
        }
        byte(p, c);
        p->last_cr = c == '\r';
        p->pos++;
        i++;
    }
}

void mime_parse_end(mime_parse_t *p) {
    if (p->done)
        return;
    if (p->phys)                        // a last line with no line break
        line_end(p, p->pos);
    while (p->mode == M_HDR) {          // as in on_boundary()
        apply_field(p);
        header_end(p, p->pos);
    }
    if (p->mode == M_BODY)
        report_leaf(p, p->pos);
    while (p->nf)
        (void)pop_frame(p, p->pos);
    p->done = true;
}
