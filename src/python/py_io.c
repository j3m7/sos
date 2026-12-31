// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// input(), sys.stdin, sys.stdout and sys.stderr, and the `time` module (docs/design/micropython.md §7).

#include <string.h>

#include "py/builtin.h"
#include "py/mphal.h"
#include "py/objstr.h"
#include "py/runtime.h"
#include "py/stream.h"

#include "py_files.h"
#include "py_run.h"

#ifndef NO_QSTR                         // upstream's scan for names knows none of SOS's headers
#include "pico/stdlib.h"

#include "script/script_bridge.h"
#include "script/script_core1.h"
#include "time/timeconv.h"
#include "time/tzrule.h"
#endif

static MP_NORETURN void fail(const mp_obj_type_t *type) {
    py_enter_hook();                    // a stop comes first
    const char *why = script_error();
    nlr_raise(mp_obj_new_exception_arg1(type, mp_obj_new_str(why, strlen(why))));
}

// --- the standard streams ---------------------------------------------------------------------

// What is piped in, read ahead: made at the first read.
typedef struct _py_piped_t {
    uint16_t at, len;
    bool over;
    byte buf[1024];
} py_piped_t;

MP_REGISTER_ROOT_POINTER(struct _py_piped_t *py_piped);

// False: at the end, for good.
static bool piped(py_piped_t **out) {
    py_piped_t *p = MP_STATE_VM(py_piped);
    if (!p) {
        p = m_new_obj(py_piped_t);
        p->at = p->len = 0;
        p->over = false;
        MP_STATE_VM(py_piped) = p;
    }
    *out = p;
    if (p->at == p->len && !p->over) {
        const uint8_t *data;
        uint32_t len;
        if (script_stdin(sizeof(p->buf), &data, &len) != SCRIPT_OK) {
            fail(&mp_type_OSError);
        }
        memcpy(p->buf, data, len);
        p->at = 0;
        p->len = (uint16_t)len;
        p->over = !len;
    }
    return p->at != p->len;
}

static mp_uint_t stdin_read(mp_obj_t self, void *to, mp_uint_t size, int *errcode) {
    (void)self;
    (void)errcode;
    py_piped_t *p;
    py_enter_hook();
    if (!size || !piped(&p)) {
        return 0;
    }
    size_t n = (size_t)(p->len - p->at) < size ? (size_t)(p->len - p->at) : size;
    memcpy(to, p->buf + p->at, n);
    p->at = (uint16_t)(p->at + n);
    return n;
}

extern const mp_obj_base_t mp_sys_stderr_obj;

static mp_uint_t stdout_write(mp_obj_t self, const void *from, mp_uint_t size, int *errcode) {
    (void)errcode;
    if (MP_OBJ_TO_PTR(self) == &mp_sys_stderr_obj) {
        py_write_err(from, size);
    } else {
        mp_hal_stdout_tx_strn(from, size);
    }
    return size;
}

static mp_uint_t std_ioctl(mp_obj_t self, mp_uint_t request, uintptr_t arg, int *errcode) {
    (void)self;
    (void)arg;
    if (request == MP_STREAM_FLUSH || request == MP_STREAM_CLOSE) {
        return 0;
    }
    *errcode = MP_EINVAL;
    return MP_STREAM_ERROR;
}

static const mp_rom_map_elem_t stdin_table[] = {
    {MP_ROM_QSTR(MP_QSTR_read), MP_ROM_PTR(&mp_stream_read_obj)},
    {MP_ROM_QSTR(MP_QSTR_readline), MP_ROM_PTR(&mp_stream_unbuffered_readline_obj)},
    {MP_ROM_QSTR(MP_QSTR_readlines), MP_ROM_PTR(&mp_stream_unbuffered_readlines_obj)},
};
static MP_DEFINE_CONST_DICT(stdin_dict, stdin_table);
static const mp_rom_map_elem_t stdout_table[] = {
    {MP_ROM_QSTR(MP_QSTR_write), MP_ROM_PTR(&mp_stream_write_obj)},
    {MP_ROM_QSTR(MP_QSTR_flush), MP_ROM_PTR(&mp_stream_flush_obj)},
};
static MP_DEFINE_CONST_DICT(stdout_dict, stdout_table);

