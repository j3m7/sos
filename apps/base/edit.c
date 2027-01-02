// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// edit <file>: libscreen's editor (sdk/view/libscreen.h) on a file of the card. What is done here is what a file needs: what an
// interrupted save left, a file that somebody else changed meanwhile, and the save itself.
//
// A save writes <file>.~save, names it <file>.~edit once it is whole and on the card, and then renames that over the file. So
// whenever the power goes, the last text saved is whole under one name or another, and a .~edit is never part of a text.
//
// Between two calls another user's command may run. So each file is known by which one it is, and the text gets mode and owner only from
// the file that was opened, never from one that somebody put at its name: over such a one it is saved when asked again, with the mode
// that the first one had.

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "libscreen.h"
#include "native/abi.h"

#define SAVES 9             // .~save, .~save2 ... .~save9: the first that is free
#define NEW_MODE 0644u

typedef struct {            // a file as it was: known again by which one it is, its size and date
    bool there;
    uint32_t ino, gen, card, mode, uid, gid;
    uint64_t size;
    int64_t sec;
    uint32_t nsec;
} seen_t;

static const char *name, *base;     // as typed; what follows its last '/'
static char *half, *whole;          // <file>.~save<n>; <file>.~edit
static uint32_t card, asked_card;   // the card of the last look, and one that a save was refused on once
static seen_t file;                 // as opened or last saved
static seen_t over;                 // there: asked, the next save goes over this one, and no other
static seen_t kept;                 // there: <file>.~edit holds text that is nowhere else, and is ours while it is this
static seen_t left;                 // there: the same of <file>.~save<left_n>, from a save that failed
static int left_n;
static bool kept_mine;              // ... and its mode and owner are the file's: it was all there was, or a save of ours made it
static seen_t was;                  // there: whose mode and owner the text is to have: the file's, as last seen
static char said[PATH_MAX + 128];
static char buf[4096];

static int sos_call(int number, int a, int b, int c, int d) {
    register int r0 __asm__("r0") = a;
    register int r1 __asm__("r1") = b;
    register int r2 __asm__("r2") = c;
    register int r3 __asm__("r3") = d;
    register int r12 __asm__("r12") = number;
    __asm__ volatile("svc #0" : "+r"(r0) : "r"(r1), "r"(r2), "r"(r3), "r"(r12) : "memory");
    return r0;
}

static int fails(const char *why) {
    fprintf(stderr, "edit: %s: %s\n", name, why);
    return 1;
}

static const char *words(const char *format, ...) {
    va_list list;
    va_start(list, format);
    vsnprintf(said, sizeof said, format, list);
    va_end(list);
    return said;
}

static const char *last_of(const char *path) {
    const char *slash = strrchr(path, '/');
    return slash ? slash + 1 : path;
}

// 0, or -errno.
static int look(const char *path, sos_stat_t *st) {
    memset(st, 0, sizeof *st);
    int r = sos_call(SOS_CALL_STAT, (int)path, (int)strlen(path), (int)st, sizeof *st);
    return r < 0 ? r : 0;
}

static seen_t as_seen(const sos_stat_t *st) {
    return (seen_t){ true, st->ino, st->gen, st->card, st->mode & 0777, st->uid, st->gid, st->size, st->mtime, st->mtime_nsec };
}

static bool is_file(const sos_stat_t *st) { return (st->mode & 0170000u) == SOS_S_IFREG; }

// The same file, whatever is in it by now. Not the card: its number is another after each mount, and save() asks about that.
static bool same_one(const seen_t *a, const seen_t *b) { return a->there && b->there && a->ino == b->ino && a->gen == b->gen; }

static bool same(const seen_t *a, const seen_t *b) {
    return same_one(a, b) && a->size == b->size && a->sec == b->sec && a->nsec == b->nsec;
}

static bool newer(const seen_t *a, const seen_t *b) { return a->sec != b->sec ? a->sec > b->sec : a->nsec > b->nsec; }

static seen_t now_at(const char *path) {
    sos_stat_t st;
    return !look(path, &st) && is_file(&st) ? as_seen(&st) : (seen_t){ 0 };
}

static const char *half_name(int n) {
    sprintf(half, n > 1 ? "%s.~save%d" : "%s.~save", name, n);
    return half;
}

// Which card is in: that of the file's directory. Another number after each mount. 0 or -errno; *in is 0 without the directory.
static int card_now(uint32_t *in) {
    sos_stat_t st;
    size_t n = (size_t)(base - name);
    memcpy(buf, n ? name : ".", n ? n : 1);
    buf[n ? n : 1] = '\0';
    int r = look(buf, &st);
    *in = r ? 0 : st.card;
    return r;
}

