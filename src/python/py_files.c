// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// open() and the `os` module (docs/design/micropython.md §7): the script's files on the card, through
// script_call(). Core 0 has the files and tests every call; a number is all that is known of one here.
//
// - A file has a buffer, of what was read ahead or of what isn't written yet.
// - A file with something to write is on a list the collector follows, so that nothing written is lost with
//   it. Any other file the script lost hold of is closed after the collector has freed it: it makes no
//   request while it runs, so such a number waits in `lost` for the next one.

#include <string.h>

#include "py/builtin.h"
#include "py/gc.h"
#include "py/objstr.h"
#include "py/runtime.h"
#include "py/stream.h"
#include "py/unicode.h"

#include "py_files.h"

#ifndef NO_QSTR                         // upstream's scan for names knows none of SOS's headers
#include "core/core1_statics.h"
#include "files/openfiles_abi.h"
#include "script/script_bridge.h"
#include "script/script_core1.h"
#endif

#define BUFFER 1024                     // a file's to begin with
#define ROOM   SOS_IO_MAX               // once a script goes on through it, if there is memory
#define FILES  16                       // numbers seen here; core 0's limit is far below

typedef struct _py_open_t {
    mp_obj_base_t base;
    struct _py_open_t *next;            // on the list of those with something to write
    int fd;                             // -1: closed
    bool readable, writable, dirty;
    bool appends;                       // every write goes to the end
    bool ended;                         // what is in buf is all there is: the next read needn't ask
    bool on;                            // it filled buf once and goes on from there
    bool tight;                         // no memory for ROOM: not tried again, since a try may collect
    bool placed;                        // `place` is known
    uint16_t at, len, room;             // read ahead: buf[at..len); to write: buf[0..len)
    uint32_t place;                     // core 0's place in the file, its low bits: pieces end on multiples of
                                        // `room`, since the card layer reads what a piece shares
    mp_obj_t name;
    byte *buf;                          // `first`, or ROOM bytes
    byte first[BUFFER];
} py_open_t;

MP_REGISTER_ROOT_POINTER(struct _py_open_t *py_dirty_files);

// Where each number's file is, not as a pointer: the collector must not take it for a use of the file.
CORE1_STATIC_PYTHON static uintptr_t where[FILES];
CORE1_STATIC_PYTHON static uint32_t lost;      // numbers to close

// --- calls ----------------------------------------------------------------------------------------------

static MP_NORETURN void os_error(int32_t number, mp_obj_t name, const char *why) {
    vstr_t v;
    vstr_init(&v, 64);
    mp_print_t print = {&v, (mp_print_strn_t)vstr_add_strn};
    if (name != MP_OBJ_NULL) {
        mp_obj_print_helper(&print, name, PRINT_STR);
        vstr_add_str(&v, ": ");
    }
    vstr_add_str(&v, why);
    mp_obj_t args[] = {MP_OBJ_NEW_SMALL_INT(number), mp_obj_new_str_from_vstr(&v)};
    nlr_raise(mp_obj_new_exception_args(&mp_type_OSError, 2, args));
}

static void settle(py_open_t *f);

// A file the script lost hold of may be what is in the way, open for writing or one too many: they are written
// and closed now, not when the collector next runs. False: none was closed.
static MP_NOINLINE void write_all(void) {
    while (MP_STATE_VM(py_dirty_files)) {
        settle(MP_STATE_VM(py_dirty_files));
    }
}

// The collector takes any word on the C stack for a use, also one an earlier call left where a later frame
// has a slot it hasn't written: a file found so stays open. So what may come to reclaim() starts on zeros.
// (ASan would keep the array somewhere else.)
static MP_NOINLINE __attribute__((no_sanitize_address)) void wipe_stack(void) {
    volatile uint32_t old[512];
    for (size_t i = 0; i < MP_ARRAY_SIZE(old); i++) {
        old[i] = 0;
    }
}

static MP_NOINLINE bool reclaim(void) {
    write_all();
    wipe_stack();
    gc_collect();
    return lost;
}

static void close_lost(void) {
    const uint8_t *g;
    uint32_t n;
    int32_t value;
    while (lost) {
        unsigned fd = (unsigned)__builtin_ctz(lost);
        lost &= lost - 1;
        // Its data was written, or it was only read: an error says nothing to anybody. The payload may be
        // the next call's own already.
        script_call(&(script_call_t){SOS_CALL_CLOSE, {fd}}, script_job.data, 0, &value, &g, &n);
    }
}

