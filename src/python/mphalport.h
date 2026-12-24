// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// What MicroPython asks of its port and SOS doesn't offer as such: the output functions are in
// py_run.c.

#ifndef SOS_PYTHON_MPHALPORT_H
#define SOS_PYTHON_MPHALPORT_H

static inline void mp_hal_set_interrupt_char(int c) {
    (void)c;                            // Ctrl-C comes through py_ops_t.poll
}

#endif
