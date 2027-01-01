// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Python as core 0 sees it. See py_lang.h.

#include "python/py_lang.h"

#include "core/heaptag.h"
#include "python/py_complete.h"
#include "python/py_run.h"
#include "script/script_bridge.h"
#include "script/script_host.h"
#include "script/script_mem.h"

// The arena is the interpreter's heap, whole. The block, always SRAM, is what the script shares with
// core 0: the requests' payload, then the output ring.
static core1_mem_want_t want(uint32_t limit, bool psram) {
    return script_mem_want((core1_mem_want_t){
        .tag = HEAP_PYTHON,
        .block = SCRIPT_REQ_DATA + SCRIPT_OUT_SIZE,
        .arena = limit,
        .pool = psram ? HEAP_POOL_PSRAM : HEAP_POOL_SRAM,
    });
}

static const char *admit(uint32_t limit, bool psram) {
    core1_mem_want_t w = want(limit, psram);
    return script_mem_admit(&w, 0, limit, MEMLIMIT_LUA_MIN);
}

static uint8_t *req_data(const core1_mem_t *mem) {
    return mem->block;
}

static char *out_buf(const core1_mem_t *mem) {
    return (char *)mem->block + SCRIPT_REQ_DATA;
}

const script_lang_t py_lang = {
    .name = "python",
    .title = "Python",
    .code_opt = "-e",
    .kind = &py_kind,
    .limit = MEMLIMIT_LUA,                      // a script's limit, whatever its language
    .limit_psram = MEMLIMIT_LUA_PSRAM,
    .want = want,
    .admit = admit,
    .req_data = req_data,
    .out_buf = out_buf,
    .release = PY_RELEASE,
    .name_chars = PY_COMPLETE_CHARS,
    .more = "... ",
};

void python_command(shell_t *sh, int argc, char **argv) {
    script_host_command(sh, argc, argv, &py_lang);
}