// `name`: what an error is about, or MP_OBJ_NULL. A stop asked meanwhile comes first.
static int32_t call_on(mp_obj_t name, const script_call_t *c, const void *data, size_t len, const uint8_t **got,
                       uint32_t *got_len) {
    const uint8_t *g;
    uint32_t n;
    int32_t value;
    py_stack_mark();
    close_lost();
    script_result_t r = script_call(c, data ? data : script_job.data, len, &value, &g, &n);
    if (r != SCRIPT_OK) {
        char why[sizeof(((script_ans_t *)0)->error)];
        strcpy(why, script_error());            // reclaim() may make calls of its own
        if ((value == SOS_EBUSY || value == SOS_EMFILE || value == SOS_ENFILE) && c->number != SOS_CALL_WRITE &&
            reclaim()) {
            return call_on(name, c, data, len, got, got_len);
        }
        py_enter_hook();
        os_error(value, name, why);
    }
    if (got) {
        *got = g;
        *got_len = n;
    }
    return value;
}

// A path as the calls take it, absolute, in `to`.
static size_t path_of(mp_obj_t path, char to[SCRIPT_REQ_PATH_MAX]) {
    size_t len;
    const char *p = mp_obj_str_get_data(path, &len);
    if (memchr(p, 0, len)) {
        mp_raise_ValueError(MP_ERROR_TEXT("the path contains a NUL byte"));
    }
    if (!len) {
        os_error(SOS_ENOENT, MP_OBJ_NULL, "no path given");
    }
    if (!script_path_to(to, p)) {
        os_error(SOS_ENAMETOOLONG, path, "path too long");
    }
    return strlen(to);
}

static MP_NOINLINE int32_t path_call(uint32_t number, mp_obj_t path, uint32_t a, uint32_t b,
                                     const uint8_t **got, uint32_t *got_len) {
    char to[SCRIPT_REQ_PATH_MAX];
    size_t len = path_of(path, to);
    py_enter_hook();
    return call_on(path, &(script_call_t){number, {a, b}}, to, len, got, got_len);
}

static int32_t call_path(uint32_t number, mp_obj_t path, uint32_t a, uint32_t b, const uint8_t **got,
                         uint32_t *got_len) {
    wipe_stack();
    return path_call(number, path, a, b, got, got_len);
}

// --- a file's buffer --------------------------------------------------------------------------------------

static void clean(py_open_t *f) {
    for (py_open_t **p = &MP_STATE_VM(py_dirty_files); *p; p = &(*p)->next) {
        if (*p == f) {
            *p = f->next;
            break;
        }
    }
    f->next = NULL;
    f->dirty = false;
    f->len = f->at = 0;
}

static void write_out(py_open_t *f, const byte *data, size_t len) {
    while (len) {
        size_t n = len < SOS_IO_MAX ? len : SOS_IO_MAX;
        n = (size_t)call_on(f->name, &(script_call_t){SOS_CALL_WRITE, {(uint32_t)f->fd}}, data, n, NULL, NULL);
        if (!n) {
            os_error(SOS_ENOSPC, f->name, "card full");
        }
        f->place += (uint32_t)n;
        data += n;
        len -= n;
        if (len) {
            py_enter_hook();            // a long write: a stop gets through
        }
    }
}

static int64_t move(py_open_t *f, int64_t offset, uint32_t whence) {
    const uint8_t *got;
    uint32_t len;
    uint64_t o = (uint64_t)offset;
    const script_call_t c = {SOS_CALL_LSEEK, {(uint32_t)f->fd, whence, (uint32_t)o, (uint32_t)(o >> 32)}};
    call_on(f->name, &c, NULL, 0, &got, &len);
    int64_t to;
    memcpy(&to, got, sizeof(to));
    f->place = (uint32_t)to;
    f->placed = !f->appends || whence == SOS_SEEK_END;
    return to;
}

// Nothing in the buffer after it: the card's position is the script's.
static void settle(py_open_t *f) {
    f->ended = f->on = false;
    if (f->dirty) {
        size_t len = f->len;
        clean(f);                       // before a write that raises: it isn't tried again
        write_out(f, f->buf, len);
    } else {
        int64_t back = (int64_t)f->at - f->len;
        f->at = f->len = 0;
        if (back) {
            move(f, back, SOS_SEEK_CUR);
        }
    }
}

