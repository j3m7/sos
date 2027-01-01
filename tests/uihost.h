// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// libscreen (sdk/view/ui.c) in a test on the PC: what sdk/view/view.c is there, without SOS's calls. ui_key() gives the new size,
// or UI_IDLE: the test draws ui_host_screen itself, which the last ui_key() was for, and gives keys to what it tests.

#ifndef SOS_TEST_UIHOST_H
#define SOS_TEST_UIHOST_H

#include <errno.h>

#include "libscreen.h"
#include "rowscratch.h"
#include "shell/keys.h"
#include "view.h"

static screen_t *ui_host_screen;
static int ui_host_rows, ui_host_cols;
static bool ui_host_new_size;

int view_open(void) { return 0; }
int view_close(void) { return 0; }
int view_rows(void) { return ui_host_rows; }
int view_cols(void) { return ui_host_cols; }
uint64_t view_now_us(void) { return 0; }
void view_ctrl_c_ends(void) { }
bool view_interrupted(void) { return false; }
void view_ctrl_c_in_turn(bool on) { (void)on; }
int view_key(screen_t *s, int ms) {
    (void)ms;
    bool is_new = s != ui_host_screen || ui_host_new_size;
    ui_host_screen = s;
    ui_host_new_size = false;
    if (!is_new)
        return KEYS_NONE;
    scratch_for(s, ui_host_cols);
    return KEY_RESIZED;
}
int view_key_stop(screen_t *s) { return view_key(s, 0); }

// From now on the terminal has this size, and `s` is the screen shown.
static inline void ui_host_size(ui_screen *s, int rows, int cols) {
    ui_host_rows = rows;
    ui_host_cols = cols;
    ui_host_new_size = true;
    (void)ui_key(s, 0);
}

#endif
