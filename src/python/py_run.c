// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The runner's core: see py_run.h.

#include "python/py_run.h"
#include "python/py_files.h"
#include "core/core1_statics.h"

#include <string.h>

#include "py/builtin.h"
#include "py/compile.h"
#include "py/gc.h"
#include "py/mphal.h"
#include "py/objlist.h"
#include "py/reader.h"
#include "py/runtime.h"
#include "py/stackctrl.h"
#include "shared/runtime/gchelper.h"

// §6's list, checked after upstream's own defaults are in. A name upstream no longer defines would
// count as off, so each must be defined.
#if !defined(MICROPY_PY_UCTYPES) || !defined(MICROPY_PY_STRUCT_UNSAFE_TYPECODES) || \
    !defined(MICROPY_PY_IO_IOBASE) || !defined(MICROPY_PY_BUILTINS_MEMORYVIEW) || \
    !defined(MICROPY_PY_MICROPYTHON_RINGIO) || !defined(MICROPY_PY_MACHINE) || \
    !defined(MICROPY_EMIT_NATIVE) || !defined(MICROPY_EMIT_INLINE_ASM) || \
    !defined(MICROPY_ENABLE_NATIVE_CODE) || !defined(MICROPY_PERSISTENT_CODE_LOAD) || \
    !defined(MICROPY_PERSISTENT_CODE_SAVE) || !defined(MICROPY_MODULE_FROZEN_MPY) || \
    !defined(MICROPY_PY_MARSHAL) || !defined(MICROPY_PY_FUNCTION_ATTRS_CODE) || \
    !defined(MICROPY_PY_BUILTINS_CODE) || !defined(MICROPY_PY_BUILTINS_COMPILE) || \
    !defined(MICROPY_VFS) || \
    !defined(MICROPY_READER_VFS) || !defined(MICROPY_PY_BUILTINS_EXECFILE) || \
    !defined(MICROPY_ENABLE_SCHEDULER) || !defined(MICROPY_PY_THREAD) || \
    !defined(MICROPY_PY_SYS_SETTRACE)
#error "upstream has renamed or dropped an option that must be off (micropython.md §6)"
#endif
#if MICROPY_PY_UCTYPES || MICROPY_PY_STRUCT_UNSAFE_TYPECODES || MICROPY_PY_IO_IOBASE || \
    MICROPY_PY_BUILTINS_MEMORYVIEW || MICROPY_PY_MICROPYTHON_RINGIO || MICROPY_PY_MACHINE
#error "a MicroPython feature that hands a script raw memory is on (micropython.md §6)"
#endif
#if MICROPY_EMIT_NATIVE || MICROPY_EMIT_INLINE_ASM || MICROPY_ENABLE_NATIVE_CODE || \
    MICROPY_PERSISTENT_CODE_LOAD || MICROPY_PERSISTENT_CODE_SAVE || MICROPY_MODULE_FROZEN_MPY || \
    MICROPY_PY_MARSHAL || MICROPY_PY_FUNCTION_ATTRS_CODE || MICROPY_PY_BUILTINS_CODE || \
    MICROPY_PY_BUILTINS_COMPILE
#error "a MicroPython feature that runs code SOS didn't compile is on (micropython.md §6)"
#endif
#if MICROPY_VFS || MICROPY_READER_VFS || MICROPY_PY_BUILTINS_EXECFILE
#error "a MicroPython feature that opens files past SOS's own checks is on (micropython.md §7)"
#endif
#if MICROPY_ENABLE_SCHEDULER || MICROPY_PY_THREAD || MICROPY_PY_SYS_SETTRACE
#error "the scheduler, threads or tracing is on (micropython.md §5, §6)"
#endif

MICROPY_PORT_STATIC static const py_ops_t *run_ops;     // the running script's; NULL while none runs
MICROPY_PORT_STATIC static bool run_interrupted;        // KeyboardInterrupt has been raised
MICROPY_PORT_STATIC static bool run_reporting;              // printing an error nothing caught

