// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "core/updtrial.h"

#include <string.h>

#include "core/config.h"

const char *updtrial_waits_for(const updtrial_state_t *s) {
    return !s->config_ok ? "the configuration"
         : !s->network_ok ? "the network settings"
         : !s->health_ok ? "the health checks"
         : s->wifi_wanted && !s->wifi_joined ? "Wi-Fi"
         : s->wifi_wanted && s->ssh_wanted && !s->ssh_listening ? "the SSH server" : NULL;
}

void updtrial_wifi(updtrial_state_t *s, bool both, bool had, bool saved, bool own, bool joined, bool any) {
    s->wifi_wanted = saved || own || had;
    s->wifi_joined = both && had ? joined : any;
}

updtrial_verdict_t updtrial_judge(const updtrial_state_t *s) {
    if (!updtrial_waits_for(s) && s->up_ms >= UPDTRIAL_KEEP_MS)
        return UPDTRIAL_KEEP;           // also at the deadline: a healthy image isn't thrown away
    return s->up_ms >= UPDTRIAL_DEADLINE_MS ? UPDTRIAL_GIVE_UP : UPDTRIAL_WAIT;
}

// "SUT1", outcome, slot, reported, had, version (48), reason (48), zeros, then the CRC-32 of all that.
enum { AT_OUTCOME = 4, AT_SLOT, AT_REPORTED, AT_HAD, AT_VERSION = 8, AT_REASON = 56, AT_CRC = 124 };
static const uint8_t magic[4] = {'S', 'U', 'T', '1'};

static void put_text(uint8_t *to, const char *from, size_t cap) {
    for (size_t i = 0; i + 1 < cap && from[i]; i++)
        to[i] = (uint8_t)from[i];
}

void updtrial_encode(const updtrial_record_t *r, uint8_t out[UPDTRIAL_RECORD_LEN]) {
    memset(out, 0, UPDTRIAL_RECORD_LEN);
    memcpy(out, magic, sizeof(magic));
    out[AT_OUTCOME] = (uint8_t)r->outcome;
    out[AT_SLOT] = r->slot;
    out[AT_REPORTED] = r->reported;
    out[AT_HAD] = r->had;
    put_text(out + AT_VERSION, r->version, sizeof(r->version));
    put_text(out + AT_REASON, r->reason, sizeof(r->reason));
    uint32_t crc = config_crc32(out, AT_CRC);
    for (unsigned i = 0; i < 4; i++)
        out[AT_CRC + i] = (uint8_t)(crc >> 8 * i);
}

bool updtrial_decode(const uint8_t in[UPDTRIAL_RECORD_LEN], updtrial_record_t *r) {
    memset(r, 0, sizeof(*r));
    uint32_t crc = 0;
    for (unsigned i = 0; i < 4; i++)
        crc |= (uint32_t)in[AT_CRC + i] << 8 * i;
    if (memcmp(in, magic, sizeof(magic)) != 0 || crc != config_crc32(in, AT_CRC) ||
        in[AT_OUTCOME] == UPDTRIAL_NONE || in[AT_OUTCOME] > UPDTRIAL_GIVEN_UP || in[AT_SLOT] > 1)
        return false;
    r->outcome = (updtrial_outcome_t)in[AT_OUTCOME];
    r->slot = in[AT_SLOT];
    r->reported = in[AT_REPORTED] != 0;
    r->had = in[AT_HAD];
    memcpy(r->version, in + AT_VERSION, sizeof(r->version) - 1);
    memcpy(r->reason, in + AT_REASON, sizeof(r->reason) - 1);
    return true;
}

bool updtrial_undone(const updtrial_record_t *r, uint8_t running) {
    return (r->outcome == UPDTRIAL_STARTED || r->outcome == UPDTRIAL_GIVEN_UP) && !r->reported &&
           r->slot != running;
}
