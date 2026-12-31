// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A folder's mail on the card (see store.h).

#include "store.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "proto/imap.h"
#include "proto/maildir.h"

static const char magic[] = "SOSMST3\n";
#define MAGIC_LEN 8

static void put4(uint8_t *p, uint32_t v) {
    for (int i = 0; i < 4; i++)
        p[i] = (uint8_t)(v >> (8 * i));
}

static uint32_t get4(const uint8_t *p) {
    return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

// --- whole files ---------------------------------------------------------------------------------------

// Up to cap bytes of the file; -1: errno.
static long read_file(const char *path, uint8_t *to, size_t cap) {
    int fd = open(path, O_RDONLY);
    if (fd < 0)
        return -1;
    size_t n = 0;
    while (n < cap) {
        ssize_t k = read(fd, to + n, cap - n);
        if (k < 0) {
            int e = errno;
            close(fd);
            errno = e;
            return -1;
        }
        if (!k)
            break;
        n += (size_t)k;
    }
    close(fd);
    return (long)n;
}

// The whole file in one step: beside it, then renamed over it.
bool store_write(const char *path, const uint8_t *b, size_t n) {
    char tmp[STORE_PATH + 8];
    if (snprintf(tmp, sizeof tmp, "%s.part", path) >= (int)sizeof tmp) {
        errno = ENAMETOOLONG;
        return false;
    }
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0)
        return false;
    bool ok = true;
    for (size_t at = 0; ok && at < n;) {
        ssize_t k = write(fd, b + at, n - at);
        if (k <= 0) {
            ok = false;
            if (!k)
                errno = ENOSPC;
        } else {
            at += (size_t)k;
        }
    }
    int e = errno;
    if (close(fd) < 0 && ok) {
        ok = false;
        e = errno;
    }
    if (ok && rename(tmp, path) == 0)
        return true;
    if (ok)
        e = errno;
    unlink(tmp);
    errno = e;
    return false;
}

bool store_make_dirs(const char *path) {
    char p[STORE_PATH];
    size_t n = strlen(path);
    if (n >= sizeof p) {
        errno = ENAMETOOLONG;
        return false;
    }
    memcpy(p, path, n + 1);
    for (size_t i = 1; i <= n; i++) {
        if (p[i] != '/' && p[i])
            continue;
        char c = p[i];
        struct stat st;
        p[i] = '\0';
        if (stat(p, &st) < 0 && mkdir(p, 0700) < 0 && errno != EEXIST)
            return false;
        p[i] = c;
    }
    return true;
}

// --- the state -----------------------------------------------------------------------------------------

bool store_state_parse(const uint8_t *b, size_t n, store_state_t *st) {
    st->uidvalidity = st->uidnext = st->n = 0;
    if (n < STATE_HEADER || memcmp(b, magic, MAGIC_LEN))
        return false;
    uint32_t uv = get4(b + 8), next = get4(b + 12), count = get4(b + 16), last = 0;
    for (int i = 20; i < STATE_HEADER; i++)
        if (b[i])
            return false;
    if (!uv || count > STORE_MAX || n != STATE_HEADER + (size_t)count * STATE_RECORD)
        return false;
    for (uint32_t i = 0; i < count; i++) {
        const uint8_t *p = b + STATE_HEADER + i * STATE_RECORD;
        store_rec_t r = { .uid = get4(p), .size = get4(p + 4), .flags = (uint16_t)(p[8] | p[9] << 8), .state = p[10] };
        const unsigned known = IMAP_FLAG_SEEN | IMAP_FLAG_ANSWERED | IMAP_FLAG_FLAGGED | IMAP_FLAG_DRAFT;
        if (r.uid <= last || (r.flags & ~known) || (r.state & ~0x0fu) || p[11])
            return false;
        last = r.uid;
        st->r[i] = r;
    }
    st->uidvalidity = uv;
    st->uidnext = next;
    st->n = count;
    return true;
}

size_t store_state_write(const store_state_t *st, uint8_t *out) {
    memset(out, 0, STATE_HEADER);
    memcpy(out, magic, MAGIC_LEN);
    put4(out + 8, st->uidvalidity);
    put4(out + 12, st->uidnext);
    put4(out + 16, st->n);
    for (uint32_t i = 0; i < st->n; i++) {
        const store_rec_t *r = &st->r[i];
        uint8_t *p = out + STATE_HEADER + i * STATE_RECORD;
        put4(p, r->uid);
        put4(p + 4, r->size);
        p[8] = (uint8_t)r->flags;
        p[9] = (uint8_t)(r->flags >> 8);
        p[10] = r->state;
        p[11] = 0;
    }
    return STATE_HEADER + (size_t)st->n * STATE_RECORD;
}

