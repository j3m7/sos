// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `import sos` in a Python script: Lua's names and results (docs/lua.md) over script/script_core1.h. A table
// is a dict, a list of them a list, and what Lua returns as nil and a message is an OSError with that message
// (docs/design/micropython.md §7).
//
// Built with what uses the interpreter, not with it (cmake/micropython.cmake), which only reads its names.

#include <string.h>

#include "py/builtin.h"
#include "py/gc.h"
#include "py/objlist.h"
#include "py/objmodule.h"
#include "py/objstr.h"
#include "py/runtime.h"
#include "py/unicode.h"

#ifndef NO_QSTR                         // the names are read without SOS's headers
#include <strings.h>

#include "core/health.h"
#include "core/log.h"
#include "files/partname.h"
#include "net/http.h"
#include "script/script_bridge.h"
#include "script/script_codec.h"
#include "script/script_core1.h"
#include "script/script_hash.h"
#include "script/script_health.h"
#include "script/script_http_ask.h"
#include "script/script_info.h"
#endif

#define HTTP_BODY_DEFAULT (32 * 1024)   // max_body when it isn't given, as Lua's

// --- values and errors ---------------------------------------------------------------------------------

// A text from core 0. A str must be UTF-8, and a log line, a network's name or a header needn't be: then
// every byte outside ASCII is a '?'.
static mp_obj_t text(const char *s, size_t len) {
    if (unicode_encoding_check(MP_ENCODING_UTF8, (const byte *)s, len)) {
        return mp_obj_new_str(s, len);
    }
    vstr_t v;
    vstr_init_len(&v, len);
    for (size_t i = 0; i < len; i++) {
        v.buf[i] = (unsigned char)s[i] < 0x80 ? s[i] : '?';
    }
    return mp_obj_new_str_from_vstr(&v);
}

static MP_NORETURN void fail(const char *why) {
    nlr_raise(mp_obj_new_exception_arg1(&mp_type_OSError, text(why, strlen(why))));
}

// After each request: a stop asked meanwhile comes first, then why it failed.
static void check(script_result_t r) {
    py_enter_hook();
    if (r != SCRIPT_OK) {
        fail(r == SCRIPT_STOPPED ? "interrupted" : script_error());
    }
}

// A str or bytes as C has it: good as long as the object is.
static const char *cstr(mp_obj_t o, const char *name) {
    size_t len;
    const char *s = mp_obj_str_get_data(o, &len);
    if (memchr(s, 0, len)) {
        mp_raise_msg_varg(&mp_type_ValueError, MP_ERROR_TEXT("'%s' contains a NUL byte"), name);
    }
    return s;
}

static mp_int_t integer(mp_obj_t o, const char *name, mp_int_t def, mp_int_t min, mp_int_t max) {
    if (o == mp_const_none) {
        return def;
    }
    mp_int_t v = mp_obj_get_int(o);
    if (v < min || v > max) {
        mp_raise_msg_varg(&mp_type_ValueError, MP_ERROR_TEXT("'%s' must be an integer from %d to %d"), name,
                          (int)min, (int)max);
    }
    return v;
}

static unsigned option(const char *s, const char *const *names) {
    for (unsigned i = 0; names[i]; i++) {
        if (!strcmp(s, names[i])) {
            return i;
        }
    }
    mp_raise_msg_varg(&mp_type_ValueError, MP_ERROR_TEXT("invalid option '%s'"), s);
}

static void put(mp_obj_t dict, qstr name, mp_obj_t value) {
    mp_obj_dict_store(dict, MP_OBJ_NEW_QSTR(name), value);
}

// --- tables (script_info.h's records) ------------------------------------------------------------------

typedef struct {
    const uint8_t *p, *end;
} reader_t;

static void take(reader_t *r, void *out, size_t n) {
    if (n > (size_t)(r->end - r->p)) {
        mp_raise_msg(&mp_type_RuntimeError, MP_ERROR_TEXT("malformed answer from core 0"));
    }
    if (out) {
        memcpy(out, r->p, n);
    }
    r->p += n;
}