static const mp_stream_p_t stdin_stream = {stdin_read, NULL, std_ioctl, .is_text = 1};
static const mp_stream_p_t stdout_stream = {NULL, stdout_write, std_ioctl, .is_text = 1};
static MP_DEFINE_CONST_OBJ_TYPE(stdin_type, MP_QSTR_TextIOWrapper, MP_TYPE_FLAG_ITER_IS_STREAM, protocol,
                                &stdin_stream, locals_dict, &stdin_dict);
static MP_DEFINE_CONST_OBJ_TYPE(stdout_type, MP_QSTR_TextIOWrapper, MP_TYPE_FLAG_NONE, protocol, &stdout_stream,
                                locals_dict, &stdout_dict);
const mp_obj_base_t mp_sys_stdin_obj = {&stdin_type};
const mp_obj_base_t mp_sys_stdout_obj = {&stdout_type};
const mp_obj_base_t mp_sys_stderr_obj = {&stdout_type};     // known by its address (stdout_write())

// --- input() ----------------------------------------------------------------------------------

// A line of what is piped in.
static mp_obj_t piped_line(void) {
    vstr_t line;
    vstr_init(&line, 64);
    py_piped_t *p;
    while (piped(&p)) {
        const byte *from = p->buf + p->at, *nl = memchr(from, '\n', (size_t)(p->len - p->at));
        size_t n = nl ? (size_t)(nl - from) : (size_t)(p->len - p->at);
        vstr_add_strn(&line, (const char *)from, n);
        p->at = (uint16_t)(p->at + n + (nl != NULL));
        if (nl) {
            return mp_obj_new_str_from_vstr(&line);
        }
        py_enter_hook();
    }
    return line.len ? mp_obj_new_str_from_vstr(&line) : MP_OBJ_NULL;
}

// The person at the shell is asked. With nobody to ask, a line of what is piped in is read, and the
// question isn't printed (what comes before its last line is).
static mp_obj_t py_input(size_t n, const mp_obj_t *args) {
    vstr_t prompt;
    vstr_init(&prompt, 32);
    if (n) {
        mp_print_t print = {&prompt, (mp_print_strn_t)vstr_add_strn};
        mp_obj_print_helper(&print, args[0], PRINT_STR);
    }
    // The question has one short line: what comes before it is printed.
    size_t last = prompt.len;
    while (last && prompt.buf[last - 1] != '\n') {
        last--;
    }
    if (prompt.len - last > SCRIPT_INPUT_PROMPT_MAX) {
        last = prompt.len;
    }
    mp_hal_stdout_tx_strn(prompt.buf, last);
    py_enter_hook();
    const char *line;
    size_t len;
    if (script_ask(vstr_null_terminated_str(&prompt) + last, &line, &len) == SCRIPT_OK) {
        py_enter_hook();
        if (!line) {
            mp_raise_type(&mp_type_EOFError);
        }
        return mp_obj_new_str(line, len);
    }
    py_enter_hook();
    char why[sizeof(((script_ans_t *)0)->error)];
    strcpy(why, script_error());
    mp_obj_t l = piped_line();
    if (l == MP_OBJ_NULL) {
        nlr_raise(mp_obj_new_exception_arg1(&mp_type_EOFError, mp_obj_new_str(why, strlen(why))));
    }
    return l;
}
MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(py_input_obj, 0, 1, py_input);

// --- time -------------------------------------------------------------------------------------

#define TICKS_PERIOD (1u << 30)         // as MicroPython's boards have it

static int64_t now(void) {
    int64_t t;
    if (script_time(&t) != SCRIPT_OK) {
        fail(&mp_type_OSError);
    }
    return t;
}

static int64_t seconds(mp_obj_t o) {
    mp_float_t f = mp_obj_get_float(o);     // an int of any length has one, too
    if (!(f > -1e13 && f < 1e13)) {
        mp_raise_msg(&mp_type_OverflowError, MP_ERROR_TEXT("time out of range"));
    }
    if (!mp_obj_is_float(o)) {
        return mp_obj_get_ll(o);
    }
    int64_t t = (int64_t)f;             // rounded down, without a function of the maths library
    return f < (mp_float_t)t ? t - 1 : t;
}

// The board's zone, or NULL: UTC.
static const tzrule_t *zone(tzrule_t *r) {
    return script_job.tz_name[0] && tzrule_parse(script_job.tz_rule, r, NULL) ? r : NULL;
}

