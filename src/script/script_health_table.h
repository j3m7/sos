// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#ifndef SOS_SCRIPT_HEALTH_TABLE_H
#define SOS_SCRIPT_HEALTH_TABLE_H

#include "script/script_info.h"

// One page of the record sos.health() returns, from the health registry (core/health.h), written
// with script_info.h's writer (a pure record format: no Lua here): {worst=, boot_ms=,
// checks={ {name=, status=, tier=, text=, ago_s=, runs=, fails=}, ... }, next=, more=}. A check
// that hasn't run has status "none" and no ago_s.
//
// The checks start at index `from` and go on while they fit the writer's room: with HEALTH_MAX
// checks and long texts the whole list is more than one SCRIPT_REQ_DATA page (#1120). `next` is the
// index to ask for next and `more` says whether there are checks left; core 1 joins the pages.
// The first check of a page always fits (one check is at most a few hundred bytes).
void script_health_table(script_info_t *w, unsigned from);

#endif
