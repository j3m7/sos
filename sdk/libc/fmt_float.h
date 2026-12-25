// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#ifndef FMT_FLOAT_H
#define FMT_FLOAT_H

#define FMT_FLOAT_PRECISION 340         // more is cut to it
#define FMT_FLOAT_ROOM      (310 + 1 + FMT_FLOAT_PRECISION + 6)

// |value|, finite, as printf's %e, %f or %g (`kind`) writes it, without sign or width.
void fmt_float(char out[FMT_FLOAT_ROOM], double value, int precision, char kind, int alt, int upper);

#endif
