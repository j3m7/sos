// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// MicroPython's configuration in SOS (docs/design/micropython.md §4 to §6).

#ifndef SOS_PYTHON_MPCONFIGPORT_H
#define SOS_PYTHON_MPCONFIGPORT_H

#include <alloca.h>
#include <limits.h>
#include <stdint.h>

typedef long mp_off_t;

#ifndef SSIZE_MAX
#define SSIZE_MAX INT_MAX
#endif

// Upstream's few variables go where core 1 may write (core/core1_statics.h). They are zero at each start;
// an initial value would be lost, so `random` is seeded when it is imported.
#if defined(PICO_ON_DEVICE) && PICO_ON_DEVICE
#define MICROPY_PORT_STATIC __attribute__((section(".core1_statics.python")))
#else
#define MICROPY_PORT_STATIC
#endif
#define MICROPY_MODULE_BUILTIN_INIT     (1)
#define MICROPY_PY_RANDOM_SEED_INIT_FUNC (py_seed())
unsigned long py_seed(void);            // py_run.c

#define MICROPY_CONFIG_ROM_LEVEL        (30)    // upstream's "extra features"

#define MICROPY_ENABLE_COMPILER         (1)
#define MICROPY_ENABLE_GC               (1)
#define MICROPY_STACK_CHECK             (1)
#define MICROPY_FLOAT_IMPL              (MICROPY_FLOAT_IMPL_DOUBLE)
#define MICROPY_LONGINT_IMPL            (MICROPY_LONGINT_IMPL_MPZ)
#define MICROPY_ALLOC_GC_STACK_SIZE     (256)   // 1 KB of SRAM; past it the collector walks the heap again
#define MICROPY_OPT_COMPUTED_GOTO       (1)     // a faster main loop, as §10.1 was measured
#define MICROPY_GC_STACK_ENTRY_TYPE     uint32_t        // an arena may have over 65,535 blocks
#define MICROPY_PY_SYS_PLATFORM         "sos"

// Stopping (§5): an exception first, then an abort nothing can catch. No scheduler: while one of
// its callbacks runs neither is delivered.
#define MICROPY_KBD_EXCEPTION           (1)
#define MICROPY_ENABLE_VM_ABORT         (1)
#define MICROPY_ENABLE_SCHEDULER        (0)
void py_hook(void);                     // py_run.c
void py_enter_hook(void);
#define MICROPY_VM_HOOK_LOOP            py_hook();
#define MICROPY_CSTACK_CHECK_HOOK       py_enter_hook();        // SOS's: in every call, recursion and iterator
extern uintptr_t py_stack_used;
void py_stack_clean(void);
void py_stack_raised(void);
#define MICROPY_PORT_AFTER_CALL         if (py_stack_used) { py_stack_clean(); }    // SOS's: vm.c, CLEAR_POPPED
#define MICROPY_PORT_AFTER_RAISE        if (py_stack_used) { py_stack_raised(); }

// What a script must not reach (§6): raw memory, and code SOS didn't compile. py_run.c refuses to
// compile with one of these on, whatever a later version's defaults are.
#define MICROPY_PY_UCTYPES                      (0)
#define MICROPY_PY_STRUCT_UNSAFE_TYPECODES      (0)
#define MICROPY_PY_IO_IOBASE                    (0)
#define MICROPY_PY_BUILTINS_MEMORYVIEW          (0)
#define MICROPY_PY_MICROPYTHON_RINGIO           (0)
#define MICROPY_EMIT_THUMB                      (0)
#define MICROPY_EMIT_INLINE_THUMB               (0)
#define MICROPY_EMIT_X64                        (0)
#define MICROPY_PERSISTENT_CODE_LOAD            (0)
#define MICROPY_PERSISTENT_CODE_SAVE            (0)
#define MICROPY_PY_MARSHAL                      (0)
#define MICROPY_PY_FUNCTION_ATTRS_CODE          (0)
#define MICROPY_PY_BUILTINS_CODE                (0)
#define MICROPY_PY_BUILTINS_COMPILE             (0)     // makes code objects; exec() takes text
#define MICROPY_PY_MACHINE                      (0)
#define MICROPY_PY_THREAD                       (0)
#define MICROPY_PY_SYS_SETTRACE                 (0)

#define MICROPY_ENABLE_EXTERNAL_IMPORT  (1)     // py_run.c's mp_import_stat() and mp_lexer_new_from_file()

// Files, input and time are SOS's own (py_files.c, py_io.c), not upstream's.
#define MICROPY_VFS                     (0)
#define MICROPY_READER_VFS              (0)
#define MICROPY_PY_BUILTINS_EXECFILE    (0)
#define MICROPY_PY_SYS_STDFILES         (1)
#define MICROPY_PY_BUILTINS_INPUT       (0)
#define MICROPY_PORT_BUILTINS           {MP_ROM_QSTR(MP_QSTR_input), MP_ROM_PTR(&py_input_obj)},
extern const struct _mp_obj_fun_builtin_var_t py_input_obj;     // py_io.c
#define MICROPY_PY_TIME                 (0)
#define MICROPY_PY_OS                   (0)
#define MICROPY_PY_PLATFORM             (0)
#define MICROPY_PY_ASYNCIO              (0)
#define MICROPY_PY_SELECT               (0)
#define MICROPY_PY_BUILTINS_HELP        (0)

// io is StringIO and BytesIO, which json needs.
#define MICROPY_PY_IO                   (1)
#define MICROPY_PY_IO_BYTESIO           (1)
#define MICROPY_PY_BINASCII_CRC32       (0)     // would bring upstream's inflate along

#endif