// The buffer is empty. A larger one for a script that goes on, if there is memory.
static void grow(py_open_t *f) {
    if (f->on && f->room < ROOM && !f->tight) {
        byte *b = m_new_maybe(byte, ROOM);
        f->tight = !b;
        if (b) {
            f->buf = b;
            f->room = ROOM;
        }
    }
}

static void to_write(py_open_t *f, size_t len) {
    f->len = (uint16_t)len;
    if (len && !f->dirty) {
        f->dirty = true;
        f->next = MP_STATE_VM(py_dirty_files);
        MP_STATE_VM(py_dirty_files) = f;
    }
}

// `len` bytes more to write. What goes to core 0 ends where a piece of the file does, so that none is read
// back to be completed; the rest stays in the buffer. A failure raises, and the piece being written is dropped.
static void add(py_open_t *f, const byte *s, size_t len) {
    while (len || f->len >= f->room - f->place % f->room) {
        if (!f->len) {
            grow(f);
        }
        size_t whole = f->room - f->place % f->room;        // from `place` to the piece's end
        bool full = f->len >= whole, long_one = !f->len && len >= whole;
        if ((full || long_one) && !f->placed) {
            move(f, 0, SOS_SEEK_END);   // appended to: only the end says where
        } else if (full) {
            py_enter_hook();
            size_t rest = f->len - whole;
            clean(f);                   // before a write that raises: it isn't tried again
            write_out(f, f->buf, whole);
            memmove(f->buf, f->buf + whole, rest);
            to_write(f, rest);
            f->on = true;
        } else if (long_one) {
            size_t n = SOS_IO_MAX - f->place % SOS_IO_MAX;
            if (n > len) {
                n = len - (f->place + (uint32_t)len) % f->room;
            }
            py_enter_hook();
            write_out(f, s, n);
            f->on = true;
            s += n;
            len -= n;
        } else {
            size_t n = len < whole - f->len ? len : whole - f->len;
            memcpy(f->buf + f->len, s, n);
            to_write(f, f->len + n);
            s += n;
            len -= n;
        }
    }
}

static void need_open(const py_open_t *f) {
    py_stack_mark();
    if (f->fd < 0) {
        mp_raise_ValueError(MP_ERROR_TEXT("the file is closed"));
    }
}

static mp_uint_t file_read(mp_obj_t self, void *to, mp_uint_t size, int *errcode) {
    py_open_t *f = MP_OBJ_TO_PTR(self);
    need_open(f);
    if (!f->readable) {
        *errcode = SOS_EBADF;
        return MP_STREAM_ERROR;
    }
    py_enter_hook();
    if (f->dirty) {
        settle(f);
    }
    if (f->at == f->len && size) {
        const uint8_t *got;
        uint32_t len;
        f->at = f->len = 0;
        if (f->ended) {                 // said once without asking: a file that grew is read on by the next
            f->ended = false;
            return 0;
        }
        grow(f);
        // Someone who seeks between reads gets the small piece again, whatever the buffer's size.
        uint32_t most = f->on ? f->room : BUFFER;
        bool direct = size > most;
        if (direct) {
            most = size < SOS_IO_MAX ? (uint32_t)size : SOS_IO_MAX;
        }
        call_on(f->name, &(script_call_t){SOS_CALL_READ, {(uint32_t)f->fd, most}}, NULL, 0, &got, &len);
        f->ended = len && script_call_at_end();
        f->place += len;
        if (direct) {
            memcpy(to, got, len);
            return len;
        }
        f->on = true;
        memcpy(f->buf, got, len);
        f->len = (uint16_t)len;
    }
    size_t n = (size_t)(f->len - f->at) < size ? (size_t)(f->len - f->at) : size;
    memcpy(to, f->buf + f->at, n);
    f->at = (uint16_t)(f->at + n);
    return n;
}

static mp_uint_t file_write(mp_obj_t self, const void *from, mp_uint_t size, int *errcode) {
    py_open_t *f = MP_OBJ_TO_PTR(self);
    need_open(f);
    if (!f->writable) {
        *errcode = SOS_EBADF;
        return MP_STREAM_ERROR;
    }
    py_enter_hook();
    if (!f->dirty && (f->len || f->ended)) {
        settle(f);                      // it was read from
        f->placed = f->placed && !f->appends;
    }
    add(f, from, size);
    return size;
}

