// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A native program's calls, looked at before anything is done: see run.h.

#include "native/run.h"

#include <string.h>

#include "core/memlimit.h"
#include "net/progconn_abi.h"

static native_look_t answer(int32_t value) {
    return (native_look_t){ .what = NATIVE_ANSWER, .value = value };
}

// No call moves more: what it did move is its answer.
static uint32_t cut(uint32_t bytes) {
    return bytes < SOS_IO_MAX ? bytes : SOS_IO_MAX;
}

// A request with a path of the program's, its other numbers in `x`.
static native_look_t with_path(const box_mem_t *mem, uint32_t number, const uint32_t a[4], uint32_t x0,
                               uint32_t x1) {
    if (a[1] > SOS_PATH_LONG)
        return answer(-SOS_ENAMETOOLONG);
    if (!box_may(mem, a[0], a[1], false))
        return answer(-SOS_EFAULT);
    return (native_look_t){ .what = NATIVE_ASK, .in = { { a[0], a[1] } },
                            .req = { .number = number, .arg = { x0, x1 }, .len = a[1] } };
}

// The same with room at `to` for an answer of `bytes`.
static native_look_t into(const box_mem_t *mem, native_look_t l, uint32_t to, uint32_t bytes) {
    if (l.what != NATIVE_ASK)
        return l;
    if (!box_may(mem, to, bytes, true))
        return answer(-SOS_EFAULT);
    l.out = (native_part_t){ to, cut(bytes) };
    return l;
}

static native_look_t by_number(uint32_t number, uint32_t x0, uint32_t x1) {
    return (native_look_t){ .what = NATIVE_ASK, .req = { .number = number, .arg = { x0, x1 } } };
}