state_load_t store_state_load(const char *path, store_state_t *st, uint8_t *buf) {
    st->uidvalidity = st->uidnext = st->n = 0;
    long n = read_file(path, buf, STATE_FILE_MAX);
    if (n < 0)
        return errno == ENOENT ? STATE_NONE : STATE_ERROR;
    if (n >= MAGIC_LEN && !memcmp(buf, magic, 6) && memcmp(buf, magic, MAGIC_LEN))
        return STATE_OTHER;
    struct stat s;
    if (stat(path, &s) < 0)
        return STATE_ERROR;
    return s.st_size == n && store_state_parse(buf, (size_t)n, st) ? STATE_OK : STATE_BROKEN;
}

bool store_state_save(const char *path, const store_state_t *st, uint8_t *buf) {
    return store_write(path, buf, store_state_write(st, buf));
}

// Where uid is, or belongs.
static uint32_t place(const store_state_t *st, uint32_t uid) {
    uint32_t lo = 0, hi = st->n;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (st->r[mid].uid < uid)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo;
}

store_rec_t *store_find(store_state_t *st, uint32_t uid) {
    uint32_t i = place(st, uid);
    return i < st->n && st->r[i].uid == uid ? &st->r[i] : NULL;
}

store_rec_t *store_add(store_state_t *st, uint32_t uid) {
    uint32_t i = place(st, uid);
    if (i < st->n && st->r[i].uid == uid)
        return &st->r[i];
    if (st->n == STORE_MAX || !uid)
        return NULL;
    memmove(&st->r[i + 1], &st->r[i], (st->n - i) * sizeof *st->r);
    st->n++;
    st->r[i] = (store_rec_t){ .uid = uid };
    return &st->r[i];
}

void store_remove(store_state_t *st, uint32_t uid) {
    uint32_t i = place(st, uid);
    if (i == st->n || st->r[i].uid != uid)
        return;
    st->n--;
    memmove(&st->r[i], &st->r[i + 1], (st->n - i) * sizeof *st->r);
}

// --- the files -----------------------------------------------------------------------------------------

static uint8_t name_flags(const char *name) {
    uint8_t f = 0;
    for (const char *p = strrchr(name, ',') + 1; *p; p++)
        f |= *p == 'D' ? IMAP_FLAG_DRAFT : *p == 'F' ? IMAP_FLAG_FLAGGED : *p == 'R' ? IMAP_FLAG_ANSWERED
           : *p == 'S' ? IMAP_FLAG_SEEN : IMAP_FLAG_DELETED;
    return f;
}

static int by_uid(const void *a, const void *b) {
    const store_file_t *x = a, *y = b;
    return x->uid != y->uid ? (x->uid < y->uid ? -1 : 1) : (int)x->flags - (int)y->flags;
}

static DIR *open_cur(const char *maildir) {
    char path[STORE_PATH];
    if (snprintf(path, sizeof path, "%s/cur", maildir) >= (int)sizeof path) {
        errno = ENAMETOOLONG;
        return NULL;
    }
    return opendir(path);
}

bool store_list(const char *maildir, uint32_t uidvalidity, store_files_t *to) {
    to->n = 0;
    to->older = false;
    DIR *d = open_cur(maildir);
    if (!d)
        return errno == ENOENT;
    int e = 0;
    for (;;) {
        errno = 0;
        struct dirent *entry = readdir(d);
        if (!entry) {
            e = errno;
            break;
        }
        uint32_t uid, uv;
        if (mail_maildir_old(entry->d_name))
            to->older = true;
        if (!mail_maildir_parse(entry->d_name, &uid, &uv) || uv != uidvalidity)
            continue;
        if (to->n == STORE_FILES) {
            e = E2BIG;
            break;
        }
        to->f[to->n++] = (store_file_t){ uid, name_flags(entry->d_name) };
    }
    closedir(d);
    qsort(to->f, to->n, sizeof *to->f, by_uid);
    // A listing can show a file under its old name and its new one, or the same name twice.
    unsigned k = 0;
    for (unsigned i = 0; i < to->n; i++)
        if (!k || by_uid(&to->f[k - 1], &to->f[i]))
            to->f[k++] = to->f[i];
    to->n = k;
    errno = e;
    return !e;
}