void py_hook(void) {
    if (!run_ops) {
        return;
    }
    py_stop_t stop = run_ops->poll(run_ops->ctx);
    if (stop == PY_ABORT) {
        mp_sched_vm_abort();
    } else if (stop == PY_INTERRUPT && !run_interrupted) {
        run_interrupted = true;
        mp_sched_keyboard_interrupt();
    }
}

// With every check of the stack. A script with no loop never comes to MICROPY_VM_HOOK_LOOP, and what
// calls itself can run for hours: functions, printing or comparing nested lists, a regular expression.
// And each item a built-in takes from an iterator: sum(range(1 << 60)) is one call.
void py_enter_hook(void) {
    py_hook();
    if (MP_STATE_VM(vm_abort) || MP_STATE_THREAD(mp_pending_exception) != MP_OBJ_NULL) {
        mp_handle_pending(MP_HANDLE_PENDING_CALLBACKS_AND_EXCEPTIONS);
    }
}

mp_uint_t mp_hal_stdout_tx_strn(const char *s, size_t len) {
    if (run_ops) {
        run_ops->write(run_ops->ctx, s, len, run_reporting ? PY_REPORT : PY_OUT);
    }
    return len;
}

void py_write_err(const char *s, size_t len) {
    if (run_ops) {
        run_ops->write(run_ops->ctx, s, len, run_reporting ? PY_REPORT : PY_ERR);
    }
}

void mp_hal_stdout_tx_strn_cooked(const char *s, size_t len) {
    mp_hal_stdout_tx_strn(s, len);      // the shell makes its own line ends
}

unsigned long py_seed(void) {
    return run_ops ? run_ops->seed(run_ops->ctx) : 0;
}

void gc_collect(void) {
    gc_collect_start();
    gc_helper_collect_regs_and_stack();
    gc_collect_end();
    py_files_collected();
}

// Only if an exception is raised outside py_run(), which would be a bug here: on core 1 a fault
// that ends the script, in a test a crash.
void nlr_jump_fail(void *val) {
    (void)val;
    __builtin_trap();
}

static py_result_t uncaught(mp_obj_t exc) {
    const mp_obj_type_t *type = mp_obj_get_type(exc);
    if (mp_obj_is_subclass_fast(type, &mp_type_SystemExit)) {
        mp_obj_t code = mp_obj_exception_get_value(exc);
        if (code == mp_const_none || code == mp_const_false || (mp_obj_is_int(code) && !mp_obj_is_true(code))) {
            return PY_DONE;
        }
        run_reporting = true;                       // sys.exit("why"), as Python has it; a number is said too
        if (mp_obj_is_int(code)) {
            mp_print_str(&mp_plat_print, "exit status ");
        }
        mp_obj_print(code, PRINT_STR);
        mp_print_str(&mp_plat_print, "\n");
        return PY_FAILED;
    }
    bool stopped = mp_obj_is_subclass_fast(type, &mp_type_KeyboardInterrupt);
    run_reporting = true;
    mp_obj_print_exception(&mp_plat_print, exc);
    return stopped ? PY_STOPPED : PY_FAILED;
}

// The nlr buffers live in frames of their own: what nlr_jump() returns to must still be there, and
// a local changed after nlr_push() can't be relied on.
static MP_NOINLINE py_result_t report(mp_obj_t exc) {
    nlr_buf_t nlr;
    if (nlr_push(&nlr) == 0) {          // an exception's __repr__ is the script's: it can raise too
        nlr_set_abort(&nlr);
        py_result_t r = uncaught(exc);
        nlr_set_abort(NULL);
        nlr_pop();
        return r;
    }
    nlr_set_abort(NULL);
    return !nlr.ret_val || mp_obj_is_subclass_fast(mp_obj_get_type(MP_OBJ_FROM_PTR(nlr.ret_val)),
                                                   &mp_type_KeyboardInterrupt) ? PY_STOPPED : PY_FAILED;
}

