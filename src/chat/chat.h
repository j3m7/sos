// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Messages between the people logged in: `wall` (to every other shell), `chat` (a room) and
// `who`. Pure C, host tested; the platform supplies the time through chat_hooks_t.
//
// Every live shell is registered as a peer. Posting a message only appends it to a small ring;
// each shell picks up what's new for it in chat_deliver(), called right after its shell_poll(),
// writing only what its channel takes without waiting. So a slow or stalled client can't hold
// up the sender or anyone else: it falls behind, and if the ring overtakes it, it's told how
// many messages it missed.
//
// The ring is heap (HEAP_CHAT, about 5.6 KB) only while chat is in use (#1059): taken at the
// first wall, chat join or script wall, given back by chat_poll() once nobody is in the room and
// no line waits to be posted: CHAT_KEEP_S after the last message, or CHAT_UNREAD_KEEP_S if a
// peer still hasn't had one meant for it (a locked console, a stalled client), whose missed
// count (static) then takes it over: "(N messages missed)" when it reads. If it can't be
// taken (the heap's reserve, core/heaptag.h), wall, chat and sos.wall refuse. The peer table
// stays static: every login is registered in it, and `who` must never fail for memory.
// Lifetime: pointers into the ring exist only inside chat.c's own calls, never across them.
// Callers (shells, SSH sessions, jobs, the Lua host) hold peers and copies, never a message,
// and chat.c runs on core 0's main loop only, so chat_poll() frees it with none outstanding.

#ifndef SOS_CHAT_H
#define SOS_CHAT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "shell/shell.h"

#ifndef CHAT_MAX_PEERS
#define CHAT_MAX_PEERS 4        // the console and SOS_SSH_MAX_SESSIONS (3) SSH sessions
#endif
#define CHAT_RING 16            // messages kept
#define CHAT_HISTORY 5          // chat lines shown on joining, while the ring is still held
#define CHAT_KEEP_S 60          // the ring is kept this long after the last message once
                                // nobody is in the room, then given back (history with it)
#define CHAT_UNREAD_KEEP_S 600  // ... or this long if someone hasn't had a message for it yet
                                // (a locked console): then it's counted as missed
#define CHAT_PER_SEC 10                 // wall and chat lines a peer may send each second (#538)
#define CHAT_WAIT_US 2000000    // longest a sender waits for a slow reader before overwriting
#define CHAT_NAME_MAX 47        // display name, including a "/<slot>" suffix
#define CHAT_FROM_MAX 47        // where a peer is connected from, e.g. "ssh 192.168.1.20"
#define CHAT_STAMP_MAX 21       // "14:03 CET" (a zone's abbreviation is up to 15), or "+1h02m"
                                // before the clock is set

typedef struct {
    uint64_t (*now_us)(void);                   // monotonic time, for `who`
    void (*stamp)(char *buf, size_t len);       // the time to show on a message
    unsigned per_sec;                           // lines a peer may send a second; 0: CHAT_PER_SEC
} chat_hooks_t;

#if SOS_HAVE_CHAT
void chat_init(const chat_hooks_t *hooks);

// A shell has started (after shell_init): `slot` is shown by `who` (0 = console, SSH sessions
// from 1), `name` is who it is (a key comment; filtered for the terminal and shortened; messages
// show it with the slot, "alice/2", #538), `from` where it's connected from.
// False if the table is full.
bool chat_register(shell_t *sh, unsigned slot, const char *name, const char *from);
// The shell's session has ended (call it next to shell_end), or its SSH connection dropped and
// it is being detached: leaves the room, announcing it, and drops the chat prompt if the shell
// is at it.
void chat_unregister(shell_t *sh);

// Print what's new for this shell, as much as its channel takes now. Call after shell_poll().
void chat_deliver(shell_t *sh);

// Gives the ring back CHAT_KEEP_S after the last message once nobody is in the room or waiting
// to post, or CHAT_UNREAD_KEEP_S if some peer hasn't had a message for it (that becomes its
// missed count); at once without a clock in chat_hooks_t. Every main-loop pass, outside any
// chat call; cheap when the ring isn't held.
void chat_poll(void);

// The commands; `args` is NULL without arguments (as shell_execute() splits them).
void chat_cmd_wall(shell_t *sh, char *args);
void chat_cmd_chat(shell_t *sh, char *args);
void chat_cmd_who(shell_t *sh, char *args);

// For tests: the peer's display name, or NULL if not registered.
const char *chat_name(const shell_t *sh);

// A wall from something that isn't a shell (a Lua script): `name` is shown as the sender. It's
// posted at once or not at all: -1 if the ring is full of messages someone hasn't had yet (try
// again shortly), -2 if there's no memory for the ring (chat_poll()), else the number of shells
// it goes to (0: nobody is logged in; nothing posted).
int chat_wall_from(const char *name, const char *text);

// Who is logged in, as `who` lists them (in slot order), into out (at most max); returns the
// number written.
typedef struct {
    unsigned slot;
    char name[CHAT_NAME_MAX + 1];
    char from[CHAT_FROM_MAX + 1];
    uint32_t since_s;           // logged in this long
    bool in_chat;
} chat_peer_t;
unsigned chat_peers(chat_peer_t *out, unsigned max);
#else
// No chat in this image (SOS_FEATURE_CHAT off): what the shells and SSH sessions call does
// nothing (docs/design/build-features.md §4.4). The commands and sos.who/sos.wall aren't built.
static inline void chat_init(const chat_hooks_t *hooks) { (void)hooks; }
static inline bool chat_register(shell_t *sh, unsigned slot, const char *name, const char *from) {
    (void)sh, (void)slot, (void)name, (void)from;
    return true;
}
static inline void chat_unregister(shell_t *sh) { (void)sh; }
static inline void chat_deliver(shell_t *sh) { (void)sh; }
static inline void chat_poll(void) {}
static inline const char *chat_name(const shell_t *sh) { (void)sh; return NULL; }
#endif

#endif