bool store_count(const char *maildir, const char *state, unsigned *unread, unsigned *total) {
    uint8_t head[STATE_HEADER];
    *unread = *total = 0;
    int fd = open(state, O_RDONLY);
    ssize_t k = fd < 0 ? -1 : read(fd, head, sizeof head);
    if (fd >= 0)
        close(fd);
    if (k != (ssize_t)sizeof head || memcmp(head, magic, 8))
        return false;
    uint32_t wanted = get4(head + 8);
    DIR *d = open_cur(maildir);
    if (!d)
        return errno == ENOENT;
    int e;
    for (;;) {
        errno = 0;
        struct dirent *entry = readdir(d);
        uint32_t uid, uv;
        if (!entry) {
            e = errno;
            break;
        }
        if (mail_maildir_parse(entry->d_name, &uid, &uv) && uv == wanted) {
            ++*total;
            *unread += !(name_flags(entry->d_name) & (IMAP_FLAG_SEEN | IMAP_FLAG_DELETED));
        }
    }
    closedir(d);
    errno = e;
    return !e;
}

const store_file_t *store_files_of(const store_files_t *l, uint32_t uid, unsigned *n) {
    unsigned lo = 0, hi = l->n;
    while (lo < hi) {
        unsigned mid = lo + (hi - lo) / 2;
        if (l->f[mid].uid < uid)
            lo = mid + 1;
        else
            hi = mid;
    }
    *n = 0;
    while (lo + *n < l->n && l->f[lo + *n].uid == uid)
        ++*n;
    return *n ? &l->f[lo] : NULL;
}

bool store_drop_others(const char *maildir, uint32_t uidvalidity) {
    for (;;) {                          // some names, then the directory closed, so that nothing changes under its reader
        char names[32][MAIL_FILE_NAME_MAX + 1];
        unsigned n = 0;
        int e = 0;
        DIR *d = open_cur(maildir);
        if (!d)
            return errno == ENOENT;
        while (n < 32) {
            errno = 0;
            struct dirent *entry = readdir(d);
            uint32_t uid, uv;
            if (!entry) {
                e = errno;
                break;
            }
            if (mail_maildir_parse(entry->d_name, &uid, &uv) && uv != uidvalidity)
                strcpy(names[n++], entry->d_name);
        }
        closedir(d);
        errno = e;
        if (e || !n)
            return !e;
        for (unsigned i = 0; i < n; i++) {
            char path[STORE_PATH + MAIL_FILE_NAME_MAX];
            if (snprintf(path, sizeof path, "%s/cur/%s", maildir, names[i]) >= (int)sizeof path)
                continue;               // open_cur() took the directory's
            if (unlink(path) < 0 && errno != ENOENT)
                return false;
        }
    }
}

// --- the requests --------------------------------------------------------------------------------------

static const char req_magic[] = "SOSREQ1\n";
#define REQ_MAX (2 * STORE_NAME_MAX + 32)

static bool plain_name(const char *s) {
    size_t n = strlen(s);
    if (!n || n > STORE_NAME_MAX)
        return false;
    for (size_t i = 0; i < n; i++)
        if ((unsigned char)s[i] < ' ' || s[i] == 0x7f)
            return false;
    return true;
}

static uint32_t hash(const char *s) {
    uint32_t h = 2166136261u;
    for (; *s; s++)
        h = (h ^ (unsigned char)*s) * 16777619u;
    return h;
}

typedef enum { MOVE, PURGE, COPIED } kind_t;
static const char *const kinds[] = { "move", "purge", "copied" };

static bool req_path(char out[STORE_PATH], const char *dir, const char *folder, uint32_t uv, uint32_t uid, kind_t kind) {
    int n = snprintf(out, STORE_PATH, "%s/%u-%u-%08x.%s", dir, (unsigned)uv, (unsigned)uid, (unsigned)hash(folder),
                     kinds[kind]);
    if (n < STORE_PATH)
        return true;
    errno = ENAMETOOLONG;
    return false;
}

static bool drop(const char *dir, const char *folder, uint32_t uv, uint32_t uid, kind_t kind) {
    char path[STORE_PATH];
    return req_path(path, dir, folder, uv, uid, kind) && (unlink(path) == 0 || errno == ENOENT);
}

