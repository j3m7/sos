// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Calls each() with every name in dir; -1 if it can't be opened (see listdir.c).

#ifndef SOS_FUZZ_LISTDIR_H
#define SOS_FUZZ_LISTDIR_H

int list_dir(const char *dir, void (*each)(const char *name, void *ctx), void *ctx);

#endif
