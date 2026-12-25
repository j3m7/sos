// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// An empty `sos` module, for what links the interpreter without src/python/py_sos.c.

#include "py/obj.h"
#include "py/objmodule.h"

static const mp_rom_map_elem_t none_table[] = {{MP_ROM_QSTR(MP_QSTR___name__), MP_ROM_QSTR(MP_QSTR_sos)}};
static MP_DEFINE_CONST_DICT(none, none_table);
const mp_obj_module_t mp_module_sos = {.base = {&mp_type_module}, .globals = (mp_obj_dict_t *)&none};
