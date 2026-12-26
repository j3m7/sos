// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "pkg/pkgplan.h"

#include <string.h>

#define NONE ((size_t)-1)

typedef struct {
    const pkg_item_t *items;
    size_t n;
    pkg_fault_fn fault;
    void *ctx;
    unsigned faults;
} plan_t;

static void say(plan_t *p, pkg_fault_t f) {
    p->faults++;
    p->fault(p->ctx, &f);
}

// The package `name` as it will be: the one to come, else the one there. NONE if there won't be one.
static size_t will_be(const plan_t *p, const char *name) {
    size_t there = NONE;
    for (size_t i = 0; i < p->n; i++) {
        if (p->items[i].state == PKG_GOING || strcmp(p->items[i].pkg->name, name) != 0)
            continue;
        if (p->items[i].state == PKG_COMING)
            return i;
        there = i;
    }
    return there;
}

// Whether this run removes the package `name` or puts another in its place.
static bool touched(const plan_t *p, const char *name) {
    for (size_t i = 0; i < p->n; i++)
        if (p->items[i].state != PKG_THERE && !strcmp(p->items[i].pkg->name, name))
            return true;
    return false;
}

static void check_needs(plan_t *p, const pkg_item_t *item) {
    const pkg_t *who = item->pkg;
    for (unsigned k = 0; k < who->needs_n; k++) {
        const pkg_need_t *need = &who->needs[k];
        if (item->state == PKG_THERE && !touched(p, need->name))
            continue;               // not met before either, say: no reason against this run
        size_t at = will_be(p, need->name);
        if (at == NONE)
            say(p, (pkg_fault_t){PKG_NEED_MISSING, who, need, NULL});
        else if (pkg_version_cmp(&p->items[at].pkg->version, &need->least) < 0)
            say(p, (pkg_fault_t){PKG_NEED_OLD, who, need, p->items[at].pkg});
    }
}

// Whether all that item i needs is there already or `done`.
static bool ready(const plan_t *p, size_t i, const bool *done) {
    const pkg_t *who = p->items[i].pkg;
    for (unsigned k = 0; k < who->needs_n; k++) {
        size_t at = will_be(p, who->needs[k].name);
        if (at != NONE && p->items[at].state == PKG_COMING && !done[at])
            return false;
    }
    return true;
}

unsigned pkg_plan(const pkg_item_t *items, size_t n, size_t *order, size_t *order_n,
                  pkg_fault_fn fault, void *ctx) {
    plan_t p = {items, n, fault, ctx, 0};
    *order_n = 0;
    if (n > PKG_PLAN_MAX) {
        say(&p, (pkg_fault_t){PKG_TOO_MANY, NULL, NULL, NULL});
        return p.faults;
    }
    size_t coming = 0;
    for (size_t i = 0; i < n; i++) {
        if (will_be(&p, items[i].pkg->name) == i) {     // not GOING, not replaced
            check_needs(&p, &items[i]);
            coming += items[i].state == PKG_COMING;
        } else if (items[i].state == PKG_COMING) {
            say(&p, (pkg_fault_t){PKG_TWICE, items[i].pkg, NULL, NULL});
        }
    }
    if (p.faults)
        return p.faults;
    // One round takes at least one package, or what is left waits for itself.
    bool done[PKG_PLAN_MAX] = {false};
    for (bool more = true; more && *order_n < coming;) {
        more = false;
        for (size_t i = 0; i < n; i++) {
            if (items[i].state != PKG_COMING || done[i] || !ready(&p, i, done))
                continue;
            done[i] = more = true;
            order[(*order_n)++] = i;
        }
    }
    if (*order_n < coming)
        for (size_t i = 0; i < n; i++)
            if (items[i].state == PKG_COMING && !done[i])
                say(&p, (pkg_fault_t){PKG_CIRCLE, items[i].pkg, NULL, NULL});
    if (p.faults)
        *order_n = 0;
    return p.faults;
}