static void close_file(py_open_t *f) {
    uint32_t fd = (uint32_t)f->fd;
    nlr_buf_t nlr;
    if (nlr_push(&nlr) == 0) {
        if (f->dirty) {
            settle(f);
        }
        nlr_pop();
    } else {                            // closed all the same
        f->fd = -1;
        where[fd] = 0;
        lost |= 1u << fd;
        nlr_jump(nlr.ret_val);
    }
    f->fd = -1;
    where[fd] = 0;
    call_on(f->name, &(script_call_t){SOS_CALL_CLOSE, {fd}}, NULL, 0, NULL, NULL);
}

static mp_uint_t file_ioctl(mp_obj_t self, mp_uint_t request, uintptr_t arg, int *errcode) {
    py_open_t *f = MP_OBJ_TO_PTR(self);
    if (request == MP_STREAM_CLOSE) {
        if (f->fd >= 0) {
            close_file(f);
        }
        return 0;
    }
    need_open(f);
    if (request == MP_STREAM_FLUSH) {
        if (f->dirty) {
            settle(f);
        }
        return 0;
    }
    if (request == MP_STREAM_SEEK) {
        struct mp_stream_seek_t *s = (struct mp_stream_seek_t *)arg;
        settle(f);
        int64_t to = move(f, s->offset, (uint32_t)s->whence);
        if (to >= UINT32_MAX) {         // mp_off_t has 32 bits on a board, and its -1 is an error
            if (s->whence == MP_SEEK_CUR) {
                move(f, -(int64_t)s->offset, SOS_SEEK_CUR);
            }
            mp_raise_msg(&mp_type_OverflowError, MP_ERROR_TEXT("the file's place is past 4 GiB"));
        }
        s->offset = (mp_off_t)to;
        return 0;
    }
    if (request == MP_STREAM_GET_FILENO) {
        return (mp_uint_t)f->fd;
    }
    *errcode = SOS_EINVAL;
    return MP_STREAM_ERROR;
}

static void file_print(const mp_print_t *print, mp_obj_t self, mp_print_kind_t kind) {
    py_open_t *f = MP_OBJ_TO_PTR(self);
    (void)kind;
    mp_printf(print, "<%sfile ", f->fd < 0 ? "closed " : "");
    mp_obj_print_helper(print, f->name, PRINT_REPR);
    mp_print_str(print, ">");
}

static const mp_rom_map_elem_t file_table[] = {
    {MP_ROM_QSTR(MP_QSTR_read), MP_ROM_PTR(&mp_stream_read_obj)},
    {MP_ROM_QSTR(MP_QSTR_readinto), MP_ROM_PTR(&mp_stream_readinto_obj)},
    {MP_ROM_QSTR(MP_QSTR_readline), MP_ROM_PTR(&mp_stream_unbuffered_readline_obj)},
    {MP_ROM_QSTR(MP_QSTR_readlines), MP_ROM_PTR(&mp_stream_unbuffered_readlines_obj)},
    {MP_ROM_QSTR(MP_QSTR_write), MP_ROM_PTR(&mp_stream_write_obj)},
    {MP_ROM_QSTR(MP_QSTR_seek), MP_ROM_PTR(&mp_stream_seek_obj)},
    {MP_ROM_QSTR(MP_QSTR_tell), MP_ROM_PTR(&mp_stream_tell_obj)},
    {MP_ROM_QSTR(MP_QSTR_flush), MP_ROM_PTR(&mp_stream_flush_obj)},
    {MP_ROM_QSTR(MP_QSTR_close), MP_ROM_PTR(&mp_stream_close_obj)},
    {MP_ROM_QSTR(MP_QSTR___enter__), MP_ROM_PTR(&mp_identity_obj)},
    {MP_ROM_QSTR(MP_QSTR___exit__), MP_ROM_PTR(&mp_stream___exit___obj)},
};
static MP_DEFINE_CONST_DICT(file_dict, file_table);

static const mp_stream_p_t text_stream = {file_read, file_write, file_ioctl, .is_text = 1};
static const mp_stream_p_t byte_stream = {file_read, file_write, file_ioctl, .is_text = 0};
static MP_DEFINE_CONST_OBJ_TYPE(text_type, MP_QSTR_TextIOWrapper, MP_TYPE_FLAG_ITER_IS_STREAM, print,
                                file_print, protocol, &text_stream, locals_dict, &file_dict);
