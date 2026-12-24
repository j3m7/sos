// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A native program's calls, looked at before anything is done: see run.h.

#include "native/run.h"

#include <string.h>

static native_look_t answer(int32_t value) {
    return (native_look_t){ .what = NATIVE_ANSWER, .value = value };
}

native_look_t native_look(const box_mem_t *mem, uint32_t number, const uint32_t a[4]) {
    switch (number) {
    case SOS_CALL_EXIT:
        return (native_look_t){ .what = NATIVE_EXIT, .value = (int32_t)(a[0] & 0xff) };
    case SOS_CALL_WRITE:
        if (a[0] != 1 && a[0] != 2)
            return answer(-SOS_EBADF);
        if (!box_may(mem, a[1], a[2], false))
            return answer(-SOS_EFAULT);
        if (!a[2])
            return answer(0);
        return (native_look_t){ .what = NATIVE_PRINT, .at = a[1],
                                .len = a[2] < SOS_IO_MAX ? a[2] : SOS_IO_MAX };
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