// Lua has one kind of table. Here entries without a name make a list; an empty table is one if it always is.
static bool list_name(const uint8_t *name, size_t len) {
    static const char *const lists[] = {"checks", "entries", "messages", "sessions"};
    for (size_t i = 0; i < MP_ARRAY_SIZE(lists); i++) {
        if (len == strlen(lists[i]) && !memcmp(name, lists[i], len)) {
            return true;
        }
    }
    return false;
}

// The records up to the table's '}', or to the end for the outermost (depth 0).
static mp_obj_t table(reader_t *r, unsigned depth, bool list_if_empty) {
    if (depth > SCRIPT_INFO_DEPTH) {
        r->p = r->end;
        take(r, NULL, 1);               // malformed
    }
    mp_obj_t to = MP_OBJ_NULL;
    bool list = false;
    for (;;) {
        if (!depth && r->p == r->end) {
            break;
        }
        uint8_t type, n;
        take(r, &type, 1);
        if (type == '}' && depth) {
            break;
        }
        take(r, &n, 1);
        const uint8_t *name = r->p;
        take(r, NULL, n);
        if (to == MP_OBJ_NULL) {
            list = !n;
            to = list ? mp_obj_new_list(0, NULL) : mp_obj_new_dict(0);
        }
        mp_obj_t v = MP_OBJ_NULL;
        if (type == 'i') {
            int64_t i;
            take(r, &i, sizeof(i));
            v = mp_obj_new_int_from_ll(i);
        } else if (type == 'n') {
            double d;
            take(r, &d, sizeof(d));
            v = mp_obj_new_float(d);
        } else if (type == 'b') {
            uint8_t b;
            take(r, &b, 1);
            v = mp_obj_new_bool(b);
        } else if (type == 's') {
            uint16_t len;
            take(r, &len, sizeof(len));
            const char *s = (const char *)r->p;
            take(r, NULL, len);
            v = text(s, len);
        } else if (type == '{') {
            v = table(r, depth + 1, list_name(name, n));
        }
        if (v == MP_OBJ_NULL || list != !n) {
            r->p = r->end;
            take(r, NULL, 1);           // malformed
        }
        if (list) {
            mp_obj_list_append(to, v);
        } else {
            mp_obj_dict_store(to, text((const char *)name, n), v);
        }
    }
    return to != MP_OBJ_NULL ? to : list_if_empty ? mp_obj_new_list(0, NULL) : mp_obj_new_dict(0);
}

static mp_obj_t info(script_health_table_t which, uint32_t arg) {
    const uint8_t *data;
    uint32_t len;
    check(script_table(which, arg, &data, &len));
    return table(&(reader_t){data, data + len}, 0, which == LH_WHO);
}