// That file as it was seen, and no other that has come to its name.
static int removes(const char *path, const seen_t *known) {
    sos_file_same_t is = { known->ino, known->gen, known->card, known->nsec, known->sec, known->size };
    return sos_call(SOS_CALL_UNLINK_IF, (int)path, (int)strlen(path), (int)&is, sizeof is);
}

// `from` gets the name `to`. With SOS_RENAME_MINE only what this program wrote gets it, not what somebody put in its place.
static int renames(const char *from, const char *to, uint32_t flags) {
    return sos_call(SOS_CALL_RENAME_AS, (int)from, (int)strlen(from), (int)to, (int)(strlen(to) | flags));
}

// Our copy at `half`, which is `is`, gets the mode of `like`, whose file is gone or isn't to be asked. For root the copy stays root's: where
// the group is another, neither the group nor the others get what the other of the two hadn't.
static int sets(const seen_t *is, const seen_t *like) {
    uint32_t m = like->mode;
    if (like->gid != is->gid)
        m = (m & 0700) | (m & m >> 3 & 07) * 011;
    sos_attr_if_t a = { .ino = is->ino, .gen = is->gen, .card = is->card, .mode = m, .nsec = SOS_UTIME_OMIT };
    return sos_call(SOS_CALL_SETATTR_IF, (int)half, (int)strlen(half), (int)&a, sizeof a);
}

// ... gets the mode of the file at `path`, and for root its owner: of `known`, by opening it, and of no other file that came to that name.
// 1: another is there. 2: somebody writes it, and the copy has the mode but isn't of its owner and group. 3: it is gone. 0 or -errno.
static int takes(const seen_t *is, const char *path, const seen_t *known) {
    sos_stat_t st = { 0 };
    int fd = sos_call(SOS_CALL_OPEN, (int)path, (int)strlen(path), SOS_O_RDONLY, 0);
    if (fd == -ENOENT || fd == -EACCES || fd == -EBUSY) {   // gone, not ours to read, or somebody writes it
        int r = sets(is, known);
        return r < 0 ? r : fd == -ENOENT ? 3 : fd == -EBUSY && (is->uid != known->uid || is->gid != known->gid) ? 2 : 0;
    }
    if (fd == -EISDIR)
        return 1;
    if (fd < 0)
        return fd;
    int r = sos_call(SOS_CALL_FSTAT, fd, (int)&st, sizeof st, 0);
    if (r >= 0) {
        seen_t now = as_seen(&st);
        r = same(&now, known) ? sos_call(SOS_CALL_TAKE_PERM, (int)half, (int)strlen(half), fd, SOS_PERM_SAME) : 1;
    }
    sos_call(SOS_CALL_CLOSE, fd, 0, 0, 0);
    return r;
}

// An unfinished file of ours: it goes when this program ends. It stays now, or goes now.
static int stays(const char *path) { return sos_call(SOS_CALL_KEEP, (int)path, (int)strlen(path), 0, 0); }
static int goes(const char *path) { return sos_call(SOS_CALL_KEEP, (int)path, (int)strlen(path), 1, 0); }

// The text, whole and on the card, in a new unfinished file at `path`, which only its owner reads. 0 or -errno, and then it is gone again.
static int writes(const ui_edit *e, const char *path, seen_t *is) {
    int fd = sos_call(SOS_CALL_OPEN, (int)path, (int)strlen(path), (int)(SOS_O_WRONLY | SOS_O_CREAT | SOS_O_EXCL | SOS_O_UNFINISHED), 0600);
    if (fd < 0)
        return fd;
    int r = 0;
    size_t at = 0, n;
    while (r >= 0 && (n = ui_edit_read(e, &at, buf, sizeof buf)) > 0)
        for (size_t done = 0; r >= 0 && done < n; done += (size_t)r)
            if (!(r = sos_call(SOS_CALL_WRITE, fd, (int)buf + (int)done, (int)(n - done), 0)))
                r = -ENOSPC;
    if (r >= 0)
        r = sos_call(SOS_CALL_FSYNC, fd, 0, 0, 0);
    sos_stat_t st = { 0 };
    if (r >= 0)                         // by the open file: at its name there may be another by now
        r = sos_call(SOS_CALL_FSTAT, fd, (int)&st, sizeof st, 0);
    int c = sos_call(SOS_CALL_CLOSE, fd, 0, 0, 0);
    if (r >= 0)
        r = c;
    if (r < 0) {
        goes(path);
        return r;
    }
    *is = as_seen(&st);
    return 0;
}

