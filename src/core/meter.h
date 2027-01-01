// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#ifndef SOS_METER_H
#define SOS_METER_H

#include <stdbool.h>
#include <stdint.h>

// What a `time <line>` used (#1014 to #1016). The shell takes a meter for the line and enters it around the
// line's own code: its start, its steps, its keys and answers, wherever the line runs (the
// foreground, a background entry, a detached shell). What runs outside that isn't counted.
//
// Meters live in a small table, never on the heap, and are known by a number: 0 is none, and a
// number kept after its meter was dropped finds nothing, though the place has a new owner. So
// nothing here can dangle, whoever still holds a number: core 1's task, the timer's interrupt.
// With the table full a line has no meter and shows its elapsed time only.
//
// Core 0 only, the main loop, but for meter_core1_sample(), which its timer interrupt calls.
// Pure C; the caller gives the time.
#define METERS 4

typedef uint8_t meter_id_t;

// What a program that is over used of its memory at most, in bytes (native/run.h's native_used_t).
typedef struct {
    char name[24];
    uint32_t most, given;
    uint32_t heap, blocks, stack;       // 0: not known
    bool at_least;                      // `stack` may have been deeper
    uint32_t refused;                   // what it would have had to have for the most it was refused; 0: nothing was; UINT32_MAX: too much
} meter_memory_t;

typedef struct {
    uint64_t cpu_us;            // core 0, inside the line's code (interrupts during it included)
    bool core1;                 // it started a task on core 1
    uint32_t core1_ms;          // that task's busy time, by the sampler
    uint64_t card_read, card_written;   // sectors the card moved while core 0 was in its code
    uint64_t net_in, net_out;   // bytes its connections took and queued (tls/tls.c)
    uint32_t heap_peak[2];      // the most the heap grew by what it allocated and freed: SRAM, PSRAM
    meter_memory_t memory;      // of the program or script of the line that used most; `most` 0: none said
} meter_figures_t;

meter_id_t meter_take(void);                    // 0: the table is full
void meter_drop(meter_id_t *id);                // gives it back and sets *id to 0; 0 is fine
// The line's code begins and ends: `was` is what meter_enter() returned. Entering 0 changes
// nothing, so what a line runs inside its step (a script's lines) counts as the line's.
meter_id_t meter_enter(meter_id_t id, uint64_t now_us);
void meter_leave(meter_id_t was, uint64_t now_us);
// The figures so far, the present call's part included. False for a number with no meter.
bool meter_read(meter_id_t id, uint64_t now_us, meter_figures_t *out);
unsigned meter_in_use(void);
// A program of that line has ended. The line keeps the one that used most.
void meter_memory(meter_id_t id, const meter_memory_t *m);

// Core 1's runner (core/core1.c): a task starts, for the meter entered now if any; and is over.
// meter_core1_start() for a program that may take turns with another (core/core1_places.h) in two: core 0 says that the
// line has something on core 1, and gets its number; core 1 says whose time it is from now on.
void meter_core1_start(void);
meter_id_t meter_core1_line(void);
void meter_core1_is(meter_id_t line);
void meter_core1_end(void);
// The sampler (main.c): core 1 has been busy for `us` more.
void meter_core1_sample(uint32_t us);

// Bytes a connection took from, or queued for, its peer: for the meter entered now, if any.
void meter_net_in(uint32_t n);
void meter_net_out(uint32_t n);

// core/heaptag.c, on either core: a block taken (n > 0) or freed. For the meter entered now, or on
// core 1 for the line that started its task; an interrupt's are nobody's. Blocks don't know their
// owner, so one the line frees counts as less though another took it, and one of the line's freed
// outside its code stays counted. The file system's blocks (HEAP_EXT4) aren't told here at all.
void meter_heap(bool psram, int32_t n);
// Who runs here (main.c; always core 0 in a host build without one).
typedef enum { METER_CORE0, METER_CORE1, METER_INTERRUPT } meter_where_t;
meter_where_t meter_where(void);

// The card's sector counts since boot, for the difference across the line's code (main.c; none in
// a host build without one). False while they can't be told apart: a card job on core 1 moves
// sectors too, and holds the card, so no line's own code does.
bool meter_card_sectors(uint32_t *read, uint32_t *written);

#endif
