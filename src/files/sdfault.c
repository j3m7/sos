// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Test-only SD card write and read faults (see sdfault.h). Only with -DSOS_TEST_COMMANDS=ON.

#ifndef SOS_TEST_COMMANDS
#error "sdfault.c is a test tool and belongs only in test builds (-DSOS_TEST_COMMANDS=ON)"
#endif

#include "files/sdfault.h"

#include <string.h>

static sdfault_state_t st;
static struct { uint32_t at, reads; } rd;     // the read fault: at 0 when none is armed
static struct { uint32_t at, blocks; bool reset; } cut;     // the cut block: the same
static struct { uint32_t at, stops; } stop;   // the stop that fails: the same
static struct { uint32_t every, blocks, spoiled; } spoil;   // the spoiled blocks: 0 when not armed

bool sdfault_arm(sdfault_mode_t mode, uint32_t n) {
    if ((mode != SDFAULT_FAIL && mode != SDFAULT_REBOOT) || n == 0 || n > SDFAULT_MAX_N)
        return false;
    memset(&st, 0, sizeof(st));
    st.armed = mode;
    st.at = n;
    st.counting = true;
    return true;
}

void sdfault_off(void) {
    memset(&st, 0, sizeof(st));
    memset(&rd, 0, sizeof(rd));
    memset(&cut, 0, sizeof(cut));
    memset(&stop, 0, sizeof(stop));
    memset(&spoil, 0, sizeof(spoil));
}

sdfault_action_t sdfault_write(void) {
    if (!st.counting)
        return SDFAULT_PASS;
    if (st.writes != UINT32_MAX)
        st.writes++;
    if (st.armed == SDFAULT_OFF || st.writes != st.at)
        return SDFAULT_PASS;
    st.fired = st.armed;
    st.armed = SDFAULT_OFF;
    return st.fired == SDFAULT_FAIL ? SDFAULT_DO_FAIL : SDFAULT_DO_REBOOT;
}

const sdfault_state_t *sdfault_state(void) {
    return &st;
}

bool sdfault_arm_read(uint32_t n) {
    if (n == 0 || n > SDFAULT_MAX_N)
        return false;
    rd.at = n;
    rd.reads = 0;
    return true;
}

bool sdfault_read(void) {
    if (!rd.at)
        return false;
    if (++rd.reads != rd.at)
        return false;
    rd.at = 0;
    return true;
}

void sdfault_read_state(uint32_t *at, uint32_t *reads) {
    *at = rd.at;
    *reads = rd.reads;
}

bool sdfault_arm_cut(uint32_t n, bool reset) {
    if (n == 0 || n > SDFAULT_MAX_N)
        return false;
    cut.at = n;
    cut.blocks = 0;
    cut.reset = reset;
    return true;
}

bool sdfault_cut(void) {
    if (!cut.at || ++cut.blocks != cut.at)
        return false;
    cut.at = 0;
    return true;
}

void sdfault_cut_state(uint32_t *at, uint32_t *blocks, bool *reset) {
    *at = cut.at;
    *blocks = cut.blocks;
    *reset = cut.reset;
}

bool sdfault_arm_stop(uint32_t n) {
    if (n == 0 || n > SDFAULT_MAX_N)
        return false;
    stop.at = n;
    stop.stops = 0;
    return true;
}

bool sdfault_stop(void) {
    if (!stop.at || ++stop.stops != stop.at)
        return false;
    stop.at = 0;
    return true;
}

void sdfault_stop_state(uint32_t *at, uint32_t *stops) {
    *at = stop.at;
    *stops = stop.stops;
}

bool sdfault_arm_spoil(uint32_t n) {
    if (n == 0 || n > SDFAULT_MAX_N)
        return false;
    spoil.every = n;
    spoil.blocks = spoil.spoiled = 0;
    return true;
}

bool sdfault_spoil(void) {
    if (!spoil.every || ++spoil.blocks % spoil.every)
        return false;
    spoil.spoiled++;
    return true;
}

void sdfault_spoil_state(uint32_t *every, uint32_t *blocks, uint32_t *spoiled) {
    *every = spoil.every;
    *blocks = spoil.blocks;
    *spoiled = spoil.spoiled;
}