native_look_t native_look(const box_mem_t *mem, uint32_t number, const uint32_t a[4]) {
    native_look_t l;
    switch (number) {
    case SOS_CALL_EXIT:
        return (native_look_t){ .what = NATIVE_EXIT, .value = (int32_t)(a[0] & 0xff) };
    case SOS_CALL_ISATTY:
        return (native_look_t){ .what = NATIVE_TTY, .value = (int32_t)a[0] };
    case SOS_CALL_GETCWD:
        return into(mem, by_number(number, cut(a[1]), 0), a[0], a[1]);
    case SOS_CALL_TIME:
        return into(mem, by_number(number, 0, 0), a[0], sizeof(int64_t));
    case SOS_CALL_CLOCK:
        if (!box_may(mem, a[0], sizeof(int64_t), true))
            return answer(-SOS_EFAULT);
        return (native_look_t){ .what = NATIVE_CLOCK, .at = a[0] };
    case SOS_CALL_HEAP:
        if (!box_may(mem, a[0], 2 * sizeof(uint32_t), true))
            return answer(-SOS_EFAULT);
        return (native_look_t){ .what = NATIVE_HEAP, .at = a[0], .value = a[3] == SOS_HEAP_ASKS,
                                .use = a[2] == SOS_USE_BYTES && a[1] % 4 == 0 && box_may(mem, a[1], a[2], true) ? a[1] : 0 };
    case SOS_CALL_HEAP_TO:
        return (native_look_t){ .what = NATIVE_HEAP_TO, .at = a[0] };
    case SOS_CALL_OUTPUT_CUT:
        return (native_look_t){ .what = NATIVE_SAYS_CUT };
    case SOS_CALL_SLEEP:
        return (native_look_t){ .what = NATIVE_SLEEP, .us = (uint64_t)a[1] << 32 | a[0] };
    case SOS_CALL_WRITE:
        if (!box_may(mem, a[1], a[2], false))
            return answer(-SOS_EFAULT);
        if (a[0] != 1 && a[0] != 2) {
            l = by_number(number, a[0], 0);
            l.in[0] = (native_part_t){ a[1], cut(a[2]) };
            l.req.len = l.in[0].len;
            return l;
        }
        if (!a[2])
            return answer(0);
        return (native_look_t){ .what = NATIVE_PRINT, .value = (int32_t)a[0], .at = a[1], .len = cut(a[2]) };
    case SOS_CALL_READ:
    case SOS_CALL_FSTAT:
    case SOS_CALL_READDIR:
        return into(mem, by_number(number, a[0], cut(a[2])), a[1], a[2]);
    case SOS_CALL_CLOSE:
    case SOS_CALL_FSYNC:
    case SOS_CALL_CLOSEDIR:
        return by_number(number, a[0], 0);
    case SOS_CALL_LSEEK:
        l = into(mem, by_number(number, a[0], a[2]), a[1], sizeof(int64_t));
        if (l.what == NATIVE_ASK)       // the box has it readable too
            memcpy(&l.req.arg[2], (const void *)(uintptr_t)a[1], sizeof(int64_t));
        return l;
    case SOS_CALL_FSETATTR:
        l = by_number(number, a[0], a[1]);
        l.req.arg[2] = a[2];
        l.req.arg[3] = a[3];
        return l;
    case SOS_CALL_UTIMENS:
    case SOS_CALL_TAKE_PERM:
    case SOS_CALL_OPEN:
        return with_path(mem, number, a, a[2], a[3]);
    case SOS_CALL_ACCESS:
    case SOS_CALL_MKDIR:
    case SOS_CALL_CHMOD:
        return with_path(mem, number, a, a[2], 0);
    case SOS_CALL_UNLINK:
    case SOS_CALL_RMDIR:
    case SOS_CALL_OPENDIR:
        return with_path(mem, number, a, 0, 0);
    case SOS_CALL_STAT:
        return into(mem, with_path(mem, number, a, cut(a[3]), 0), a[2], a[3]);
    case SOS_CALL_PROGRESS:
        if (a[1] > SOS_PROGRESS_MAX)
            return answer(-SOS_EINVAL);
        return with_path(mem, number, a, a[2], 0);
    case SOS_CALL_KEEP:
        return with_path(mem, number, a, a[2], 0);
    case SOS_CALL_MKDIR_STAT:           // the mode and the bytes in one word
        return into(mem, with_path(mem, number, a, a[2] & 0xffff, a[2] >> 16), a[3], a[2] >> 16);
    case SOS_CALL_SETATTR_IF:
        l = with_path(mem, number, a, a[1], 0);
        if (l.what != NATIVE_ASK)
            return l;
        if (a[3] != sizeof(sos_attr_if_t))
            return answer(-SOS_EINVAL);
        if (!box_may(mem, a[2], a[3], false))
            return answer(-SOS_EFAULT);
        l.in[1] = (native_part_t){ a[2], a[3] };
        l.req.len += a[3];
        return l;
    case SOS_CALL_UNLINK_IF:
        l = with_path(mem, number, a, a[1], 0);
        if (l.what != NATIVE_ASK)
            return l;
        if (a[3] != sizeof(sos_file_is_t) && a[3] != sizeof(sos_file_same_t))
            return answer(-SOS_EINVAL);
        if (!box_may(mem, a[2], a[3], false))
            return answer(-SOS_EFAULT);
        l.in[1] = (native_part_t){ a[2], a[3] };
        l.req.len += a[3];
        return l;
    case SOS_CALL_RENAME_AS:            // the second path's bytes, with the flags over them, and a name behind it (SOS_RENAME_PERM)
    case SOS_CALL_RENAME: {
        uint32_t flags = number == SOS_CALL_RENAME ? 0 : a[3] & ~0xffffu, bytes = a[3] - flags;
        l = with_path(mem, number, a, a[1], flags);
        if (l.what != NATIVE_ASK)
            return l;
        if (bytes > SOS_PATH_LONG)
            return answer(-SOS_ENAMETOOLONG);
        bytes += flags >> 24;
        if (!box_may(mem, a[2], bytes, false))
            return answer(-SOS_EFAULT);
        l.in[1] = (native_part_t){ a[2], bytes };
        l.req.len += bytes;
        return l;
    }
    case SOS_CALL_SCREEN_OPEN:
        return into(mem, by_number(number, cut(a[1]), 0), a[0], a[1]);
    case SOS_CALL_SCREEN_DRAW:          // too long is refused, not cut: half a row is no draw
        if (!box_may(mem, a[0], a[1], false))
            return answer(-SOS_EFAULT);
        if (a[1] > SOS_SCREEN_DATA)
            return answer(-SOS_EINVAL);
        l = by_number(number, 0, 0);
        l.in[0] = (native_part_t){ a[0], a[1] };
        l.req.len = a[1];
        return l;
    case SOS_CALL_SCREEN_KEY:
        return into(mem, by_number(number, cut(a[1]), a[2]), a[0], a[1]);
    case SOS_CALL_SCREEN_CLOSE:
        return by_number(number, 0, 0);
    // Connections (net/progconn_abi.h). Core 0 answers -SOS_ENOSYS where it has none.
    case SOS_CALL_SECRET_SEND:
    case SOS_CALL_RUN:
    case SOS_CALL_CONNECT:              // too long is refused, not cut: half a structure is none
        if (!box_may(mem, a[0], a[1], false))
            return answer(-SOS_EFAULT);
        if (a[1] > SOS_IO_MAX)
            return answer(-SOS_EINVAL);
        l = by_number(number, 0, 0);
        l.in[0] = (native_part_t){ a[0], a[1] };
        l.req.len = a[1];
        return l;
    case SOS_CALL_LOG:
        if (!a[1] || a[1] > SOS_LOG_TEXT)
            return answer(-SOS_EINVAL);
        if (!box_may(mem, a[0], a[1], false))
            return answer(-SOS_EFAULT);
        l = by_number(number, 0, 0);
        l.in[0] = (native_part_t){ a[0], a[1] };
        l.req.len = a[1];
        return l;
    case SOS_CALL_START_TLS:            // the other words are kept for a later version: 0 until then
        return a[1] || a[2] ? answer(-SOS_EINVAL) : by_number(number, a[0], 0);
    case SOS_CALL_RUN_INFO:
    case SOS_CALL_CONN_INFO:
        return into(mem, by_number(number, a[0], cut(a[2])), a[1], a[2]);
    case SOS_CALL_POLL:
        if (!a[1] || a[1] > SOS_POLL_MAX)
            return answer(-SOS_EINVAL);
        l = into(mem, by_number(number, a[2], 0), a[0], a[1] * (uint32_t)sizeof(sos_poll_t));
        if (l.what == NATIVE_ASK) {     // the box has it readable too
            l.in[0] = l.out;
            l.req.len = l.out.len;
        }
        return l;
    case SOS_CALL_RANDOM:
    case SOS_CALL_RANDOM_KEY:
        return into(mem, by_number(number, cut(a[1]), 0), a[0], a[1]);
    default:
        return answer(-SOS_ENOSYS);
    }
}