// A card too full for a replacement has the old one go first: `old`, at `to`. `from` is the copy meanwhile.
static int installs(const char *from, const char *to, uint32_t flags, const seen_t *old) {
    int r = renames(from, to, flags);
    return r != -ENOSPC || !old->there ? r : removes(to, old) < 0 ? -ENOSPC : renames(from, to, flags | SOS_RENAME_NEW);
}

// What an earlier save of ours left in a .~save, if it is still that.
static void drop_left(void) {
    if (!left.there)
        return;
    seen_t is = now_at(half_name(left_n));
    if (!is.there || !same(&is, &left) || removes(half, &is) >= 0)
        left.there = false;
}

// Did somebody else write the file since `before`, or put another there? That one in *now. A file that is gone is none to lose. 1, 0 or -errno.
static int changed(const seen_t *before, seen_t *now) {
    sos_stat_t st;
    int r = look(name, &st);
    if (r)
        return r == -ENOENT ? 0 : r;
    *now = as_seen(&st);
    return !is_file(&st) ? -EISDIR : !same(now, before);
}

// ... then it isn't replaced unasked, and the next Ctrl-S is the answer, for this one.
static void asks(ui_edit *e, const seen_t *now, const char *when) {
    over = *now;
    if (!file.there)
        ui_edit_saved(e, false, "not saved: there is a file of that name now; Ctrl-S again replaces it");
    else if (!same_one(now, &file))
        ui_edit_saved(e, false, words("not saved: another file%s has that name now; Ctrl-S again replaces it", was.there && now->uid != was.uid ? ", another user's," : ""));
    else
        ui_edit_saved(e, false, words("not saved: the file changed %s; Ctrl-S again saves over it", when));
}

static void refuses(ui_edit *e, int r, const seen_t *now) {
    if (r < 0)
        return ui_edit_saved(e, false, words("not saved: %s", strerror(-r)));
    asks(e, now, "just now");
}

