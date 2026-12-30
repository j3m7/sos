// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// An installed image's trial (docs/design/ota.md §6): when it is kept, when it is given up, and the
// record of what became of it, which the image it goes back to reads. Pure, host tested.

#ifndef SOS_UPDTRIAL_H
#define SOS_UPDTRIAL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define UPDTRIAL_KEEP_MS     60000u     // not kept by itself before this
#define UPDTRIAL_DEADLINE_MS 300000u    // given up at this

// What the board says of itself, in the main loop.
typedef struct {
    uint64_t up_ms;                     // since the main loop started
    bool health_ok;                     // the boot's checks are done, and passed
    bool config_ok;                     // the configuration loaded
    bool network_ok;                    // so did the network record, if there was one
    bool wifi_wanted, wifi_joined;      // a network is set up; joined
    bool ssh_wanted, ssh_listening;     // someone could log in over SSH; sshd listens
} updtrial_state_t;

// wifi_wanted and wifi_joined, from what there is. With the board's own network beside a joined one
// (both) it must join again if it was joined before the update, or root may have lost their way to it;
// a board that wasn't, one in the field, keeps the update with its own alone.
void updtrial_wifi(updtrial_state_t *s, bool both, bool had, bool saved, bool own, bool joined, bool any);

typedef enum {
    UPDTRIAL_WAIT,
    UPDTRIAL_KEEP,
    UPDTRIAL_GIVE_UP,
} updtrial_verdict_t;
updtrial_verdict_t updtrial_judge(const updtrial_state_t *s);
// What it still waits for, for `update` and the record: the first that isn't so. NULL: nothing.
const char *updtrial_waits_for(const updtrial_state_t *s);

// The record: one per install, in a sector of its own.
typedef enum {
    UPDTRIAL_NONE,                      // none, or not readable
    UPDTRIAL_STARTED,                   // written before the restart into the image
    UPDTRIAL_KEPT,
    UPDTRIAL_GIVEN_UP,                  // at the deadline; `reason` says what was missing
} updtrial_outcome_t;

#define UPDTRIAL_HAD_CONFIG 1u          // a configuration, stored
#define UPDTRIAL_HAD_WIFI   2u          // a network in it; beside its own network: joined
#define UPDTRIAL_HAD_SSH    4u          // someone who could log in
#define UPDTRIAL_HAD_NETWORK 8u         // a network record that could be used: filter, tunnel
#define UPDTRIAL_HAD_UNREAD 16u         // settings that it couldn't read either

typedef struct {
    updtrial_outcome_t outcome;
    uint8_t slot;                       // the image's: 0 is A, 1 is B
    bool reported;                      // the older image has logged it
    uint8_t had;                        // UPDTRIAL_HAD_*: what the image that started this one had.
                                        // One that finds less has lost it, and isn't well
    char version[48];
    char reason[48];                    // "" if none
} updtrial_record_t;

#define UPDTRIAL_RECORD_LEN 128u
void updtrial_encode(const updtrial_record_t *r, uint8_t out[UPDTRIAL_RECORD_LEN]);
// False, and *r all zero (UPDTRIAL_NONE), for anything that updtrial_encode() didn't write whole.
bool updtrial_decode(const uint8_t in[UPDTRIAL_RECORD_LEN], updtrial_record_t *r);

// Is it for the running image, in slot `running`, to say that an update was undone?
bool updtrial_undone(const updtrial_record_t *r, uint8_t running);

#endif
