// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// For a program that includes zlib's zconf.h by itself: see zlib.h.
#ifndef Z_HAVE_UNISTD_H
#define Z_HAVE_UNISTD_H
#endif
#ifndef z_off_t                         // with Z_SOLO zlib would take a long
#include <sys/types.h>
#define z_off_t off_t
#endif
#include "zlib/zconf.h"
