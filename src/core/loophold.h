// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Which part of the main loop holds it (docs/design/health.md §9.12). Everything on core 0 runs from
// one loop, a part after the other, so a part that takes long holds up all the others: SSH, the
// console, the network. The loop marks each part as it starts. A pass that took longer than
// LOOPHOLD_US is logged with the part that took most of it, and `health`'s load check warns for a
// while. The mark also survives a watchdog reset, so the next boot says which part held the loop.
//
// Pure C, host tested (tests/test_loophold.c); main.c has the clock and the register.

#ifndef SOS_LOOPHOLD_H
#define SOS_LOOPHOLD_H

#include <stdbool.h>
#include <stdint.h>

#define LOOPHOLD_US        2000000u     // a pass longer than this is logged
#define LOOPHOLD_QUIET_MIN 5u           // one line a part in this time; the next one has the count
#define LOOPHOLD_WARN_MIN  10u          // how long `health` warns after such a pass

// The parts, in the loop's order. The numbers are kept over a reset, after which another image may
// run (an update that failed its trial): never renumber or reuse one, only add at the end.
#define LOOPHOLD_PARTS(X) \
    X(START, "its start")   X(WIFI, "wifi")             X(WG, "wg")             X(SSHD_START, "sshd-start") \
    X(TIMESYNC_START, "timesync-start")                 X(SENSORS, "sensors")   X(HEALTH, "health") \
    X(RNGKEYS, "rngkeys")   X(UPDATE, "update")         X(GLITCHDET, "glitchdet") X(TIMESYNC, "timesync") \
    X(NTS, "nts")           X(TLS_TICK, "tls-tick")     X(CONSOLE, "console")   X(CONSOLE_HOLD, "console-hold") \
    X(USB_STATE, "usb-state") X(LOGIN, "login")         X(CHAT, "chat")         X(SSHD, "sshd") \
    X(HTTPD, "httpd")       X(LUA, "lua")               X(NATIVE, "native")     X(CARD_JOB, "card job") \
    X(CORE1, "core1")       X(CRON, "cron")             X(LOG, "log")           X(SDCARD, "sdcard") \
    X(LOGFILE, "logfile")   X(MEMHOLD, "memhold")       X(PWRBTN, "pwrbtn")     X(LED, "led") \
    X(RESTART, "restart")   X(SLEEP, "its sleep")

typedef enum {
#define LOOPHOLD_ENUM(id, name) LOOP_##id,
    LOOPHOLD_PARTS(LOOPHOLD_ENUM)
#undef LOOPHOLD_ENUM
    LOOP_PARTS
} loop_part_t;

// "?" for a number this image doesn't know.
const char *loophold_name(unsigned part);

// Reads, writes and syncs of the card that core 0 waited for (files/sdcard.c).
typedef struct {
    uint32_t calls, us, max_us;         // max_us: the longest of them
} loophold_card_t;

typedef struct {
    // This pass.
    uint8_t part, most_part;            // the part running, and the one that took longest so far
    bool expected, fault;               // the part running holds the loop on purpose; and met a fault
    uint32_t since_us;                  // when it began
    uint32_t most_us, held_us;          // the longest part, and all of them
    loophold_card_t part_card, card;    // the card's share of the part running, and of held_us
    // The last pass over the limit.
    uint8_t last_part;
    uint32_t last_ms, last_min;         // how long the pass was, and when (minutes since boot)
    uint32_t count;                     // since boot
    // The lines: when each part had its last, and the passes since that had none.
    uint64_t told;                      // a bit a part
    uint16_t told_min[LOOP_PARTS], untold[LOOP_PARTS];
} loophold_t;

extern loophold_t sos_loophold;

// A pass begins; then each part with loophold_mark(), and the end. `now_us` is the timer's low word.
void loophold_begin(loophold_t *h, uint32_t now_us);
void loophold_mark(loophold_t *h, loop_part_t part, uint32_t now_us);

// The part running holds the loop on purpose (`sd format`'s last step): its time doesn't count.
// On core 0 only; nothing outside a pass.
void loophold_expected(loophold_t *h);
// But something failed in it (a card that no longer answers): it counts after all, whichever came first.
void loophold_fault(loophold_t *h);

// A call to the card took `us`, in the part running. On core 0 only; between passes it doesn't count.
void loophold_card(loophold_t *h, uint32_t us);

// A pass ends: true when it was too long, which is then to be counted with loophold_line(). It runs
// every pass, so it asks for no minutes: they cost a 64-bit division.
bool loophold_end(loophold_t *h, uint32_t now_us);
// Count that pass, `now_min` minutes after boot. True, with the line to log, unless its part had one in
// the last LOOPHOLD_QUIET_MIN.
#define LOOPHOLD_LINE 160
bool loophold_line(loophold_t *h, uint32_t now_min, char line[LOOPHOLD_LINE]);

// Was there such a pass in the last LOOPHOLD_WARN_MIN minutes? *ago: how many ago.
bool loophold_recent(const loophold_t *h, uint32_t now_min, uint32_t *ago);

// The word kept over a reset, and the part in one; NULL if it isn't one.
#define LOOPHOLD_MAGIC      0x100f0000u
#define LOOPHOLD_WORD(part) (LOOPHOLD_MAGIC | (uint32_t)(part))
const char *loophold_kept(uint32_t word);

#endif
