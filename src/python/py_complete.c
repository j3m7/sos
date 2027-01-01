// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Completion at the Python prompt: see py_complete.h.

#include "python/py_complete.h"

#include <string.h>

#include "py/builtin.h"
#include "py/obj.h"
#include "py/objmodule.h"
#include "py/objtype.h"
#include "py/runtime.h"

// The dictionaries a name is looked for in, in order. Classes past the last place are passed over: enough for
// any real one, and an end for bases nested in bases.
typedef struct {
    mp_map_t *map[32];
    size_t n;
} places_t;

static void add(places_t *p, mp_map_t *map) {
    if (p->n < MP_ARRAY_SIZE(p->map)) {
        p->map[p->n++] = map;
    }
}

// A class and its bases. `depth` bounds the C stack.
static void add_class(places_t *p, const mp_obj_type_t *type, unsigned depth) {
    while (type && depth && p->n < MP_ARRAY_SIZE(p->map)) {
        depth--;
        mp_obj_dict_t *names = MP_OBJ_TYPE_GET_SLOT_OR_NULL(type, locals_dict);
        if (names) {
            add(p, &names->map);
        }
        const void *parent = MP_OBJ_TYPE_GET_SLOT_OR_NULL(type, parent);
        if (!parent) {
            return;
        }
        if (((const mp_obj_base_t *)parent)->type == &mp_type_tuple) {
            const mp_obj_tuple_t *bases = parent;
            for (size_t i = 0; i < bases->len; i++) {
                add_class(p, MP_OBJ_TO_PTR(bases->items[i]), depth);
            }
            return;
        }
        type = parent;
    }
}

static void places_of(places_t *p, mp_obj_t o) {
    p->n = 0;
    const mp_obj_type_t *type = mp_obj_get_type(o);
    if (type == &mp_type_module) {
        add(p, &((mp_obj_module_t *)MP_OBJ_TO_PTR(o))->globals->map);
    } else if (type == &mp_type_type) {
        add_class(p, MP_OBJ_TO_PTR(o), 16);
    } else {
        if (mp_obj_is_instance_type(type)) {
            add(p, &((mp_obj_instance_t *)MP_OBJ_TO_PTR(o))->members);
        }
        add_class(p, type, 16);
    }
}

static void places_of_prompt(places_t *p) {
    p->n = 0;
    add(p, &MP_STATE_VM(dict_main).map);
    if (MP_STATE_VM(mp_module_builtins_override_dict)) {
        add(p, &MP_STATE_VM(mp_module_builtins_override_dict)->map);
    }
    add(p, &mp_module_builtins.globals->map);
}

// Where `name`, a qstr, is in the map. mp_map_lookup() compares pointers only while every key is a qstr; with
// another key in the map (`globals()[x] = 1`) it may call that key's __eq__, so then the table is walked here.
static mp_map_elem_t *find_in(mp_map_t *map, mp_obj_t name) {
    if (map->all_keys_are_qstrs) {
        return mp_map_lookup(map, name, MP_MAP_LOOKUP);
    }
    for (size_t at = 0; at < map->alloc; at++) {
        if (map->table[at].key == name) {
            return &map->table[at];
        }
    }
    return NULL;
}

static mp_map_elem_t *find(const places_t *p, size_t n, mp_obj_t name) {
    for (size_t i = 0; i < n; i++) {
        mp_map_elem_t *e = find_in(p->map[i], name);
        if (e) {
            return e;
        }
    }
    return NULL;
}

static bool is_name(const char *s, size_t n) {
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || (i && c >= '0' && c <= '9'))) {
            return false;
        }
    }
    return n;
}

size_t py_complete(const char *token, char *out, size_t cap) {
    places_t p;
    places_of_prompt(&p);
    const char *name = token;
    for (const char *dot; (dot = strchr(name, '.')) != NULL; name = dot + 1) {
        qstr q = qstr_find_strn(name, (size_t)(dot - name));        // a name nobody has used is nowhere
        mp_map_elem_t *e = q == MP_QSTRnull ? NULL : find(&p, p.n, MP_OBJ_NEW_QSTR(q));
        if (!e || e->value == MP_OBJ_NULL) {
            return 0;
        }
        places_of(&p, e->value);
    }
    size_t head = (size_t)(name - token), typed = strlen(name), used = 0;
    if (!*token) {
        return 0;
    }
    for (size_t i = 0; i < p.n; i++) {
        const mp_map_t *map = p.map[i];
        for (size_t at = 0; at < map->alloc; at++) {
            if (!mp_map_slot_is_filled(map, at) || !mp_obj_is_qstr(map->table[at].key)) {
                continue;
            }
            size_t len;
            const char *s = (const char *)qstr_data(MP_OBJ_QSTR_VALUE(map->table[at].key), &len);
            if (len < typed || memcmp(s, name, typed) || (!typed && s[0] == '_') || !is_name(s, len) ||
                head + len + 1 > cap - used || find(&p, i, map->table[at].key)) {
                continue;
            }
            memcpy(out + used, token, head);
            memcpy(out + used + head, s, len);
            used += head + len + 1;
            out[used - 1] = '\0';
        }
    }
    return used;
}
