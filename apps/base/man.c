// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// man, man <topic>: the manual pages on the card, listed or shown in libscreen's pager (sdk/view/libscreen.h). Those that were installed
// (/sys/man) come before the ones that root wrote (/var/man). Installing them is the firmware's: its source is fixed there, and any
// user may ask for it.

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "libscreen.h"
#include "man/man_topic.h"

#define HEAD 256        // the start of a page: NAME and the line that describes it
#define DESC 64u        // bytes of that line in the list

typedef struct {
    char topic[MAN_TOPIC_MAX + 1];
} page_t;

static const char *const dirs[] = { "/sys/man", "/var/man" };
static page_t *pages;
static size_t count, room;

static int fails(const char *what, const char *why) {
    fprintf(stderr, "man: %s%s%s\n", what, *what ? ": " : "", why);
    return 1;
}

static const char *path_of(const char *dir, const char *topic) {
    static char path[16 + MAN_TOPIC_MAX + sizeof MAN_EXT];
    snprintf(path, sizeof path, "%s/%s" MAN_EXT, dir, topic);
    return path;
}

static int by_topic(const void *a, const void *b) { return strcmp(((const page_t *)a)->topic, ((const page_t *)b)->topic); }

// The pages of `dir`, sorted. A directory that isn't there has none. 0, or -1 with errno.
static int reads(const char *dir) {
    count = 0;
    DIR *d = opendir(dir);
    if (!d)
        return errno == ENOENT || errno == ENOTDIR ? 0 : -1;
    struct dirent *e;
    int r = 0;
    while (errno = 0, (e = readdir(d))) {
        char topic[MAN_TOPIC_MAX + 1];
        if (!man_topic_of(e->d_name, topic, sizeof topic))
            continue;
        struct stat st;
        if (stat(path_of(dir, topic), &st) < 0 || !S_ISREG(st.st_mode))
            continue;
        if (count == room) {
            page_t *more = realloc(pages, (room + 64) * sizeof *pages);
            if (!more) {
                errno = ENOMEM;
                break;
            }
            pages = more;
            room += 64;
        }
        strcpy(pages[count++].topic, topic);
    }
    if (errno)
        r = -1;
    int why = errno;
    closedir(d);
    errno = why;
    if (count)
        qsort(pages, count, sizeof *pages, by_topic);
    return r;
}

// What the page says of itself: the first line after NAME, without "<topic> - ". Without what a terminal would take for a command.
static const char *describes(const char *path, const char *topic) {
    static char head[HEAD + 1];
    int fd = open(path, O_RDONLY);
    ssize_t n = fd < 0 ? 0 : read(fd, head, HEAD);
    if (fd >= 0)
        close(fd);
    head[n > 0 ? n : 0] = '\0';
    char *p = head;
    if (!strncmp(p, "NAME", 4))
        p += strcspn(p, "\n");
    p += strspn(p, " \r\n");
    size_t k = strlen(topic);
    if (!strncmp(p, topic, k) && !strncmp(p + k, " - ", 3))
        p += k + 3;
    k = strcspn(p, "\r\n");
    if (k > DESC)
        for (k = DESC; k && ((unsigned char)p[k] & 0xc0) == 0x80;)     // no part of a character
            k--;
    p[k] = '\0';
    for (unsigned char *c = (unsigned char *)p; *c; c++)
        if (*c < 32 || *c == 127 || (*c == 0xc2 && c[1] >= 0x80 && c[1] < 0xa0))
            *c = '.';
        else if (*c >= 0x80 && *c < 0xa0 && c > (unsigned char *)p && c[-1] == '.')
            *c = '.';
    return p;
}

static int none(void) {
    fputs("No manual pages on the card: 'man install' downloads them\n", stderr);
    return 1;
}

static int lists(void) {
    bool titled = false;
    for (size_t i = 0; i < 2; i++) {
        if (reads(dirs[i]) < 0)
            return fails(dirs[i], strerror(errno));
        if (!count)
            continue;
        if (!titled)
            puts("manual pages ('man <topic>' shows one; in it, q quits, h lists the keys):");
        titled = true;
        if (i)
            printf("local pages (%s):\n", dirs[i]);
        for (size_t k = 0; k < count; k++)
            printf("  %-12s %s\n", pages[k].topic, describes(path_of(dirs[i], pages[k].topic), pages[k].topic));
    }
    if (!titled)
        return none();
    return fflush(stdout) ? fails("output", strerror(errno)) : 0;
}

static size_t from_file(void *ctx, size_t off, char *to, size_t n) {
    int fd = *(int *)ctx;
    size_t had = 0;
    ssize_t k = 0;
    if (lseek(fd, (off_t)off, SEEK_SET) < 0)
        return 0;
    while (had < n && (k = read(fd, to + had, n - had)) > 0)
        had += (size_t)k;
    return k < 0 ? 0 : had;
}

// In a pipe or a file: the text itself.
static int passes_on(int fd, const char *path) {
    static char b[4096];
    ssize_t k;
    while ((k = read(fd, b, sizeof b)) > 0)
        for (ssize_t done = 0, w; done < k; done += w)
            if ((w = write(STDOUT_FILENO, b + done, (size_t)(k - done))) <= 0)
                return fails("output", strerror(errno));
    return k ? fails(path, strerror(errno)) : 0;
}

static int shows(const char *typed) {
    char topic[MAN_TOPIC_MAX + 2], title[MAN_TOPIC_MAX + 8];
    snprintf(topic, sizeof topic, "%s", typed);                    // one too many: no topic
    int fd = -1;
    const char *path = "";
    bool named = man_topic_ok(topic);
    for (size_t i = 0; named && fd < 0 && i < 2; i++) {
        path = path_of(dirs[i], topic);
        fd = open(path, O_RDONLY);
        if (fd < 0 && errno != ENOENT && errno != ENOTDIR)
            return fails(path, strerror(errno));
    }
    if (fd < 0) {
        for (size_t i = 0; i < 2; i++)
            if (reads(dirs[i]) < 0 || count) {
                fprintf(stderr, "man: no page for '%s' ('man' lists the pages, 'help' the commands)\n", named ? topic : "that");
                return 1;
            }
        return none();
    }
    struct stat st;
    if (fstat(fd, &st) < 0)
        return fails(path, strerror(errno));
    if (!S_ISREG(st.st_mode) || !st.st_size || (uint64_t)st.st_size > SIZE_MAX)
        return fails(path, "not a page");
    snprintf(title, sizeof title, "man %s", topic);
    ui_text text = { .size = sizeof text, .ctx = &fd, .read = from_file, .length = (size_t)st.st_size };
    ui_pager *p = ui_pager_new(title, &text, NULL, NULL);
    if (!p)
        return fails("", "not enough memory");
    if (ui_open() < 0)
        return errno == ENOTTY ? passes_on(fd, path) : fails("screen", strerror(errno));
    int did;
    while ((did = ui_pager_next(p, -1)) != UI_QUIT && did != UI_FAILED)
        ;
    int why = errno;
    ui_close();
    return did == UI_FAILED ? fails("screen", strerror(why)) : 0;
}

int main(int argc, char **argv) {
    if (argc > 1 && !strcmp(argv[1], "install"))
        return fails("install", "the firmware's own 'man' does that, not this program");
    if (argc > 2)
        return fputs("usage: man [<topic>]\n", stderr), 2;
    return argc == 2 ? shows(argv[1]) : lists();
}