// The script's file or a module's, a piece at a time: the compiler never holds the whole text. A file is
// read to its end before anything else is opened: the parser needs all of it before the first statement runs.
typedef struct {
    const char *path;                           // NULL: the script's own
    uint32_t offset;
    const unsigned char *at, *end;
    bool over;
} py_file_t;

static MP_NORETURN void os_error(const char *path, const char *why) {
    if (path) {
        mp_raise_msg_varg(&mp_type_OSError, MP_ERROR_TEXT("%s: %s"), path, why);
    }
    mp_raise_msg_varg(&mp_type_OSError, MP_ERROR_TEXT("%s"), why);
}

static mp_uint_t file_byte(void *data) {
    py_file_t *f = data;
    if (f->over) {
        return MP_READER_EOF;
    }
    if (f->at == f->end) {
        py_enter_hook();                // a long file: a stop gets through
        size_t len;
        const char *why = run_ops->read(run_ops->ctx, f->path, f->offset, &f->at, &len);
        if (why) {
            os_error(f->path, why);
        }
        f->end = f->at + len;
        f->offset += (uint32_t)len;
        if (!len) {
            f->over = true;
            return MP_READER_EOF;
        }
    }
    return *f->at++;
}

static void file_close(void *data) {
    (void)data;
}

static mp_lexer_t *file_lexer(qstr name, const char *path) {
    py_file_t *f = m_new_obj(py_file_t);
    *f = (py_file_t){.path = path};
    return mp_lexer_new(name, (mp_reader_t){f, file_byte, file_close});
}

// What `import` asks of its port. A name stays in memory as long as the interpreter does.
mp_lexer_t *mp_lexer_new_from_file(qstr filename) {
    return file_lexer(filename, qstr_str(filename));
}

mp_import_stat_t mp_import_stat(const char *path) {
    py_enter_hook();                    // a long sys.path: a stop gets through
    py_kind_t kind;
    const char *why = run_ops->stat(run_ops->ctx, path, &kind);
    if (why) {
        os_error(path, why);
    }
    return kind == PY_IS_FILE ? MP_IMPORT_STAT_FILE : kind == PY_IS_DIR ? MP_IMPORT_STAT_DIR
                                                                        : MP_IMPORT_STAT_NO_EXIST;
}

static mp_lexer_t *lexer(const py_script_t *s) {
    qstr name = qstr_from_str(s->name);
    if (s->code) {
        return mp_lexer_new_from_str_len(name, s->code, s->code_len, 0);
    }
    return file_lexer(name, NULL);
}

// Where `import` looks, in this order: the script's directory, the user's lib, everybody's. For code the
// working directory, and last, as Lua has it: others may write there, and must not shadow a library's module.
static void set_path(const py_script_t *s) {
    mp_sys_path = mp_obj_new_list(0, NULL);
    const char *slash = s->code ? NULL : strrchr(s->name, '/');
    if (!s->code) {
        size_t n = !slash ? 0 : slash == s->name ? 1 : (size_t)(slash - s->name);
        mp_obj_list_append(mp_sys_path, mp_obj_new_str(s->name, n));
    }
    for (size_t i = 0; i < sizeof(s->lib) / sizeof(s->lib[0]); i++) {
        if (s->lib[i]) {
            mp_obj_list_append(mp_sys_path, mp_obj_new_str_from_cstr(s->lib[i]));
        }
    }
    if (s->code) {
        mp_obj_list_append(mp_sys_path, MP_OBJ_NEW_QSTR(MP_QSTR_));
    }
}

static void set_argv(const py_script_t *s) {
    mp_obj_list_append(mp_sys_argv, mp_obj_new_str_from_cstr(s->name));
    for (size_t at = 0; at < s->args_len; at += strlen(s->args + at) + 1) {
        mp_obj_list_append(mp_sys_argv, mp_obj_new_str_from_cstr(s->args + at));
    }
}

