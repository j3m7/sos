// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// zip_parse: .zip records. See zip_parse.h. The format is PKWARE's APPNOTE.TXT; the "UT" extra
// field is Info-ZIP's (proginfo/extrafld.txt).

#include "files/zip_parse.h"

#include <string.h>

#include "time/timeconv.h"

#define SIG_CENTRAL 0x02014b50u
#define SIG_LOCAL   0x04034b50u
#define SIG_END     0x06054b50u
#define SIG_LOCATOR 0x07064b50u

#define ZIP64_END_LEN 56u           // the Zip64 end record, before its locator

#define FLAG_ENCRYPTED 0x0001u

#define HOST_DOS    0               // "version made by", the high byte: whose attributes these are
#define HOST_UNIX   3
#define HOST_DARWIN 19

#define EXTRA_NTFS  0x000au         // Windows' times, UTC
#define EXTRA_UT    0x5455u         // Unix times, UTC

#define NTFS_1970   INT64_C(11644473600)    // seconds from 1601 to 1970
#define YEAR_10000  INT64_C(253402300800)

static uint16_t get16(const uint8_t *p) {
    return (uint16_t)(p[0] | p[1] << 8);
}

static uint32_t get32(const uint8_t *p) {
    return get16(p) | (uint32_t)get16(p + 2) << 16;
}

static uint64_t get64(const uint8_t *p) {
    return get32(p) | (uint64_t)get32(p + 4) << 32;
}

size_t zip_find_end(const uint8_t *buf, size_t n, uint64_t buf_pos, uint64_t file_size) {
    for (size_t i = n; i-- > 0;)
        if (n - i >= ZIP_END_LEN && get32(buf + i) == SIG_END &&
            buf_pos + i + ZIP_END_LEN + get16(buf + i + 20) <= file_size)
            return i;
    return SIZE_MAX;
}

const char *zip_end(const uint8_t *rec, const uint8_t *locator, uint64_t pos, zip_end_t *end) {
    uint16_t disk = get16(rec + 4), dir_disk = get16(rec + 6);
    uint16_t here = get16(rec + 8), total = get16(rec + 10);
    uint32_t size = get32(rec + 12), at = get32(rec + 16);
    // A field of all ones sends the reader to the Zip64 record, when there is one. A small archive
    // with a Zip64 record it doesn't need has its real figures here.
    bool zip64 = locator && get32(locator) == SIG_LOCATOR;
    if (zip64 && (disk == UINT16_MAX || dir_disk == UINT16_MAX || here == UINT16_MAX ||
                  total == UINT16_MAX || size == UINT32_MAX || at == UINT32_MAX))
        return ZIP_NO_ZIP64;
    if (disk || dir_disk || here != total)
        return "archives split over several files are not supported";
    if ((uint64_t)at + size > pos)
        return "damaged: its directory isn't where it should be";
    end->dir_pos = at;
    end->dir_size = size;
    uint64_t zip64_len = zip64 ? ZIP64_END_LEN + ZIP_LOCATOR_LEN : 0;
    end->dir_near = (uint64_t)at + size + zip64_len <= pos ? pos - zip64_len - size : at;
    end->entries = total;
    return NULL;
}

bool zip_is_central(const uint8_t *p) {
    return get32(p) == SIG_CENTRAL;
}

// The DOS date and time as seconds since 1970 in the clock that wrote them. False: not a date.
static bool dos_time(uint16_t date, uint16_t time, int64_t *t) {
    timeconv_cal_t c = {.year = 1980 + (date >> 9), .month = date >> 5 & 15, .day = date & 31,
                        .hour = time >> 11, .min = time >> 5 & 63, .sec = (time & 31) * 2};
    return timeconv_from_cal(&c, t);
}

// Windows' field: 4 bytes, then tagged attributes; tag 1 holds the times, modification first,
// in 100 ns since 1601.
static void ntfs_time(const uint8_t *p, size_t n, zip_entry_t *e) {
    for (size_t i = 4; i + 4 <= n;) {
        size_t len = get16(p + i + 2);
        if (len > n - i - 4)
            return;
        if (get16(p + i) == 1 && len >= 8) {
            uint64_t ft = get64(p + i + 4);
            int64_t t = (int64_t)(ft / 10000000u) - NTFS_1970;
            if (ft && t < YEAR_10000) {
                e->mtime = t;
                e->dated = true;
                e->local = false;
            }
            return;
        }
        i += 4 + len;
    }
}