static void save(ui_edit *e) {
    sos_stat_t st;
    uint32_t in;
    int r = card_now(&in);
    if (r)
        return ui_edit_saved(e, false, words("not saved: %s", strerror(-r)));
    if (!card)                          // there was no such directory when it was opened
        card = in;
    if (in != card && in != asked_card) {
        asked_card = in;
        return ui_edit_saved(e, false, "not saved: the card was changed; Ctrl-S again saves onto the card now in");
    }
    r = look(name, &st);
    if (r && r != -ENOENT)
        return ui_edit_saved(e, false, words("not saved: %s", strerror(-r)));
    if (!r && !is_file(&st))
        return ui_edit_saved(e, false, "not saved: there is a directory of that name now");
    const seen_t before = r ? (seen_t){ 0 } : as_seen(&st);
    if (before.there && !same(&before, &file) && !same(&before, &over))
        return asks(e, &before, "since it was opened");
    const bool ours = same_one(&before, &file);     // not what somebody put in its place
    if (ours && in == card)
        was = before;                   // its mode may be another by now
    if (kept.there) {                   // ours only while it is as we left it
        r = look(whole, &st);
        if (r && r != -ENOENT)
            return ui_edit_saved(e, false, words("not saved: %s", strerror(-r)));
        seen_t now = as_seen(&st);
        kept.there = !r && is_file(&st) && same(&now, &kept);
    }
    seen_t is = { 0 }, now = { 0 };
    int n = 0;
    do
        r = writes(e, half_name(++n), &is);
    while (r == -EEXIST && n < SAVES);
    if (r == -EEXIST)
        return ui_edit_saved(e, false, words("not saved: %s is in the way (move or remove it)", last_of(half)));
    if (r)
        return ui_edit_saved(e, false, words("not saved: %s", strerror(-r)));
    if (left.there && left_n == n)      // that one had gone: the name is this save's
        left.there = false;
    // The writing took its time. Nothing of a save that is refused stays: the text is in the editor.
    r = changed(&before, &now);
    if (r) {
        goes(half);
        return refuses(e, r, &now);
    }
    const seen_t new = { .mode = NEW_MODE, .gid = is.gid };
    r = ours ? takes(&is, name, &before) : 0;
    const bool busy = r == 2;           // then it isn't replaced: its owner would lose it
    const uint32_t gone = r == 3 ? SOS_RENAME_NEW : 0;      // ... nor if it comes back
    if (r == 1) {
        r = changed(&before, &now);
        goes(half);
        return r ? refuses(e, r, &now) : ui_edit_saved(e, false, "not saved: the file is being changed; try again");
    }
    if (!ours) {
        r = !before.there && kept.there && kept_mine ? takes(&is, whole, &kept) : 1;
        if (r > 0)
            r = sets(&is, was.there ? &was : &new);
    }
    if (kept.there) {                   // just before it is replaced: another at its name is in the way
        seen_t at = now_at(whole);
        if (!same(&at, &kept))
            at.there = false;
        kept = at;                      // with the card's number of today, by which it is removed
    }
    if (r >= 0)
        r = kept.there ? installs(half, whole, SOS_RENAME_MINE, &kept) : renames(half, whole, SOS_RENAME_MINE | SOS_RENAME_NEW);
    if (r == -EEXIST && !kept.there) {
        goes(half);
        return ui_edit_saved(e, false, words("not saved: %s is in the way (move or remove it)", last_of(whole)));
    }
    if (r < 0) {                        // the text is safe there, and still not saved: leaving asks
        if (kept.there && look(whole, &st) == -ENOENT)
            kept.there = false;
        int k = stays(half);
        if (k < 0)
            return ui_edit_saved(e, false, words("not saved: %s", strerror(-r)));
        drop_left();
        left = is;
        left_n = n;
        return ui_edit_saved(e, false, words("only saved as %s: %s", last_of(half_name(n)), strerror(-r)));
    }
    r = changed(&before, &now);         // once more: between this look and the rename there is nothing
    if (r) {
        if (kept.there) {               // it held a text before this save: it goes on holding one
            kept = is;
            kept_mine = true;
        } else {
            removes(whole, &is);
        }
        return refuses(e, r, &now);
    }
    r = busy ? -EBUSY : installs(whole, name, gone, &before);
    drop_left();
    if (r < 0) {
        kept = is;
        kept_mine = true;
        return ui_edit_saved(e, false, words("only saved as %s: %s", last_of(whole), strerror(-r)));
    }
    kept.there = over.there = false;
    card = in;
    file = is;                          // and not what is there by now: that may be somebody else's
    now = now_at(name);
    if (now.there && !same_one(&now, &file))
        return asks(e, &now, "");
    const bool other = now.there && was.there && now.uid != was.uid;
    if (now.there)
        was = now;
    else if (!was.there)
        was = is, was.mode = NEW_MODE;
    ui_edit_saved(e, true, words("saved, %lu bytes%s", (unsigned long)ui_edit_length(e), other ? "; the file is yours now, it was another user's" : ""));
}

// The text, from the file that `known` is and no other. SOS's own number of it, which the C library's needn't be.
static int reads(const char *path, const seen_t *known, char *to, size_t size) {
    sos_stat_t st = { 0 };
    int fd = sos_call(SOS_CALL_OPEN, (int)path, (int)strlen(path), SOS_O_RDONLY, 0);
    if (fd < 0)
        return fails(strerror(-fd));
    int r = sos_call(SOS_CALL_FSTAT, fd, (int)&st, sizeof st, 0);
    seen_t now = as_seen(&st);
    bool whole_ = r >= 0 && same(&now, known);
    size_t had_ = 0;
    while (whole_ && had_ < size && (r = sos_call(SOS_CALL_READ, fd, (int)to + (int)had_, (int)(size - had_), 0)) > 0)
        had_ += (size_t)r;
    if (whole_ && r >= 0)
        whole_ = had_ == size && !(r = sos_call(SOS_CALL_READ, fd, (int)buf, 1, 0));
    sos_call(SOS_CALL_CLOSE, fd, 0, 0, 0);
    return r < 0 ? fails(strerror(-r)) : whole_ ? 0 : fails("changed while opening, try again");
}

// The screen failed (SOS may have no memory for its rows) and nobody can be asked: what isn't saved stays beside the file.
static int rescues(const ui_edit *e, int why) {
    if (!ui_edit_modified(e))
        return fails(strerror(why));
    seen_t is;
    int n = 0, r;
    do
        r = writes(e, half_name(++n), &is);
    while (r == -EEXIST && n < SAVES);
    if (!r)
        r = stays(half);
    return fails(r ? words("%s; the text couldn't be kept: %s", strerror(why), strerror(-r)) : words("%s; what you wrote is in %s", strerror(why), half));
}

