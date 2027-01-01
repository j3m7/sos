// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// No files and an empty `os` module, for what links the interpreter without src/python/py_files.c.

#include "py/builtin.h"
#include "py/objmodule.h"
#include "py/runtime.h"

#include "py_files.h"

static const mp_rom_map_elem_t none_table[] = {{MP_ROM_QSTR(MP_QSTR___name__), MP_ROM_QSTR(MP_QSTR_os)}};
static MP_DEFINE_CONST_DICT(none, none_table);
const mp_obj_module_t mp_module_os = {.base = {&mp_type_module}, .globals = (mp_obj_dict_t *)&none};

static mp_obj_t py_open(size_t n, const mp_obj_t *args, mp_map_t *kw) {
    (void)n;
    (void)args;
    (void)kw;
    mp_raise_msg(&mp_type_OSError, MP_ERROR_TEXT("open: no files in this build"));
}
MP_DEFINE_CONST_FUN_OBJ_KW(mp_builtin_open_obj, 1, py_open);

void py_files_begin(void) {}
void py_files_collected(void) {}
void py_files_end(void) {}
void py_files_line(void) {}