// The words from `n` on of a list whose pointers start at `ptr` and strings at `*text`.
static bool put(uint8_t *out, uint32_t at, uint32_t ptr, uint32_t *text, int n, char *const *words) {
    for (int i = 0; i < n; i++) {
        size_t len = strlen(words[i]) + 1;
        if (len > NATIVE_ARGS_MAX - *text)
            return false;
        if (out) {
            uint32_t v = at + *text;
            memcpy(out + ptr + 4 * (uint32_t)i, &v, 4);
            memcpy(out + *text, words[i], len);
        }
        *text += (uint32_t)len;
    }
    if (out)
        memset(out + ptr + 4 * (uint32_t)n, 0, 4);
    return true;
}

uint32_t native_args(uint8_t *out, uint32_t at, int argc, char *const *argv, int envc, char *const *env) {
    if (argc < 0 || argc > NATIVE_WORDS || envc < 0 || envc > NATIVE_WORDS)
        return 0;
    uint32_t envp = 4 * ((uint32_t)argc + 1), text = envp + 4 * ((uint32_t)envc + 1);
    if (!put(out, at, 0, &text, argc, argv) || !put(out, at, envp, &text, envc, env))
        return 0;
    return (text + 7) & ~7u;            // NATIVE_ARGS_MAX is a multiple of 8
}

// --- what is cleared of it, and when ---

core1_span_t native_gap(const load_t *l, uint32_t cleared) {
    const uint32_t stack = l->stack_low & ~(CORE1_REGION_STEP - 1);
    return cleared < stack ? (core1_span_t){ cleared, stack } : (core1_span_t){ 0 };
}

uint32_t native_first_clear(const load_t *l) {
    const uint32_t stack = l->stack_low & ~(CORE1_REGION_STEP - 1), heap = (l->heap + CORE1_REGION_STEP - 1) & ~(CORE1_REGION_STEP - 1);
    return heap < stack && stack - heap > NATIVE_CLEAR_MORE ? heap + NATIVE_CLEAR_MORE : l->mem.data.end;
}

// --- what it uses of its memory ---

bool native_use_copy(const box_mem_t *mem, uint32_t at, volatile sos_use_t *to) {
    if (!at || at % 4 || !box_may(mem, at, SOS_USE_BYTES, true))
        return false;
    const volatile sos_use_t *from = (const volatile sos_use_t *)(uintptr_t)at;
    to->now = from->now;
    to->most = from->most;
    to->to = from->to;
    return true;
}

uint32_t native_stack_used(const load_t *l, uint32_t sp) {
    if (l->stack_top - l->stack_low > NATIVE_STACK_LOOK)
        return sp ? l->stack_top - sp : 0;
    const volatile uint32_t *p = (const volatile uint32_t *)(uintptr_t)((l->stack_low + 3) & ~3u);
    const volatile uint32_t *top = (const volatile uint32_t *)(uintptr_t)(l->stack_top & ~3u);
    while (p < top && !*p)
        p++;
    return l->stack_top - (uint32_t)(uintptr_t)p;
}

static uint32_t least(uint32_t a, uint32_t b) {
    return a < b ? a : b;
}

uint32_t native_arena(const load_t *l) {
    return l->mem.data.end - (l->apart ? l->mem.data.start : l->mem.code.start);
}

uint32_t native_needed(const load_t *l, uint32_t wish) {
    if (wish <= l->stack_low)
        return 0;
    uint64_t n = (uint64_t)native_arena(l) + (wish - l->stack_low);
    return n <= MEMLIMIT_LUA_MAX ? (uint32_t)n : NATIVE_TOO_MUCH;
}

native_used_t native_used(const load_t *l, uint32_t code, const sos_use_t *use, uint32_t stack) {
    const uint32_t room = l->stack_low - l->heap, stacks = l->stack_top - l->stack_low;
    const uint32_t own = l->apart ? l->mem.data.end - l->mem.data.start + code : l->mem.data.end - l->mem.code.start;
    native_used_t u = { .given = own, .known = use->to != 0 };
    if (!u.known)
        return u;
    // Cut before anything is added. The three may be of different moments, and are what a program says.
    u.heap = use->to > l->heap ? least(use->to - l->heap, room) : 0;
    u.blocks = least(use->most, u.heap);
    u.stack = least(stack, stacks);
    const uint32_t rest = own - room - stacks + u.stack;    // code, variables, arguments
    u.now = rest + (u.blocks ? least(use->now, u.blocks) : u.heap);    // with a malloc() of its own only sbrk() is known
    u.most = rest + u.heap;
    return u;
}