int main(int argc, char **argv) {
    if (argc != 2 || !*argv[1])
        return fputs("usage: edit <file>\n", stderr), 2;
    name = argv[1];
    base = last_of(name);
    // An SOS that came before the longer form of this call doesn't know the form, or not the call; for the newest it is another file.
    sos_file_same_t none = { .card = 1 };
    int knows = sos_call(SOS_CALL_UNLINK_IF, (int)"/", 1, (int)&none, sizeof none);
    if (knows == -SOS_ENOSYS || knows == -SOS_EINVAL)
        return fails("this SOS is too old for it: a save wouldn't work");
    size_t n = strlen(name);
    if (n >= PATH_MAX)
        return fails(strerror(ENAMETOOLONG));
    half = malloc(n + sizeof ".~save9");
    whole = malloc(n + sizeof ".~edit");
    if (!half || !whole)
        return fails("not enough memory");
    sprintf(whole, "%s.~edit", name);

    sos_stat_t st, tmp;
    int r = look(name, &st), t = look(whole, &tmp);
    if (r && r != -ENOENT)
        return fails(strerror(-r));
    if (!r && !is_file(&st))
        return fails((st.mode & 0170000u) == SOS_S_IFDIR ? "is a directory" : "no regular file");
    if (!*base || !strcmp(base, ".") || !strcmp(base, ".."))
        return fails(strerror(r ? EISDIR : ENOTDIR));
    if (look(half_name(SAVES), &tmp) == -ENAMETOOLONG)
        return fails(strerror(ENAMETOOLONG));
    t = look(whole, &tmp);
    bool beside = !t && is_file(&tmp);
    seen_t of_tmp = as_seen(&tmp);
    if (!r)
        file = as_seen(&st);
    // The save before this one stopped before its last step: its text is whole, and newer than the file, or all there is.
    bool recovered = beside && (r || newer(&of_tmp, &file));
    bool is_new = r && !recovered;
    const sos_stat_t *of = recovered ? &tmp : &st;
    uint64_t size = is_new ? 0 : of->size;
    if (size > ui_edit_max())
        return fails(words("too big to edit (%llu KB, %u KB at most)", (unsigned long long)(size / 1024), (unsigned)(ui_edit_max() / 1024)));
    char *text;
    ui_edit *e = ui_edit_new(name, (size_t)size, 0, &text);
    if (!e)
        return fails("not enough memory");
    if (!is_new && reads(recovered ? whole : name, recovered ? &of_tmp : &file, text, (size_t)size))
        return 1;
    ui_edit_start(e);
    card_now(&card);
    asked_card = card;
    if (!is_new)
        was = as_seen(r ? &tmp : &st);
    if (recovered) {
        kept = of_tmp;
        kept_mine = r;                  // beside a file it may be anybody's
        ui_edit_changed(e);             // a save puts it under the file's name
    }
    seen_t shown = recovered ? of_tmp : file, is = { 0 };
    for (int i = 1; i <= SAVES; i++) {
        is = now_at(half_name(i));
        if (is.there && (is_new || newer(&is, &shown)))
            break;
        is.there = false;
    }
    char date[24] = "";
    if (beside) {
        time_t sec = (time_t)of_tmp.sec;
        struct tm tm;
        if (localtime_r(&sec, &tm))
            strftime(date, sizeof date, "%b %e %H:%M", &tm);
    }
    ui_edit_message(e, is.there ? words("%s is newer than this and may hold more: look at it before removing it", last_of(half)) :
                       recovered && !r ? "a finished save wasn't renamed: this is .~edit, newer than the file; Ctrl-S installs it" :
                       recovered ? "recovered from an interrupted save (.~edit): Ctrl-S saves it" :
                       beside ? words(".~edit (%s) is beside it, older than the file: move or remove it", date) :
                       !t ? ".~edit is beside it and no file: saving needs it moved or removed" :
                       is_new ? "new file; Ctrl-S save, Ctrl-Q quit, Ctrl-F find, Ctrl-R replace, Ctrl-L redraw" : "");
    if (ui_open() < 0)
        return fails(errno == ENOTTY ? "it needs the whole screen: not in a pipe or a script" : strerror(errno));
    int did;
    while ((did = ui_edit_next(e, -1)) != UI_QUIT && did != UI_FAILED)
        if (did == UI_SAVE)
            save(e);
    int why = errno;
    ui_close();
    return did == UI_FAILED ? rescues(e, why) : 0;
}
