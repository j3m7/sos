// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// What an install or a removal may do (docs/design/packages.md §5): whether every need is met, and the order
// to install in. Pure C over the packages of one area, those there and those to come.

#ifndef SOS_PKGPLAN_H
#define SOS_PKGPLAN_H

#include <stdbool.h>
#include <stddef.h>

#include "pkg/pkgfile.h"

#define PKG_PLAN_MAX 64             // packages in a plan at most, installed and new

typedef enum {
    PKG_THERE,                      // installed
    PKG_COMING,                     // to be installed, in place of one THERE with its name
    PKG_GOING,                      // installed, to be removed
} pkg_state_t;

typedef struct {
    const pkg_t *pkg;
    pkg_state_t state;
} pkg_item_t;

typedef enum {
    PKG_NEED_MISSING,               // `who` needs `need`, and there is none
    PKG_NEED_OLD,                   // there is, but `have` is too old
    PKG_CIRCLE,                     // `who` is in a circle of needs, or needs one that is
    PKG_TWICE,                      // two to come have `who`'s name
    PKG_TOO_MANY,                   // over PKG_PLAN_MAX; nothing else was looked at
} pkg_fault_kind_t;

typedef struct {
    pkg_fault_kind_t kind;
    const pkg_t *who;               // NULL for PKG_TOO_MANY
    const pkg_need_t *need;         // the two NEED kinds
    const pkg_t *have;              // PKG_NEED_OLD
} pkg_fault_t;

typedef void (*pkg_fault_fn)(void *ctx, const pkg_fault_t *fault);

// Check the area as it will be. Every fault is given to `fault`; returns how many. With none, order[]
// (room for n) holds the indexes of the COMING items, what is needed first, and *order_n their number.
unsigned pkg_plan(const pkg_item_t *items, size_t n, size_t *order, size_t *order_n,
                  pkg_fault_fn fault, void *ctx);

#endif