static bool req_write(const char *dir, const char *folder, uint32_t uv, uint32_t uid, kind_t kind, const char *target) {
    char path[STORE_PATH], text[REQ_MAX];
    if (!plain_name(folder) || (target && !plain_name(target))) {
        errno = EINVAL;
        return false;
    }
    if (!store_make_dirs(dir) || !req_path(path, dir, folder, uv, uid, kind))
        return false;
    int n = target ? snprintf(text, sizeof text, "%s%s\n%s\n", req_magic, folder, target)
                   : snprintf(text, sizeof text, "%s%s\n", req_magic, folder);
    return store_write(path, (const uint8_t *)text, (size_t)n);
}

bool store_ask(const char *dir, const char *folder, uint32_t uidvalidity, uint32_t uid, const char *target) {
    return (!target || drop(dir, folder, uidvalidity, uid, COPIED)) &&
           req_write(dir, folder, uidvalidity, uid, target ? MOVE : PURGE, target);
}

bool store_copied(const char *dir, const char *folder, uint32_t uidvalidity, uint32_t uid, const char *target) {
    return req_write(dir, folder, uidvalidity, uid, COPIED, target);
}

bool store_unask(const char *dir, const char *folder, uint32_t uidvalidity, uint32_t uid, bool purge) {
    return (purge || drop(dir, folder, uidvalidity, uid, COPIED)) &&
           drop(dir, folder, uidvalidity, uid, purge ? PURGE : MOVE);
}

// A number and the character behind it. A name with another spelling of the number is refused by req_name().
static bool number(const char **s, int base, char after, uint32_t *to) {
    char *end;
    *to = (uint32_t)strtoul(*s, &end, base);
    if (end == *s || *end != after)
        return false;
    *s = end + 1;
    return true;
}

// A request's name: its numbers and kind. No sscanf(), which would be 15 KB of the program.
static bool req_name(const char *s, uint32_t *uv, uint32_t *uid, uint32_t *h, kind_t *kind) {
    char again[64];
    const char *at = s;
    if (strlen(s) >= sizeof again || !number(&at, 10, '-', uv) || !number(&at, 10, '-', uid) || !number(&at, 16, '.', h))
        return false;
    *kind = !strcmp(at, "purge") ? PURGE : !strcmp(at, "copied") ? COPIED : MOVE;
    snprintf(again, sizeof again, "%u-%u-%08x.%s", (unsigned)*uv, (unsigned)*uid, (unsigned)*h, kinds[*kind]);
    return *uv && *uid && !strcmp(s, again);
}

// The file's folder and target, in b. False: not one.
static bool req_read(const char *path, bool purge, char *b, size_t cap, char **folder, char **target) {
    long n = read_file(path, (uint8_t *)b, cap - 1);
    size_t m = sizeof req_magic - 1;
    if (n <= (long)m)
        return false;
    b[n] = '\0';
    if (strlen(b) != (size_t)n || strncmp(b, req_magic, m))
        return false;
    *folder = b + m;
    char *end = strchr(*folder, '\n');
    if (!end)
        return false;
    *end++ = '\0';
    *target = purge ? NULL : end;
    if (!purge) {
        end = strchr(end, '\n');
        if (!end)
            return false;
        *end++ = '\0';
    }
    return !*end && plain_name(*folder) && (purge || plain_name(*target));
}

static bool stands(const char *dir, const char *folder, uint32_t uv, uint32_t uid, kind_t kind, const char *target) {
    char path[STORE_PATH], text[REQ_MAX], *f, *t;
    return req_path(path, dir, folder, uv, uid, kind) && req_read(path, kind == PURGE, text, sizeof text, &f, &t) &&
           !strcmp(f, folder) && (kind == PURGE || !strcmp(t, target));
}

bool store_asked(const char *dir, const char *folder, uint32_t uidvalidity, uint32_t uid, const char *target) {
    return stands(dir, folder, uidvalidity, uid, target ? MOVE : PURGE, target);
}

bool store_is_copied(const char *dir, const char *folder, uint32_t uidvalidity, uint32_t uid, const char *target) {
    return stands(dir, folder, uidvalidity, uid, COPIED, target);
}

static int rank(const store_req_t *r) { return r->purge ? 0 : r->copied ? 2 : 1; }     // a move, then its .copied
static int by_req(const void *a, const void *b) {
    const store_req_t *x = a, *y = b;
    return x->uid != y->uid ? (x->uid < y->uid ? -1 : 1) : rank(x) - rank(y);
}