//
// Neither may be inlined into py_run(): the collector looks at the stack from py_run()'s frame
// address down, and on ARM that is below py_run()'s own locals. Here it would miss the parse tree
// and free it under the compiler.
static MP_NOINLINE py_result_t run(const py_script_t *script) {
    nlr_buf_t nlr;
    if (nlr_push(&nlr) == 0) {
        nlr_set_abort(&nlr);
        set_argv(script);
        set_path(script);
        mp_lexer_t *lex = lexer(script);
        qstr source = lex->source_name;
        mp_parse_tree_t tree = mp_parse(lex, MP_PARSE_FILE_INPUT);
        mp_call_function_0(mp_compile(&tree, source, false));
        nlr_set_abort(NULL);
        nlr_pop();
        return PY_DONE;
    }
    nlr_set_abort(NULL);
    return nlr.ret_val ? report(MP_OBJ_FROM_PTR(nlr.ret_val)) : PY_STOPPED;
}

// However the script ended, what its files still hold is written.
static MP_NOINLINE py_result_t end_files(py_result_t r) {
    nlr_buf_t nlr;
    if (nlr_push(&nlr) == 0) {
        nlr_set_abort(&nlr);
        py_files_end();
        nlr_set_abort(NULL);
        nlr_pop();
        return r;
    }
    nlr_set_abort(NULL);
    py_result_t e = nlr.ret_val ? report(MP_OBJ_FROM_PTR(nlr.ret_val)) : PY_STOPPED;
    return r == PY_DONE ? e : r;
}

// The collector takes any word on the C stack for a use, also one that a call left in what is now a hole of a
// later frame. So the stack that calls on files have used is cleared when they are back in the interpreter's
// loop, and a file the script lost hold of is found (py_files.c). (ASan would keep the array somewhere else.)
CORE1_STATIC_PYTHON uintptr_t py_stack_used;    // how far down; 0: no file was used yet

MP_NOINLINE void py_stack_mark(void) {
    uintptr_t here = (uintptr_t)__builtin_frame_address(0);
    if (!py_stack_used || here < py_stack_used) {
        py_stack_used = here;
    }
}

static MP_NOINLINE __attribute__((no_sanitize_address)) void clean_to(uintptr_t low) {
    volatile uint32_t old[32];
    for (size_t i = 0; i < MP_ARRAY_SIZE(old); i++) {
        old[i] = 0;
    }
    if ((uintptr_t)old > low) {
        clean_to(low);
        old[0] = 0;                         // no tail call: each has its own piece
    }
}

MP_NOINLINE void py_stack_clean(void) {
    uintptr_t here = (uintptr_t)__builtin_frame_address(0);
    if (py_stack_used < here) {
        clean_to(py_stack_used);
        py_stack_used = here;               // the frames above are cleared by the loops further up
    }
}

// The loops an exception passed cleared nothing: 2 KB here, of the 8 KB kept below a script's limit.
MP_NOINLINE void py_stack_raised(void) {
    uintptr_t low = (uintptr_t)__builtin_frame_address(0) - 2048;
    if (low < py_stack_used) {
        py_stack_used = low;
    }
    py_stack_clean();
}

py_result_t py_run(const py_script_t *script, void *heap, size_t heap_len, size_t stack_limit,
                   const py_ops_t *ops, size_t *used) {
    if (used) {
        *used = 0;
    }
    if (heap_len < PY_HEAP_MIN) {
        return PY_NO_HEAP;
    }
    memset(&mp_state_ctx, 0, sizeof(mp_state_ctx));     // whatever the last script left
    run_interrupted = false;
    run_reporting = false;
    mp_stack_set_top(__builtin_frame_address(0));
    mp_stack_set_limit(stack_limit);
    py_stack_used = 0;
    gc_init(heap, (char *)heap + heap_len);
    mp_init();
    run_ops = ops;
    py_files_begin();
    py_result_t r = end_files(run(script));
    run_ops = NULL;
    if (used) {
        gc_info_t info;
        gc_info(&info);
        *used = info.used;
    }
    mp_deinit();
    return r;
}