static MP_DEFINE_CONST_OBJ_TYPE(byte_type, MP_QSTR_FileIO, MP_TYPE_FLAG_ITER_IS_STREAM, print,
                                file_print, protocol, &byte_stream, locals_dict, &file_dict);

// --- open() -----------------------------------------------------------------------------------------------

// "r", "w", "a" or "x", with "+", and "b" or "t": as Python has them, in any order.
static uint32_t flags_of(const char *mode, bool *text) {
    char kind = 0;
    bool plus = false, binary = false, said = false;
    for (const char *m = mode; *m; m++) {
        if (strchr("rwax", *m) && !kind) {
            kind = *m;
        } else if (*m == '+' && !plus) {
            plus = true;
        } else if ((*m == 'b' || *m == 't') && !said) {
            said = true;
            binary = *m == 'b';
        } else {
            kind = 0;
            break;
        }
    }
    if (!kind) {
        mp_raise_msg_varg(&mp_type_ValueError, MP_ERROR_TEXT("invalid mode '%s'"), mode);
    }
    *text = !binary;
    uint32_t access = plus ? SOS_O_RDWR : kind == 'r' ? SOS_O_RDONLY : SOS_O_WRONLY;
    return access | (kind == 'w' ? SOS_O_CREAT | SOS_O_TRUNC : kind == 'a' ? SOS_O_CREAT | SOS_O_APPEND
                     : kind == 'x' ? SOS_O_CREAT | SOS_O_EXCL : 0);
}

static mp_obj_t py_open(size_t n, const mp_obj_t *args, mp_map_t *kw) {
    enum { FILE_, MODE, BUFFERING, ENCODING };
    static const mp_arg_t allowed[] = {
        {MP_QSTR_file, MP_ARG_OBJ | MP_ARG_REQUIRED, {.u_rom_obj = MP_ROM_NONE}},
        {MP_QSTR_mode, MP_ARG_OBJ, {.u_rom_obj = MP_ROM_QSTR(MP_QSTR_r)}},
        {MP_QSTR_buffering, MP_ARG_INT, {.u_int = -1}},                     // taken for other Pythons' sake
        {MP_QSTR_encoding, MP_ARG_OBJ, {.u_rom_obj = MP_ROM_NONE}},
    };
    mp_arg_val_t a[MP_ARRAY_SIZE(allowed)];
    mp_arg_parse_all(n, args, kw, MP_ARRAY_SIZE(allowed), allowed, a);
    bool text;
    uint32_t flags = flags_of(mp_obj_str_get_str(a[MODE].u_obj), &text);
    // The object first: no number is left without one when there is no memory for it.
    py_open_t *f = mp_obj_malloc(py_open_t, text ? &text_type : &byte_type);
    f->next = NULL;
    f->fd = -1;
    f->readable = (flags & 3) != SOS_O_WRONLY;
    f->writable = (flags & 3) != SOS_O_RDONLY;
    f->appends = flags & SOS_O_APPEND;
    f->placed = !f->appends;
    f->dirty = f->ended = f->on = f->tight = false;
    f->at = f->len = 0;
    f->place = 0;
    f->room = BUFFER;
    f->buf = f->first;
    f->name = a[FILE_].u_obj;
    int32_t fd = call_path(SOS_CALL_OPEN, f->name, flags, 0666, NULL, NULL);
    if (fd < 0 || fd >= FILES) {
        os_error(SOS_EMFILE, f->name, "too many open files");
    }
    f->fd = fd;
    where[fd] = ~(uintptr_t)f;
    return MP_OBJ_FROM_PTR(f);
}
MP_DEFINE_CONST_FUN_OBJ_KW(mp_builtin_open_obj, 0, py_open);

// --- what the interpreter asks ------------------------------------------------------------------------------

void py_files_begin(void) {
    memset(where, 0, sizeof(where));
    lost = 0;
}

// Right after it freed what it could, and before anything else is made in that place.
void py_files_collected(void) {
    for (unsigned fd = 0; fd < FILES; fd++) {
        if (where[fd] && !gc_nbytes((void *)~where[fd])) {
            where[fd] = 0;
            lost |= 1u << fd;
        }
    }
}