// The targets while the requests are read: each once, as thousands may go to the same folder.
typedef struct name {
    struct name *next;
    char text[];
} name_t;

static const char *name_of(name_t **names, const char *text) {
    for (const name_t *m = *names; m; m = m->next)
        if (!strcmp(m->text, text))
            return m->text;
    size_t len = strlen(text) + 1;
    name_t *m = malloc(sizeof *m + len);
    if (!m)
        return NULL;
    memcpy(m->text, text, len);
    m->next = *names;
    *names = m;
    return m->text;
}

static void names_free(name_t *m) {
    while (m) {
        name_t *next = m->next;
        free(m);
        m = next;
    }
}

// The names go behind the n requests, so that one free() is for all. NULL: no memory, and the requests are as they were.
static store_req_t *with_names(store_req_t *all, unsigned n, const name_t *names) {
    size_t size = n * sizeof *all;
    for (const name_t *m = names; m; m = m->next)
        size += strlen(m->text) + 1;
    all = realloc(all, size);
    if (!all)
        return NULL;
    char *at = (char *)(all + n);
    for (const name_t *m = names; m; m = m->next) {
        size_t len = strlen(m->text) + 1;
        memcpy(at, m->text, len);
        for (unsigned i = 0; i < n; i++)
            if (all[i].target == m->text)
                all[i].target = at;
        at += len;
    }
    return all;
}

bool store_requests(const char *dir, const char *folder, uint32_t uidvalidity, store_req_t **to, unsigned *n,
                    unsigned *old, unsigned *bad) {
    store_req_t *all = NULL;
    name_t *names = NULL;
    unsigned room = 0;
    uint32_t mine = hash(folder), gone[16][2];
    kind_t gone_kind[16];
    unsigned ngone = 0;
    int e = 0;
    *to = NULL;
    *n = *bad = 0;
    if (old)
        *old = 0;
    DIR *d = opendir(dir);
    if (!d)
        return errno == ENOENT;
    for (;;) {
        errno = 0;
        struct dirent *entry = readdir(d);
        if (!entry) {
            e = errno;
            break;
        }
        uint32_t uv, uid, h;
        kind_t kind;
        char path[STORE_PATH], text[REQ_MAX], *f, *t;
        if (!req_name(entry->d_name, &uv, &uid, &h, &kind) || h != mine)
            continue;
        if (snprintf(path, sizeof path, "%s/%s", dir, entry->d_name) >= (int)sizeof path ||
            !req_read(path, kind == PURGE, text, sizeof text, &f, &t)) {
            ++*bad;
            continue;
        }
        if (strcmp(f, folder))
            continue;                   // another folder with the same hash
        if (uv != uidvalidity) {
            if (old && ngone < 16) {    // the rest at the next sync
                gone[ngone][0] = uv;
                gone[ngone][1] = uid;
                gone_kind[ngone++] = kind;
            }
            continue;
        }
        if (*n == room) {
            room = room ? 2 * room : 8;
            store_req_t *more = realloc(all, room * sizeof *all);
            if (!more) {
                e = ENOMEM;
                break;
            }
            all = more;
        }
        const char *target = t ? name_of(&names, t) : "";
        if (!target) {
            e = ENOMEM;
            break;
        }
        all[(*n)++] = (store_req_t){ .uid = uid, .purge = kind == PURGE, .copied = kind == COPIED, .target = target };
    }
    closedir(d);
    if (!e && names) {
        store_req_t *whole = with_names(all, *n, names);
        if (whole)
            all = whole;
        else
            e = ENOMEM;
    }
    names_free(names);
    if (e) {
        free(all);
        *n = 0;
        errno = e;
        return false;
    }
    *to = all;
    for (unsigned i = 0; i < ngone; i++)
        if (drop(dir, folder, gone[i][0], gone[i][1], gone_kind[i]) && gone_kind[i] != COPIED)
            ++*old;
    if (!all)
        return true;
    // A .copied counts for the move of its own target only; one without it is left over.
    qsort(all, *n, sizeof *all, by_req);
    unsigned k = 0;
    for (unsigned i = 0; i < *n; i++) {
        if (!all[i].copied) {
            all[k++] = all[i];
        } else if (k && all[k - 1].uid == all[i].uid && !all[k - 1].purge && !strcmp(all[k - 1].target, all[i].target)) {
            all[k - 1].copied = true;
        } else if (old) {
            drop(dir, folder, uidvalidity, all[i].uid, COPIED);
        }
    }
    *n = k;
    return true;
}
