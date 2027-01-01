// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "core/meter.h"

#include <stdatomic.h>
#include <stddef.h>

// A number is the place in the table (the low bits) and how often the place was taken (1 to 63,
// then 1 again), so that an old number doesn't find the place's next meter.
#define PLACE_BITS 2
#define TURNS 63u
_Static_assert(METERS == 1 << PLACE_BITS, "a number holds the place");

static struct {
    meter_figures_t f;                  // heap_peak: from the two below
    _Atomic int32_t heap[2], peak[2];   // both cores count here
    uint8_t turn;
    volatile bool used;
} table[METERS];

static meter_id_t active;               // the meter entered, and since when it is counted
static uint64_t since_us;
static uint32_t since_read, since_written;
static bool since_card;                 // those two are known
static volatile meter_id_t core1_id;    // the line that core 1's task belongs to

#pragma weak meter_card_sectors
#pragma weak meter_where

static int place(meter_id_t id) {
    int k = id & (METERS - 1);
    return id && table[k].used && table[k].turn == id >> PLACE_BITS ? k : -1;
}

meter_id_t meter_take(void) {
    for (int k = 0; k < METERS; k++) {
        if (table[k].used)
            continue;
        table[k].f = (meter_figures_t){0};
        for (int i = 0; i < 2; i++) {
            atomic_store(&table[k].heap[i], 0);
            atomic_store(&table[k].peak[i], 0);
        }
        table[k].turn = (uint8_t)(table[k].turn % TURNS + 1);
        atomic_signal_fence(memory_order_seq_cst);      // the sampler's interrupt: all of it or none
        table[k].used = true;
        return (meter_id_t)(table[k].turn << PLACE_BITS | k);
    }
    return 0;
}

void meter_drop(meter_id_t *id) {
    int k = place(*id);
    if (k >= 0)
        table[k].used = false;
    *id = 0;
}

void meter_memory(meter_id_t id, const meter_memory_t *m) {
    int k = place(id);
    if (k >= 0 && m->most > table[k].f.memory.most)
        table[k].f.memory = *m;
}

// The time and the sectors since the last change go to the meter entered then.
static void count(uint64_t now_us) {
    int k = place(active);
    if (k >= 0 && now_us > since_us)
        table[k].f.cpu_us += now_us - since_us;
    since_us = now_us;
    uint32_t r = 0, w = 0;
    bool card = meter_card_sectors && meter_card_sectors(&r, &w);
    if (k >= 0 && card && since_card) {
        table[k].f.card_read += r - since_read;         // the counts wrap; differences don't mind
        table[k].f.card_written += w - since_written;
    }
    since_read = r;
    since_written = w;
    since_card = card;
}

meter_id_t meter_enter(meter_id_t id, uint64_t now_us) {
    meter_id_t was = active;
    if (id && id != active) {
        count(now_us);
        active = id;
    }
    return was;
}

void meter_leave(meter_id_t was, uint64_t now_us) {
    if (was == active)
        return;
    count(now_us);
    active = was;
}

bool meter_read(meter_id_t id, uint64_t now_us, meter_figures_t *out) {
    int k = place(id);
    if (k < 0)
        return false;
    if (id == active)
        count(now_us);
    *out = table[k].f;
    for (int i = 0; i < 2; i++)
        out->heap_peak[i] = (uint32_t)atomic_load(&table[k].peak[i]);
    return true;
}

unsigned meter_in_use(void) {
    unsigned n = 0;
    for (int k = 0; k < METERS; k++)
        n += table[k].used;
    return n;
}

void meter_net_in(uint32_t n) {
    int k = place(active);
    if (k >= 0)
        table[k].f.net_in += n;
}

void meter_net_out(uint32_t n) {
    int k = place(active);
    if (k >= 0)
        table[k].f.net_out += n;
}

void meter_heap(bool psram, int32_t n) {
    meter_where_t here = meter_where ? meter_where() : METER_CORE0;
    if (here == METER_INTERRUPT)
        return;
    int k = place(here == METER_CORE1 ? core1_id : active);
    if (k < 0)
        return;
    int32_t now = atomic_fetch_add(&table[k].heap[psram], n) + n;
    int32_t peak = atomic_load(&table[k].peak[psram]);
    while (now > peak && !atomic_compare_exchange_weak(&table[k].peak[psram], &peak, now))
        ;
}

meter_id_t meter_core1_line(void) {
    int k = place(active);
    if (k < 0)
        return 0;
    table[k].f.core1 = true;
    return active;
}

void meter_core1_is(meter_id_t line) {
    core1_id = line;
}

void meter_core1_start(void) {
    meter_core1_is(meter_core1_line());
}

void meter_core1_end(void) {
    core1_id = 0;
}

void meter_core1_sample(uint32_t us) {
    int k = place(core1_id);
    if (k >= 0)
        table[k].f.core1_ms += us / 1000;
}