// Core 0 closes them all; what is still in a buffer is written here. Each is tried, also after an abort, so
// nothing looks for a stop before the last; the first error counts.
void py_files_end(void) {
    const py_open_t *bad = NULL;
    int32_t number = 0;
    char why[sizeof(((script_ans_t *)0)->error)];
    for (py_open_t *f; (f = MP_STATE_VM(py_dirty_files)) != NULL;) {
        uint32_t len = f->len;
        clean(f);
        for (uint32_t at = 0; at < len;) {
            int32_t n;
            const uint8_t *got;
            uint32_t got_len;
            bool ok = script_call(&(script_call_t){SOS_CALL_WRITE, {(uint32_t)f->fd}},
                                  f->buf + at, len - at, &n, &got, &got_len) == SCRIPT_OK;
            if (ok && n > 0) {
                at += (uint32_t)n;
                continue;
            }
            if (!bad) {
                bad = f;
                number = ok ? SOS_ENOSPC : n;
                strcpy(why, ok ? "card full" : script_error());
            }
            break;
        }
    }
    if (bad) {
        os_error(number, bad->name, why);
    }
}

// What a line wrote is on the card when the prompt is back: it may wait there for hours. And a file nobody can use
// any more is closed, so that others can open it; only a collection can tell, so there is one while any is open.
void py_files_line(void) {
    write_all();
    for (unsigned fd = 0; fd < FILES; fd++) {
        if (where[fd]) {
            reclaim();
            break;
        }
    }
    close_lost();
}

// --- os -----------------------------------------------------------------------------------------------------