static mp_obj_t time_time(void) {
    return mp_obj_new_int_from_ll(now());
}
static MP_DEFINE_CONST_FUN_OBJ_0(time_time_obj, time_time);

// (year, month, day, hour, minute, second, weekday from Monday 0, day of the year from 1), MicroPython's.
static mp_obj_t broken_down(int64_t t) {
    int64_t days = t / 86400, rest = t % 86400;
    if (rest < 0) {
        rest += 86400;
        days--;
    }
    // Years from March, in eras of 400 years: civil_from_days(), Howard Hinnant.
    int64_t z = days + 719468, era = (z >= 0 ? z : z - 146096) / 146097;
    int32_t doe = (int32_t)(z - era * 146097);
    int32_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    int32_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100), mp = (5 * doy + 2) / 153;
    int32_t day = doy - (153 * mp + 2) / 5 + 1, month = mp < 10 ? mp + 3 : mp - 9;
    int64_t year = yoe + era * 400 + (month <= 2);
    int32_t weekday = (int32_t)(((days + 3) % 7 + 7) % 7);
    int32_t yearday = (int32_t)(days - timeconv_days_from_civil((int)year, 1, 1)) + 1;
    mp_obj_t v[] = {
        mp_obj_new_int_from_ll(year), MP_OBJ_NEW_SMALL_INT(month), MP_OBJ_NEW_SMALL_INT(day),
        MP_OBJ_NEW_SMALL_INT(rest / 3600), MP_OBJ_NEW_SMALL_INT(rest / 60 % 60),
        MP_OBJ_NEW_SMALL_INT(rest % 60),
        MP_OBJ_NEW_SMALL_INT(weekday), MP_OBJ_NEW_SMALL_INT(yearday),
    };
    return mp_obj_new_tuple(MP_ARRAY_SIZE(v), v);
}

