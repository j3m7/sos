// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Output alone, and an empty `time` module, for what links the interpreter without src/python/py_io.c.

#include "py/builtin.h"
#include "py/mphal.h"
#include "py/objmodule.h"
#include "py/runtime.h"
#include "py/stream.h"

static mp_uint_t out_write(mp_obj_t self, const void *from, mp_uint_t size, int *errcode) {
    (void)self;
    (void)errcode;
    mp_hal_stdout_tx_strn(from, size);
    return size;
}

static const mp_stream_p_t out_stream = {NULL, out_write, NULL, .is_text = 1};
static MP_DEFINE_CONST_OBJ_TYPE(out_type, MP_QSTR_TextIOWrapper, MP_TYPE_FLAG_NONE, protocol, &out_stream);
const mp_obj_base_t mp_sys_stdin_obj = {&mp_type_object};
const mp_obj_base_t mp_sys_stdout_obj = {&out_type};
const mp_obj_base_t mp_sys_stderr_obj = {&out_type};

static mp_obj_t py_input(size_t n, const mp_obj_t *args) {
    (void)n;
    (void)args;
    mp_raise_type(&mp_type_EOFError);
}
MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(py_input_obj, 0, 1, py_input);

static const mp_rom_map_elem_t none_table[] = {{MP_ROM_QSTR(MP_QSTR___name__), MP_ROM_QSTR(MP_QSTR_time)}};
static MP_DEFINE_CONST_DICT(none, none_table);
const mp_obj_module_t mp_module_time = {.base = {&mp_type_module}, .globals = (mp_obj_dict_t *)&none};