// The UTC date from the extra fields: "UT" before Windows', whichever comes first.
static void extra_time(const uint8_t *p, size_t n, zip_entry_t *e) {
    for (size_t i = 0; i + 4 <= n;) {
        uint16_t id = get16(p + i);
        size_t len = get16(p + i + 2);
        const uint8_t *d = p + i + 4;
        if (len > n - i - 4)
            return;
        if (id == EXTRA_UT && len >= 5 && d[0] & 1) {
            e->mtime = (int32_t)get32(d + 1);
            e->dated = true;
            e->local = false;
            return;
        }
        if (id == EXTRA_NTFS)
            ntfs_time(d, len, e);
        i += 4 + len;
    }
}

static const char *method_refused(uint16_t method) {
    switch (method) {
    case ZIP_STORED:
    case ZIP_DEFLATED:
        return NULL;
    case 9:
        return "Deflate64 compression is not supported";
    case 12:
        return "bzip2 compression is not supported";
    case 14:
        return "LZMA compression is not supported";
    case 93:
        return "Zstandard compression is not supported";
    case 95:
        return "xz compression is not supported";
    case 98:
        return "PPMd compression is not supported";
    default:
        return "its compression method is not supported";
    }
}

// What the Unix mode says the entry is, and its permission bits.
static void unix_mode(uint16_t mode, zip_entry_t *e) {
    switch (mode & 0170000) {
    case 0120000:
        e->kind = TAR_SYMLINK;
        break;
    case 0040000:
        e->kind = TAR_DIR;
        break;
    case 0020000:
        e->kind = TAR_CHARDEV;
        break;
    case 0060000:
        e->kind = TAR_BLOCKDEV;
        break;
    case 0010000:
        e->kind = TAR_FIFO;
        break;
    case 0140000:
        e->kind = TAR_OTHER;
        break;
    default:
        break;                              // a file, or permission bits alone
    }
    e->mode = mode & 07777;
}

zip_result_t zip_entry(const uint8_t *p, size_t have, uint64_t left, zip_entry_t *e) {
    if (have > left)
        have = (size_t)left;
    bool all = have == left || have >= ZIP_WINDOW;      // no more to be had
    if (have < ZIP_CENTRAL_LEN)
        return all ? ZIP_BAD : ZIP_MORE;
    if (!zip_is_central(p))
        return ZIP_BAD;
    size_t name_len = get16(p + 28), extra_len = get16(p + 30);
    size_t len = ZIP_CENTRAL_LEN + name_len + extra_len + get16(p + 32);
    if (len > left)
        return ZIP_BAD;
    if (have < ZIP_CENTRAL_LEN + name_len + extra_len && !all)
        return ZIP_MORE;

    memset(e, 0, sizeof(*e));
    e->len = len;
    uint16_t flags = get16(p + 8);
    e->method = get16(p + 10);
    e->dated = e->local = dos_time(get16(p + 14), get16(p + 12), &e->mtime);
    e->crc = get32(p + 16);
    e->packed = get32(p + 20);
    e->size = get32(p + 24);
    e->offset = get32(p + 42);
    e->zip64 = e->packed == UINT32_MAX || e->size == UINT32_MAX || e->offset == UINT32_MAX;

    uint8_t host = p[5];
    const uint8_t *name = p + ZIP_CENTRAL_LEN;
    if (name_len >= sizeof(e->name)) {
        e->refused = "name too long";
    } else {
        memcpy(e->name, name, name_len);
        if (memchr(name, '\0', name_len))
            e->refused = "not a valid name";
        // Some Windows programs write '\' between directories, against the format. As Info-ZIP
        // does, only for an entry made there that has no '/'.
        if (host == HOST_DOS && !strchr(e->name, '/'))
            for (char *c = e->name; *c; c++)
                if (*c == '\\')
                    *c = '/';
    }
    if (ZIP_CENTRAL_LEN + name_len < have) {
        size_t extra = have - ZIP_CENTRAL_LEN - name_len;
        extra_time(name + name_len, extra < extra_len ? extra : extra_len, e);
    }

    uint16_t mode = get16(p + 40);          // the high half of the external attributes
    bool moded = (host == HOST_UNIX || host == HOST_DARWIN) && mode;
    if (moded)
        unix_mode(mode, e);
    size_t shown = strlen(e->name);
    if (e->kind == TAR_FILE && shown && e->name[shown - 1] == '/')
        e->kind = TAR_DIR;
    if (!moded)
        e->mode = e->kind == TAR_DIR ? 0755 : 0644;
    if (!e->refused && e->kind == TAR_FILE)
        e->refused = flags & FLAG_ENCRYPTED ? "encrypted" : method_refused(e->method);
    return ZIP_OK;
}

uint32_t zip_local(const uint8_t *p) {
    if (get32(p) != SIG_LOCAL)
        return 0;
    return ZIP_LOCAL_LEN + get16(p + 26) + get16(p + 28);
}