#define TABLE(name, which) \
    static mp_obj_t sos_##name(void) { return info(which, 0); } \
    static MP_DEFINE_CONST_FUN_OBJ_0(sos_##name##_obj, sos_##name)
TABLE(sensors, LH_SENSORS);
TABLE(version, LH_VERSION);
TABLE(reset_reason, LH_RESET);
TABLE(glitch, LH_GLITCH);
TABLE(clock, LH_CLOCK);
TABLE(who, LH_WHO);
TABLE(wifi_status, LH_WIFI);
TABLE(ssh_status, LH_SSH);
TABLE(tls_roots, LH_TLS);
TABLE(sd_info, LH_SD);

// Core 0's figures, and the script's own heap, which core 1 keeps.
static mp_obj_t sos_mem(void) {
    mp_obj_t t = info(LH_MEM, 0);
    gc_info_t g;
    gc_info(&g);
    mp_obj_t own = mp_obj_new_dict(2);
    put(own, MP_QSTR_used, mp_obj_new_int_from_uint(g.used));
    put(own, MP_QSTR_limit, mp_obj_new_int_from_uint(g.total));
    put(t, MP_QSTR_script, own);
    return t;
}
static MP_DEFINE_CONST_FUN_OBJ_0(sos_mem_obj, sos_mem);

// The field `name` of a page, taken out of it.
static mp_obj_t field(mp_obj_t page, qstr name) {
    mp_map_elem_t *e = mp_obj_is_type(page, &mp_type_dict)
        ? mp_map_lookup(mp_obj_dict_get_map(page), MP_OBJ_NEW_QSTR(name), MP_MAP_LOOKUP_REMOVE_IF_FOUND) : NULL;
    if (!e) {
        mp_raise_msg(&mp_type_RuntimeError, MP_ERROR_TEXT("malformed answer from core 0"));
    }
    return e->value;
}

static void extend(mp_obj_t list, mp_obj_t more) {
    size_t n;
    mp_obj_t *items;
    mp_obj_get_array(more, &n, &items);
    for (size_t i = 0; i < n; i++) {
        mp_obj_list_append(list, items[i]);
    }
}

// The checks come in pages (script_health_table.h). HEALTH_MAX of them are enough: a page has a check.
static mp_obj_t sos_health(void) {
    mp_obj_t result = info(LH_HEALTH, 0), checks = mp_obj_new_list(0, NULL), page = result;
    for (int i = 0;; i++) {
        extend(checks, field(page, MP_QSTR_checks));
        bool more = mp_obj_is_true(field(page, MP_QSTR_more));
        mp_int_t next = mp_obj_get_int(field(page, MP_QSTR_next));
        if (!more || next <= 0 || next > HEALTH_MAX || i == HEALTH_MAX) {
            break;
        }
        page = info(LH_HEALTH, (uint32_t)next);
    }
    put(result, MP_QSTR_checks, checks);
    return result;
}
static MP_DEFINE_CONST_FUN_OBJ_0(sos_health_obj, sos_health);

// sos.dmesg([cursor]) -> (entries, cursor, lost). The cap: a log written faster than it is read.
#define DMESG_PAGES 8
static mp_obj_t sos_dmesg(size_t n, const mp_obj_t *args) {
    uint32_t cursor = n ? (uint32_t)mp_obj_get_uint(args[0]) : 0;
    mp_obj_t entries = mp_obj_new_list(0, NULL);
    bool lost = false, more = true;
    for (int i = 0; more && i < DMESG_PAGES; i++) {
        mp_obj_t page = info(LH_DMESG, cursor);
        extend(entries, field(page, MP_QSTR_entries));
        cursor = (uint32_t)mp_obj_get_uint(field(page, MP_QSTR_cursor));
        lost = mp_obj_is_true(field(page, MP_QSTR_lost)) || lost;
        more = mp_obj_is_true(field(page, MP_QSTR_more));
    }
    mp_obj_t t[] = {entries, mp_obj_new_int_from_uint(cursor), mp_obj_new_bool(lost)};
    return mp_obj_new_tuple(3, t);
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(sos_dmesg_obj, 0, 1, sos_dmesg);

// --- the log, hashes -----------------------------------------------------------------------------------

static mp_obj_t sos_log(size_t n, const mp_obj_t *args) {
    static const char *const levels[] = {"err", "warning", "notice", "info", "debug", NULL};
    size_t len;
    const char *s = mp_obj_str_get_data(args[0], &len);
    unsigned level = n > 1 ? option(cstr(args[1], "level"), levels) : 2;
    script_log(SOS_LOG_ERR + level, s, len);
    py_enter_hook();
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(sos_log_obj, 1, 2, sos_log);

static const char *const hash_names[] = {"sha1", "sha256", "sha384", "sha512", NULL};

static mp_obj_t digest(bool raw) {
    const uint8_t *d;
    uint32_t n;
    check(script_hash_end(&d, &n));
    if (raw) {
        return mp_obj_new_bytes(d, n);
    }
    char hex[2 * SCRIPT_HASH_MAX];
    script_hex(d, n, hex);
    return mp_obj_new_str(hex, 2 * n);
}

static mp_obj_t hash_of(unsigned alg, const void *key, size_t key_len, mp_obj_t data, bool raw) {
    mp_buffer_info_t b;
    mp_get_buffer_raise(data, &b, MP_BUFFER_READ);
    script_result_t r = script_hash_begin(alg, key, key_len);
    if (r == SCRIPT_TOO_LONG) {
        mp_raise_msg_varg(&mp_type_ValueError, MP_ERROR_TEXT("key longer than %d bytes"), SCRIPT_REQ_DATA);
    }
    check(r);
    for (size_t at = 0; at < b.len; at += SCRIPT_REQ_DATA) {
        size_t n = b.len - at < SCRIPT_REQ_DATA ? b.len - at : SCRIPT_REQ_DATA;
        check(script_hash_piece(alg, (const char *)b.buf + at, n));
    }
    return digest(raw);
}

// sos.hash(alg, data [, raw])
static mp_obj_t sos_hash(size_t n, const mp_obj_t *args) {
    return hash_of(option(cstr(args[0], "alg"), hash_names), "", 0, args[1], n > 2 && mp_obj_is_true(args[2]));
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(sos_hash_obj, 2, 3, sos_hash);

// sos.hmac(alg, key, data [, raw])
static mp_obj_t sos_hmac(size_t n, const mp_obj_t *args) {
    unsigned alg = option(cstr(args[0], "alg"), hash_names) | SCRIPT_HASH_HMAC;
    bool raw = n > 3 && mp_obj_is_true(args[3]);
    mp_buffer_info_t key;
    mp_get_buffer_raise(args[1], &key, MP_BUFFER_READ);
    return hash_of(alg, key.buf, key.len, args[2], raw);
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(sos_hmac_obj, 3, 4, sos_hmac);

static void path_into(char out[SCRIPT_REQ_PATH_MAX], mp_obj_t path) {
    const char *p = cstr(path, "path");
    if (!script_path_to(out, p)) {
        mp_raise_msg_varg(&mp_type_ValueError, MP_ERROR_TEXT("path too long: %s"), p);
    }
}

// sos.hashfile(path [, alg [, raw]]): core 0 reads the file, whatever its size.
static mp_obj_t sos_hashfile(size_t n, const mp_obj_t *args) {
    char path[SCRIPT_REQ_PATH_MAX];
    unsigned alg = n > 1 ? option(cstr(args[1], "alg"), hash_names) : SCRIPT_HASH_SHA256;
    bool raw = n > 2 && mp_obj_is_true(args[2]);
    path_into(path, args[0]);
    check(script_hash_begin(alg, "", 0));
    for (bool more = true; more;) {
        check(script_hash_file_piece(alg, path, &more));
    }
    return digest(raw);
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(sos_hashfile_obj, 1, 3, sos_hashfile);

// --- sos.http ------------------------------------------------------------------------------------------
//
// One request at a time, made by core 0. The response is a dict, whatever the status; its body is bytes.

enum { OPT_HEADERS, OPT_BODY, OPT_CONTENT_TYPE, OPT_TIMEOUT, OPT_MAX_BODY, OPT_REDIRECTS, OPT_METHOD, OPTS };
static const mp_arg_t options[OPTS] = {
    {MP_QSTR_headers, MP_ARG_KW_ONLY | MP_ARG_OBJ, {.u_rom_obj = MP_ROM_NONE}},
    {MP_QSTR_body, MP_ARG_KW_ONLY | MP_ARG_OBJ, {.u_rom_obj = MP_ROM_NONE}},
    {MP_QSTR_content_type, MP_ARG_KW_ONLY | MP_ARG_OBJ, {.u_rom_obj = MP_ROM_NONE}},
    {MP_QSTR_timeout, MP_ARG_KW_ONLY | MP_ARG_OBJ, {.u_rom_obj = MP_ROM_NONE}},
    {MP_QSTR_max_body, MP_ARG_KW_ONLY | MP_ARG_OBJ, {.u_rom_obj = MP_ROM_NONE}},
    {MP_QSTR_redirects, MP_ARG_KW_ONLY | MP_ARG_OBJ, {.u_rom_obj = MP_ROM_NONE}},
    {MP_QSTR_method, MP_ARG_KW_ONLY | MP_ARG_OBJ, {.u_rom_obj = MP_ROM_NONE}},
};

// The headers dict as "Name: value" lines, NULL after the last. *type: a Content-Type among them, which the
// client sends itself.
static void header_lines(mp_obj_t headers, const char **lines, const char **type) {
    if (!mp_obj_is_type(headers, &mp_type_dict)) {
        mp_raise_TypeError(MP_ERROR_TEXT("'headers' must be a dict"));
    }
    mp_map_t *map = mp_obj_dict_get_map(headers);
    size_t n = 0;
    for (size_t i = 0; i < map->alloc; i++) {
        if (!mp_map_slot_is_filled(map, i)) {
            continue;
        }
        mp_obj_t value = map->table[i].value;
        const char *k = cstr(map->table[i].key, "headers");
        if (mp_obj_is_int(value) || mp_obj_is_float(value)) {
            value = mp_obj_str_make_new(&mp_type_str, 1, 0, &value);
        }
        const char *v = cstr(value, k);
        if (!strcasecmp(k, "content-type")) {
            *type = v;
            continue;
        }
        if (n == SCRIPT_HTTP_HEADERS_MAX) {
            mp_raise_msg_varg(&mp_type_ValueError, MP_ERROR_TEXT("more than %d headers"),
                              SCRIPT_HTTP_HEADERS_MAX);
        }
        vstr_t line;
        vstr_init(&line, strlen(k) + strlen(v) + 3);
        vstr_add_str(&line, k);
        vstr_add_str(&line, ": ");
        vstr_add_str(&line, v);
        lines[n++] = vstr_null_terminated_str(&line);
    }
}

// "name:value\n" each; a repeated one's values are joined with ", ". The names are in lower case.
static mp_obj_t header_dict(const char *s, size_t len) {
    mp_obj_t d = mp_obj_new_dict(0);
    const char *end = s + len;
    while (s < end) {
        const char *nl = memchr(s, '\n', (size_t)(end - s));
        const char *colon = nl ? memchr(s, ':', (size_t)(nl - s)) : NULL;
        if (!colon) {
            break;
        }
        mp_obj_t k = text(s, (size_t)(colon - s)), v = text(colon + 1, (size_t)(nl - colon - 1));
        mp_map_elem_t *e = mp_map_lookup(mp_obj_dict_get_map(d), k, MP_MAP_LOOKUP);
        if (e) {
            v = mp_binary_op(MP_BINARY_OP_ADD, mp_binary_op(MP_BINARY_OP_ADD, e->value,
                                                            mp_obj_new_str(", ", 2)), v);
        }
        mp_obj_dict_store(d, k, v);
        s = nl + 1;
    }
    return d;
}

static void put_stats(mp_obj_t response, const script_http_stats_t *s) {
    put(response, MP_QSTR_redirects, mp_obj_new_int_from_uint(s->redirects));
    put(response, MP_QSTR_headers_ms, mp_obj_new_int_from_uint(s->headers_ms));
    put(response, MP_QSTR_elapsed_ms, mp_obj_new_int_from_uint(s->elapsed_ms));
    if (!s->tls) {
        return;
    }
    mp_obj_t tls = mp_obj_new_dict(6);
    put(tls, MP_QSTR_version, mp_obj_new_str(s->tls12 ? "1.2" : "1.3", 3));
    put(tls, MP_QSTR_handshake_ms, mp_obj_new_int_from_uint(s->handshake_us / 1000));
    put(tls, MP_QSTR_longest_step_us, mp_obj_new_int_from_uint(s->longest_step_us));
    put(tls, MP_QSTR_heap_peak, mp_obj_new_int_from_uint(s->heap_peak));
    put(tls, MP_QSTR_dates_unchecked, mp_obj_new_bool(s->dates_unchecked));
    if (s->cert) {
        mp_obj_t cert = mp_obj_new_dict(4);
        put(cert, MP_QSTR_subject, text(s->cert_subject, strnlen(s->cert_subject, sizeof(s->cert_subject))));
        put(cert, MP_QSTR_issuer, text(s->cert_issuer, strnlen(s->cert_issuer, sizeof(s->cert_issuer))));
        if (s->cert_not_before) {
            put(cert, MP_QSTR_not_before, mp_obj_new_int_from_ll(s->cert_not_before));
        }
        if (s->cert_not_after) {
            put(cert, MP_QSTR_not_after, mp_obj_new_int_from_ll(s->cert_not_after));
        }
        put(tls, MP_QSTR_cert, cert);
    }
    put(response, MP_QSTR_tls, tls);
}

static MP_NORETURN void too_large(mp_int_t limit) {
    mp_raise_msg_varg(&mp_type_OSError, MP_ERROR_TEXT("response body larger than %d bytes (max_body)"),
                      (int)limit);
}

// The end's payload: the timings, then the last URL.
static void put_end(mp_obj_t response, const uint8_t *end) {
    script_http_stats_t stats;
    memcpy(&stats, end, sizeof(stats));
    const char *url = (const char *)end + sizeof(stats);
    put(response, MP_QSTR_url, text(url, strlen(url)));
    put_stats(response, &stats);
}

static void body_to_bytes(mp_obj_t response, mp_int_t limit) {
    vstr_t body;
    vstr_init(&body, 16);
    const uint8_t *data;
    for (;;) {
        uint32_t got;
        check(script_http_next(&data, &got, (uint64_t)limit - body.len));
        if (!got) {
            break;
        }
        if (got > (size_t)limit - body.len) {
            too_large(limit);
        }
        vstr_add_strn(&body, (const char *)data, got);
    }
    put_end(response, data);
    put(response, MP_QSTR_body, mp_obj_new_bytes_from_vstr(&body));
}

static void body_to_file(mp_obj_t response, const char *part, mp_int_t limit) {
    uint64_t total;
    const uint8_t *end;
    script_fail_t why;
    script_result_t r = script_http_to_file(part, (uint64_t)limit, &total, &end, &why);
    py_enter_hook();
    if (r == SCRIPT_TOO_LARGE) {
        too_large(limit);
    }
    if (r != SCRIPT_OK) {
        fail(r == SCRIPT_STOPPED ? "interrupted" : why.text);
    }
    put_end(response, end);
    check(script_http_file_done(part, total));
    put(response, MP_QSTR_size, mp_obj_new_int_from_ull(total));
}

// However a request ends (an error, no memory for the body, Ctrl-C), one left unfinished is dropped: it holds
// a TLS connection.
static void closer(void *node) {
    (void)node;
    script_http_close();
}

// With `file`, the body of a response that is the file asked for goes there; another's comes back as usual.
static mp_obj_t request(const char *method, mp_obj_t url, mp_obj_t body, mp_map_t *kw, const char *file) {
    mp_arg_val_t a[OPTS];
    mp_arg_parse_all(0, NULL, kw, OPTS, options, a);
    if (body == MP_OBJ_NULL) {
        body = a[OPT_BODY].u_obj;
    } else if (a[OPT_BODY].u_obj != mp_const_none) {
        mp_raise_TypeError(MP_ERROR_TEXT("'body' is given twice"));
    }
    if (a[OPT_METHOD].u_obj != mp_const_none) {
        if (method) {
            mp_raise_TypeError(MP_ERROR_TEXT("'method' is for sos.http.request()"));
        }
        method = cstr(a[OPT_METHOD].u_obj, "method");
    }
    mp_buffer_info_t b = {0};
    if (body != mp_const_none) {
        // A copy: core 0 reads it where it lies, but only in the script's own memory, and a word the
        // interpreter knows ("get") lies in flash.
        mp_get_buffer_raise(body, &b, MP_BUFFER_READ);
        b.buf = memcpy(m_new(byte, b.len + 1), b.buf, b.len);
    }
    const char *lines[SCRIPT_HTTP_HEADERS_MAX + 1] = {NULL}, *type = NULL;
    if (a[OPT_HEADERS].u_obj != mp_const_none) {
        header_lines(a[OPT_HEADERS].u_obj, lines, &type);
    }
    if (a[OPT_CONTENT_TYPE].u_obj != mp_const_none) {
        type = cstr(a[OPT_CONTENT_TYPE].u_obj, "content_type");
    }
    mp_int_t max_body = integer(a[OPT_MAX_BODY].u_obj, "max_body", -1, 0, INT32_MAX);
    http_opts_t o = {
        .method = method ? method : body != mp_const_none ? "POST" : "GET",
        .url = cstr(url, "url"),
        .content_type = type,
        .headers = lines,
        .body = b.buf,
        .body_len = b.len,
        .timeout_ms = (uint32_t)integer(a[OPT_TIMEOUT].u_obj, "timeout", 0, 1, 600000),
        .max_redirects = (uint8_t)integer(a[OPT_REDIRECTS].u_obj, "redirects", 0, 0, HTTP_REDIRECTS_MAX),
    };
    nlr_jump_callback_node_t node;
    nlr_push_jump_callback(&node, closer);
    script_http_answer_t answer;
    script_result_t r = script_http_start(&o, &answer);
    if (r == SCRIPT_TOO_LONG) {
        fail("the URL and the headers are too long");
    }
    check(r);
    mp_obj_t response = mp_obj_new_dict(12);
    put(response, MP_QSTR_status, MP_OBJ_NEW_SMALL_INT(answer.status));
    put(response, MP_QSTR_reason, text(answer.reason, strlen(answer.reason)));
    put(response, MP_QSTR_headers_left_out, mp_obj_new_int_from_uint(answer.left_out));
    put(response, MP_QSTR_headers, header_dict(answer.headers, answer.headers_len));
    bool to_file = file && script_http_is_file(answer.status);
    mp_int_t limit = max_body >= 0 ? max_body : to_file ? INT32_MAX : HTTP_BODY_DEFAULT;
    if (to_file) {
        body_to_file(response, file, limit);
    } else {
        body_to_bytes(response, limit);
    }
    nlr_pop_jump_callback(true);
    return response;
}

static mp_obj_t http_request(size_t n, const mp_obj_t *args, mp_map_t *kw) {
    (void)n;
    return request(NULL, args[0], MP_OBJ_NULL, kw, NULL);
}
static MP_DEFINE_CONST_FUN_OBJ_KW(http_request_obj, 1, http_request);

static mp_obj_t http_get(size_t n, const mp_obj_t *args, mp_map_t *kw) {
    (void)n;
    return request("GET", args[0], MP_OBJ_NULL, kw, NULL);
}
static MP_DEFINE_CONST_FUN_OBJ_KW(http_get_obj, 1, http_get);

static mp_obj_t http_head(size_t n, const mp_obj_t *args, mp_map_t *kw) {
    (void)n;
    return request("HEAD", args[0], MP_OBJ_NULL, kw, NULL);
}
static MP_DEFINE_CONST_FUN_OBJ_KW(http_head_obj, 1, http_head);

static mp_obj_t http_post(size_t n, const mp_obj_t *args, mp_map_t *kw) {
    (void)n;
    return request("POST", args[0], args[1], kw, NULL);
}
static MP_DEFINE_CONST_FUN_OBJ_KW(http_post_obj, 2, http_post);

// sos.http.download(url, path): the body goes to "<path>.part", renamed over path once it is all there.
static mp_obj_t http_download(size_t n, const mp_obj_t *args, mp_map_t *kw) {
    (void)n;
    char file[SCRIPT_REQ_PATH_MAX], part[SCRIPT_REQ_PATH_MAX];
    path_into(file, args[1]);
    if (!part_name(part, sizeof(part), file)) {
        mp_raise_msg_varg(&mp_type_ValueError, MP_ERROR_TEXT("path too long: %s"), file);
    }
    mp_obj_t response = request("GET", args[0], MP_OBJ_NULL, kw, part);
    if (!mp_map_lookup(mp_obj_dict_get_map(response), MP_OBJ_NEW_QSTR(MP_QSTR_size), MP_MAP_LOOKUP)) {
        return response;                // not the file: its body says why
    }
    script_fail_t why;
    script_result_t r = script_http_put_in_place(part, file, &why);
    if (r == SCRIPT_REMOVED) {          // the old file is gone, so the .part stays (#519)
        mp_raise_msg_varg(&mp_type_OSError, MP_ERROR_TEXT("%s: %s was removed; the download is at %s"),
                          why.text, file, part);
    }
    if (r != SCRIPT_OK) {
        fail(why.text);
    }
    return response;
}
static MP_DEFINE_CONST_FUN_OBJ_KW(http_download_obj, 2, http_download);

// --- the modules ---------------------------------------------------------------------------------------

#define MODULE(name) \
    static MP_DEFINE_CONST_DICT(name##_globals, name##_table); \
    static const mp_obj_module_t name##_module = { \
        .base = {&mp_type_module}, .globals = (mp_obj_dict_t *)&name##_globals, \
    }

static const mp_rom_map_elem_t http_table[] = {
    {MP_ROM_QSTR(MP_QSTR___name__), MP_ROM_QSTR(MP_QSTR_http)},
    {MP_ROM_QSTR(MP_QSTR_request), MP_ROM_PTR(&http_request_obj)},
    {MP_ROM_QSTR(MP_QSTR_get), MP_ROM_PTR(&http_get_obj)},
    {MP_ROM_QSTR(MP_QSTR_post), MP_ROM_PTR(&http_post_obj)},
    {MP_ROM_QSTR(MP_QSTR_head), MP_ROM_PTR(&http_head_obj)},
    {MP_ROM_QSTR(MP_QSTR_download), MP_ROM_PTR(&http_download_obj)},
};
MODULE(http);

static const mp_rom_map_elem_t wifi_table[] = {
    {MP_ROM_QSTR(MP_QSTR___name__), MP_ROM_QSTR(MP_QSTR_wifi)},
    {MP_ROM_QSTR(MP_QSTR_status), MP_ROM_PTR(&sos_wifi_status_obj)},
};
MODULE(wifi);

static const mp_rom_map_elem_t ssh_table[] = {
    {MP_ROM_QSTR(MP_QSTR___name__), MP_ROM_QSTR(MP_QSTR_ssh)},
    {MP_ROM_QSTR(MP_QSTR_status), MP_ROM_PTR(&sos_ssh_status_obj)},
};
MODULE(ssh);

static const mp_rom_map_elem_t tls_table[] = {
    {MP_ROM_QSTR(MP_QSTR___name__), MP_ROM_QSTR(MP_QSTR_tls)},
    {MP_ROM_QSTR(MP_QSTR_roots), MP_ROM_PTR(&sos_tls_roots_obj)},
};
MODULE(tls);

static const mp_rom_map_elem_t sd_table[] = {
    {MP_ROM_QSTR(MP_QSTR___name__), MP_ROM_QSTR(MP_QSTR_sd)},
    {MP_ROM_QSTR(MP_QSTR_info), MP_ROM_PTR(&sos_sd_info_obj)},
};
MODULE(sd);

static const mp_rom_map_elem_t sos_table[] = {
    {MP_ROM_QSTR(MP_QSTR___name__), MP_ROM_QSTR(MP_QSTR_sos)},
    {MP_ROM_QSTR(MP_QSTR_http), MP_ROM_PTR(&http_module)},
    {MP_ROM_QSTR(MP_QSTR_log), MP_ROM_PTR(&sos_log_obj)},
    {MP_ROM_QSTR(MP_QSTR_hash), MP_ROM_PTR(&sos_hash_obj)},
    {MP_ROM_QSTR(MP_QSTR_hmac), MP_ROM_PTR(&sos_hmac_obj)},
    {MP_ROM_QSTR(MP_QSTR_hashfile), MP_ROM_PTR(&sos_hashfile_obj)},
    {MP_ROM_QSTR(MP_QSTR_sensors), MP_ROM_PTR(&sos_sensors_obj)},
    {MP_ROM_QSTR(MP_QSTR_health), MP_ROM_PTR(&sos_health_obj)},
    {MP_ROM_QSTR(MP_QSTR_mem), MP_ROM_PTR(&sos_mem_obj)},
    {MP_ROM_QSTR(MP_QSTR_version), MP_ROM_PTR(&sos_version_obj)},
    {MP_ROM_QSTR(MP_QSTR_reset_reason), MP_ROM_PTR(&sos_reset_reason_obj)},
    {MP_ROM_QSTR(MP_QSTR_glitch), MP_ROM_PTR(&sos_glitch_obj)},
    {MP_ROM_QSTR(MP_QSTR_clock), MP_ROM_PTR(&sos_clock_obj)},
    {MP_ROM_QSTR(MP_QSTR_who), MP_ROM_PTR(&sos_who_obj)},
    {MP_ROM_QSTR(MP_QSTR_dmesg), MP_ROM_PTR(&sos_dmesg_obj)},
    {MP_ROM_QSTR(MP_QSTR_wifi), MP_ROM_PTR(&wifi_module)},
    {MP_ROM_QSTR(MP_QSTR_ssh), MP_ROM_PTR(&ssh_module)},
    {MP_ROM_QSTR(MP_QSTR_tls), MP_ROM_PTR(&tls_module)},
    {MP_ROM_QSTR(MP_QSTR_sd), MP_ROM_PTR(&sd_module)},
};
static MP_DEFINE_CONST_DICT(sos_globals, sos_table);

const mp_obj_module_t mp_module_sos = {
    .base = {&mp_type_module},
    .globals = (mp_obj_dict_t *)&sos_globals,
};
MP_REGISTER_MODULE(MP_QSTR_sos, mp_module_sos);