static mp_obj_t time_gmtime(size_t n, const mp_obj_t *args) {
    return broken_down(n && args[0] != mp_const_none ? seconds(args[0]) : now());
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(time_gmtime_obj, 0, 1, time_gmtime);

static mp_obj_t time_localtime(size_t n, const mp_obj_t *args) {
    int64_t t = n && args[0] != mp_const_none ? seconds(args[0]) : now();
    tzrule_t r;
    return broken_down(zone(&r) ? t + tzrule_at(&r, t).offset : t);
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(time_localtime_obj, 0, 1, time_localtime);

// Local time in seconds. Months, days and the rest may be outside their range, as C has it.
static mp_obj_t time_mktime(mp_obj_t tuple) {
    size_t len;
    mp_obj_t *v;
    mp_obj_get_array(tuple, &len, &v);
    if (len < 6) {
        mp_raise_TypeError(MP_ERROR_TEXT("mktime needs a tuple of at least 6 numbers"));
    }
    int32_t p[6];
    for (size_t i = 0; i < 6; i++) {
        mp_int_t x = mp_obj_get_int(v[i]);
        if (x < -100000000 || x > 100000000) {
            mp_raise_msg(&mp_type_OverflowError, MP_ERROR_TEXT("time out of range"));
        }
        p[i] = (int32_t)x;
    }
    int32_t month = p[1] - 1, year = p[0] + month / 12;
    month %= 12;
    if (month < 0) {
        month += 12;
        year--;
    }
    if (year < -200000 || year > 200000) {
        mp_raise_msg(&mp_type_OverflowError, MP_ERROR_TEXT("time out of range"));
    }
    int64_t t = (timeconv_days_from_civil(year, month + 1, 1) + p[2] - 1) * 86400 + (int64_t)p[3] * 3600 +
                (int64_t)p[4] * 60 + p[5];
    tzrule_t r;
    return mp_obj_new_int_from_ll(zone(&r) ? tzrule_from_local(&r, t) : t);
}
static MP_DEFINE_CONST_FUN_OBJ_1(time_mktime_obj, time_mktime);

static mp_obj_t wait(uint64_t us) {
    script_wait_until(script_now_us() + us);
    py_enter_hook();
    return mp_const_none;
}

static uint64_t whole(mp_obj_t o, uint32_t unit) {
    mp_int_t n = mp_obj_get_int(o);
    return n > 0 ? (uint64_t)n * unit : 0;
}

static mp_obj_t time_sleep(mp_obj_t o) {
    if (!mp_obj_is_float(o)) {
        return wait(whole(o, 1000000));
    }
    mp_float_t s = mp_obj_get_float(o);
    if (!(s < 1e9)) {
        mp_raise_msg(&mp_type_OverflowError, MP_ERROR_TEXT("time out of range"));
    }
    return wait(s > 0 ? (uint64_t)(s * 1e6) : 0);
}
static MP_DEFINE_CONST_FUN_OBJ_1(time_sleep_obj, time_sleep);

static mp_obj_t time_sleep_ms(mp_obj_t o) { return wait(whole(o, 1000)); }
static MP_DEFINE_CONST_FUN_OBJ_1(time_sleep_ms_obj, time_sleep_ms);
static mp_obj_t time_sleep_us(mp_obj_t o) { return wait(whole(o, 1)); }
static MP_DEFINE_CONST_FUN_OBJ_1(time_sleep_us_obj, time_sleep_us);

static mp_obj_t ticks(uint64_t t) { return mp_obj_new_int_from_uint((mp_uint_t)(t % TICKS_PERIOD)); }
static mp_obj_t time_ticks_ms(void) { return ticks(script_now_us() / 1000); }
static MP_DEFINE_CONST_FUN_OBJ_0(time_ticks_ms_obj, time_ticks_ms);
static mp_obj_t time_ticks_us(void) { return ticks(script_now_us()); }
static MP_DEFINE_CONST_FUN_OBJ_0(time_ticks_us_obj, time_ticks_us);

static mp_obj_t time_ticks_diff(mp_obj_t end, mp_obj_t start) {
    uint32_t d = (uint32_t)mp_obj_get_int(end) - (uint32_t)mp_obj_get_int(start) + TICKS_PERIOD / 2;
    return mp_obj_new_int((mp_int_t)(d % TICKS_PERIOD) - (mp_int_t)(TICKS_PERIOD / 2));
}
static MP_DEFINE_CONST_FUN_OBJ_2(time_ticks_diff_obj, time_ticks_diff);

static mp_obj_t time_ticks_add(mp_obj_t t, mp_obj_t by) {
    return ticks((uint32_t)mp_obj_get_int(t) + (uint32_t)mp_obj_get_int(by));
}
static MP_DEFINE_CONST_FUN_OBJ_2(time_ticks_add_obj, time_ticks_add);

static const mp_rom_map_elem_t time_table[] = {
    {MP_ROM_QSTR(MP_QSTR___name__), MP_ROM_QSTR(MP_QSTR_time)},
    {MP_ROM_QSTR(MP_QSTR_gmtime), MP_ROM_PTR(&time_gmtime_obj)},
    {MP_ROM_QSTR(MP_QSTR_localtime), MP_ROM_PTR(&time_localtime_obj)},
    {MP_ROM_QSTR(MP_QSTR_mktime), MP_ROM_PTR(&time_mktime_obj)},
    {MP_ROM_QSTR(MP_QSTR_sleep), MP_ROM_PTR(&time_sleep_obj)},
    {MP_ROM_QSTR(MP_QSTR_sleep_ms), MP_ROM_PTR(&time_sleep_ms_obj)},
    {MP_ROM_QSTR(MP_QSTR_sleep_us), MP_ROM_PTR(&time_sleep_us_obj)},
    {MP_ROM_QSTR(MP_QSTR_ticks_add), MP_ROM_PTR(&time_ticks_add_obj)},
    {MP_ROM_QSTR(MP_QSTR_ticks_diff), MP_ROM_PTR(&time_ticks_diff_obj)},
    {MP_ROM_QSTR(MP_QSTR_ticks_ms), MP_ROM_PTR(&time_ticks_ms_obj)},
    {MP_ROM_QSTR(MP_QSTR_ticks_us), MP_ROM_PTR(&time_ticks_us_obj)},
    {MP_ROM_QSTR(MP_QSTR_time), MP_ROM_PTR(&time_time_obj)},
};
static MP_DEFINE_CONST_DICT(time_dict, time_table);
const mp_obj_module_t mp_module_time = {.base = {&mp_type_module}, .globals = (mp_obj_dict_t *)&time_dict};
MP_REGISTER_EXTENSIBLE_MODULE(MP_QSTR_time, mp_module_time);