static mp_obj_t os_remove(mp_obj_t path) {
    call_path(SOS_CALL_UNLINK, path, 0, 0, NULL, NULL);
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_1(os_remove_obj, os_remove);

static mp_obj_t os_mkdir(mp_obj_t path) {
    call_path(SOS_CALL_MKDIR, path, 0777, 0, NULL, NULL);
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_1(os_mkdir_obj, os_mkdir);

static mp_obj_t os_rmdir(mp_obj_t path) {
    call_path(SOS_CALL_RMDIR, path, 0, 0, NULL, NULL);
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_1(os_rmdir_obj, os_rmdir);

static MP_NOINLINE void rename_call(mp_obj_t from, mp_obj_t to) {
    char both[2 * SCRIPT_REQ_PATH_MAX];
    size_t n = path_of(from, both), m = path_of(to, both + n);
    py_enter_hook();
    call_on(from, &(script_call_t){SOS_CALL_RENAME, {(uint32_t)n}}, both, n + m, NULL, NULL);
}

static mp_obj_t os_rename(mp_obj_t from, mp_obj_t to) {
    wipe_stack();
    rename_call(from, to);
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_2(os_rename_obj, os_rename);

// (mode, inode, 0, 1, uid, gid, size, time, time, time), as Python's; the card keeps one time.
static mp_obj_t os_stat(mp_obj_t path) {
    const uint8_t *got;
    uint32_t len;
    sos_stat_t st;
    call_path(SOS_CALL_STAT, path, sizeof(st), 0, &got, &len);
    memcpy(&st, got, sizeof(st));
    mp_obj_t when = mp_obj_new_int_from_ll(st.mtime);
    mp_obj_t t[] = {
        mp_obj_new_int_from_uint(st.mode), mp_obj_new_int_from_uint(st.ino), MP_OBJ_NEW_SMALL_INT(0),
        MP_OBJ_NEW_SMALL_INT(1), mp_obj_new_int_from_uint(st.uid), mp_obj_new_int_from_uint(st.gid),
        mp_obj_new_int_from_ull(st.size), when, when, when,
    };
    return mp_obj_new_tuple(MP_ARRAY_SIZE(t), t);
}
static MP_DEFINE_CONST_FUN_OBJ_1(os_stat_obj, os_stat);

// The names of a page of entries; the page is core 0's payload, and nothing asks it for more meanwhile.
static void names(mp_obj_t list, const uint8_t *p, uint32_t len) {
    while (len >= sizeof(sos_dirent_t)) {
        sos_dirent_t e;
        memcpy(&e, p, sizeof(e));
        if (e.bytes > len || e.name_at >= e.bytes) {
            break;
        }
        const char *name = (const char *)p + e.name_at;
        size_t n = strnlen(name, (size_t)(e.bytes - e.name_at));
        // A name needn't be UTF-8, and one with other bytes in place of its own would open nothing.
        bool utf8 = unicode_encoding_check(MP_ENCODING_UTF8, (const byte *)name, n);
        mp_obj_list_append(list, utf8 ? mp_obj_new_str(name, n) : mp_obj_new_bytes((const byte *)name, n));
        p += e.bytes;
        len -= e.bytes;
    }
}

// However a listing ends before its time, an abort included (which passes every nlr_push()), its directory is
// closed: core 0 has few places for them, and a prompt lives on.
typedef struct {
    nlr_jump_callback_node_t node;
    uint32_t dir;
} listing_t;

static void listing_left(void *node) {
    int32_t value;
    const uint8_t *got;
    uint32_t len;
    script_call(&(script_call_t){SOS_CALL_CLOSEDIR, {((listing_t *)node)->dir}}, script_job.data, 0, &value, &got, &len);
}

static mp_obj_t os_listdir(size_t n, const mp_obj_t *args) {
    mp_obj_t path = n ? args[0] : mp_obj_new_str_from_cstr("."), list = mp_obj_new_list(0, NULL);
    listing_t l = {.dir = (uint32_t)call_path(SOS_CALL_OPENDIR, path, 0, 0, NULL, NULL)};
    nlr_push_jump_callback(&l.node, listing_left);
    const uint8_t *got;
    uint32_t len;
    do {
        py_enter_hook();
        call_on(path, &(script_call_t){SOS_CALL_READDIR, {l.dir, SOS_IO_MAX}}, NULL, 0, &got, &len);
        names(list, got, len);
    } while (len);
    nlr_pop_jump_callback(false);
    call_on(path, &(script_call_t){SOS_CALL_CLOSEDIR, {l.dir}}, NULL, 0, NULL, NULL);
    return list;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(os_listdir_obj, 0, 1, os_listdir);

// What the script wrote to the file so far is on the card, also if the power fails now.
static mp_obj_t os_fsync(mp_obj_t file) {
    const mp_obj_type_t *type = mp_obj_get_type(file);
    if (type != &text_type && type != &byte_type) {
        mp_raise_TypeError(MP_ERROR_TEXT("fsync needs an open file"));
    }
    py_open_t *f = MP_OBJ_TO_PTR(file);
    need_open(f);
    if (f->dirty) {
        settle(f);
    }
    call_on(f->name, &(script_call_t){SOS_CALL_FSYNC, {(uint32_t)f->fd}}, NULL, 0, NULL, NULL);
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_1(os_fsync_obj, os_fsync);

static mp_obj_t os_getcwd(void) {
    return mp_obj_new_str_from_cstr(script_job.cwd);
}
static MP_DEFINE_CONST_FUN_OBJ_0(os_getcwd_obj, os_getcwd);

static const mp_rom_map_elem_t os_table[] = {
    {MP_ROM_QSTR(MP_QSTR___name__), MP_ROM_QSTR(MP_QSTR_os)},
    {MP_ROM_QSTR(MP_QSTR_fsync), MP_ROM_PTR(&os_fsync_obj)},
    {MP_ROM_QSTR(MP_QSTR_getcwd), MP_ROM_PTR(&os_getcwd_obj)},
    {MP_ROM_QSTR(MP_QSTR_listdir), MP_ROM_PTR(&os_listdir_obj)},
    {MP_ROM_QSTR(MP_QSTR_mkdir), MP_ROM_PTR(&os_mkdir_obj)},
    {MP_ROM_QSTR(MP_QSTR_remove), MP_ROM_PTR(&os_remove_obj)},
    {MP_ROM_QSTR(MP_QSTR_rename), MP_ROM_PTR(&os_rename_obj)},
    {MP_ROM_QSTR(MP_QSTR_rmdir), MP_ROM_PTR(&os_rmdir_obj)},
    {MP_ROM_QSTR(MP_QSTR_stat), MP_ROM_PTR(&os_stat_obj)},
    {MP_ROM_QSTR(MP_QSTR_unlink), MP_ROM_PTR(&os_remove_obj)},
};
static MP_DEFINE_CONST_DICT(os_dict, os_table);
const mp_obj_module_t mp_module_os = {.base = {&mp_type_module}, .globals = (mp_obj_dict_t *)&os_dict};
MP_REGISTER_EXTENSIBLE_MODULE(MP_QSTR_os, mp_module_os);
