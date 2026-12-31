// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// wall, chat and who (see chat.h). Depends only on the shell, termtext and the C library, so it
// builds on the host for unit tests.

#include "chat/chat.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "core/heaptag.h"
#include "core/loopwake.h"
#include "shell/charwidth.h"
#include "shell/termtext.h"
#include "ssh/sshd.h"

enum { MSG_WALL, MSG_CHAT, MSG_JOIN, MSG_LEAVE };

typedef struct {
    uint32_t seq;                       // 0 = empty
    uint32_t from;                      // sender's peer id (never delivered back to it)
    uint8_t kind;
    uint64_t posted_us;
    char stamp[CHAT_STAMP_MAX + 1];
    char name[CHAT_NAME_MAX + 1];       // copied: the sender may be gone when it's delivered
    int slot;                           // the sender's slot (-1: a script), always shown (#538)
    char text[SHELL_LINE_MAX + 1];
} msg_t;

typedef struct {
    shell_t *sh;                        // NULL = free entry
    uint32_t id;                        // unique per registration
    unsigned slot;
    char name[CHAT_NAME_MAX + 1];
    char from[CHAT_FROM_MAX + 1];
    uint64_t since_us;
    bool in_room;
    uint32_t room_since;                // first message seq of this stay in the room
    uint32_t next;                      // seq of the next message to look at
    uint32_t missed;                    // messages for it the ring overwrote before delivery
    // At most CHAT_PER_SEC lines a second (#538): this second's start and count.
    uint64_t quota_since_us;
    unsigned quota_count;
} peer_t;

// A wall or chat line waiting for room in the ring: its job's own (wait_for_room()), heap.
typedef struct {
    uint8_t kind;
    char text[];
} waiting_t;

static const chat_hooks_t *hooks;
static peer_t peers[CHAT_MAX_PEERS];
// The ring: heap (HEAP_CHAT) only while chat is in use (#1059), NULL otherwise. Taken by
// ring_take() before the first post; given back by chat_poll(). Pointers into it
// never outlive the call that made them (see chat.h).
static msg_t *ring;
static bool idle;                       // nothing has held the ring (ring_held()) or been posted
static uint64_t idle_since_us;          // since this
static uint32_t head = 1;               // seq of the next message posted
static uint32_t next_id = 1;

void chat_init(const chat_hooks_t *h) {
    hooks = h;
    memset(peers, 0, sizeof(peers));
    heap_release(HEAP_CHAT, ring);
    ring = NULL;
    idle = false;
    head = 1;
    next_id = 1;
}

static uint64_t now_us(void) {
    return hooks && hooks->now_us ? hooks->now_us() : 0;
}

static peer_t *find(const shell_t *sh) {
    for (unsigned i = 0; i < CHAT_MAX_PEERS; i++)
        if (sh && peers[i].sh == sh)
            return &peers[i];
    return NULL;
}

const char *chat_name(const shell_t *sh) {
    peer_t *p = find(sh);
    return p ? p->name : NULL;
}

void chat_who(const shell_t *sh, char *out, size_t len) {
    const peer_t *p = find(sh);
    if (!p)
        snprintf(out, len, "%s", "");
    else if (p->slot > 0)
        snprintf(out, len, "%s/%u", p->name, p->slot);
    else
        snprintf(out, len, "%s", p->name);
}

// Outside text (a key comment, typed text) made safe for every terminal it's shown on, on one
// line, cut to at most `max` bytes without splitting a UTF-8 character.
static void clean(char *out, size_t max, const char *in) {
    char buf[SHELL_LINE_MAX + 8];       // termtext_filter() + termtext_flush() add up to 6
    size_t len = strlen(in);
    if (len > SHELL_LINE_MAX)
        len = SHELL_LINE_MAX;
    termtext_t t = TERMTEXT_INIT;
    size_t n = termtext_filter(&t, (const uint8_t *)in, len, buf);
    n += termtext_flush(&t, buf + n);
    for (size_t i = 0; i < n; i++)
        if (buf[i] == '\n' || buf[i] == '\t')
            buf[i] = ' ';
    if (n > max) {
        n = max;
        while (n > 0 && ((unsigned char)buf[n] & 0xc0) == 0x80)    // inside a character
            n--;
    }
    memcpy(out, buf, n);
    out[n] = '\0';
}

// --- the ring ------------------------------------------------------------------------------

static bool for_peer(const msg_t *m, const peer_t *p) {
    if (m->from == p->id)
        return false;
    if (m->kind == MSG_WALL)
        return true;
    return p->in_room && m->seq >= p->room_since;
}

// The ring, taken from the heap if it isn't held: false if there's no room for it (the heap's
// reserve rules, core/heaptag.h's heap_alloc_or_reclaim()). Before anything is posted: wall, chat,
// a script's wall and one that has waited refuse on false; a leave or a chat line comes only from a
// peer in the room, which holds the ring (ring_held()).
static bool ring_take(void) {
    idle = false;
    if (ring)
        return true;
    // Bulk (docs/design/psram.md §5): typed messages, read and written only on core 0's main loop
    // (the shells' commands and delivery, chat_poll(), a script's sos.wall served by script_host.c),
    // never by core 1 or an interrupt handler. Without room in the pool it falls back as
    // heap_alloc_or_reclaim() did, so a board without PSRAM behaves as before.
    ring = heap_alloc_or_reclaim_in(HEAP_CHAT, HEAP_BULK, CHAT_RING * sizeof(msg_t));
    if (!ring)
        return false;
    memset(ring, 0, CHAT_RING * sizeof(msg_t));         // seq 0: empty
    for (unsigned i = 0; i < CHAT_MAX_PEERS; i++)       // nothing before it was for anyone
        peers[i].next = head;                           // (pending())
    return true;
}

// A message in the ring for this peer that it hasn't had. Those not for it (a room it isn't in)
// don't count. At most CHAT_RING looked at: post() moves a peer past what it overwrites.
static bool pending(const peer_t *p) {
    for (uint32_t s = p->next; s != head; s++)
        if (ring[s % CHAT_RING].seq == s && for_peer(&ring[s % CHAT_RING], p))
            return true;
    return false;
}

// The ring can't go, however long that lasts: someone is in the room, or hasn't had a message
// meant for it, or hasn't been told what it missed. A locked console (no
// delivery) or a client that has stopped reading holds it so until it reads (chat.h).
static bool ring_held(void) {
    for (unsigned i = 0; i < CHAT_MAX_PEERS; i++) {
        const peer_t *p = &peers[i];
        if (p->sh && (p->in_room || p->missed || pending(p)))
            return true;
    }
    return false;
}

void chat_poll(void) {
    if (!ring)
        return;
    if (ring_held()) {
        idle = false;
        return;
    }
    bool clock = hooks && hooks->now_us;    // without one: given back at once
    if (clock && !idle) {
        idle = true;
        idle_since_us = now_us();
    }
    if (clock && now_us() - idle_since_us < (uint64_t)CHAT_KEEP_S * 1000000u) {
        // The hook's clock is the loop's (time_us_64()).
        loop_due(idle_since_us + (uint64_t)CHAT_KEEP_S * 1000000u);
        return;
    }
    heap_release(HEAP_CHAT, ring);      // no pointer into it is held between calls (chat.h)
    ring = NULL;
    idle = false;
}

// `from`: the sender's peer id, 0 for a script; `slot` -1 then. `name` is clean()'s.
// The ring is held: ring_take() said so, or the sender is in the room (ring_held()).
static void post(uint32_t from, int slot, const char *name, int kind, const char *text) {
    assert(ring);                       // a caller that breaks the rule above
    if (!ring && !ring_take())
        return;                         // (release builds) nothing to post into
    idle = false;                       // the keep counts from the last message
    msg_t *m = &ring[head % CHAT_RING];
    if (m->seq) {               // overwriting: whoever hadn't got it yet has missed it
        for (unsigned i = 0; i < CHAT_MAX_PEERS; i++) {
            peer_t *p = &peers[i];
            if (p->sh && p->next <= m->seq) {
                if (for_peer(m, p))
                    p->missed++;
                p->next = m->seq + 1;
            }
        }
    }
    m->seq = head++;
    m->from = from;
    m->kind = (uint8_t)kind;
    m->posted_us = now_us();
    m->stamp[0] = '\0';
    if (hooks && hooks->stamp)
        hooks->stamp(m->stamp, sizeof(m->stamp));
    snprintf(m->name, sizeof(m->name), "%s", name);
    m->slot = slot;
    clean(m->text, SHELL_LINE_MAX, text ? text : "");
    loop_wake(WAKE_LOOP);               // every other shell delivers it in the next pass
}

static void post_as(const peer_t *p, int kind, const char *text) {
    post(p->id, (int)p->slot, p->name, kind, text);
}

// Posting now would overwrite a message that someone hasn't had yet, and that message is recent.
// Then wall and chat wait (as a job, so the sender's further input waits too): a pasted burst
// reaches everyone who keeps up, and a stalled client holds the sender back for at most
// CHAT_WAIT_US.
static bool ring_full(void) {
    if (!ring || !hooks || !hooks->now_us)  // nothing posted to wait for, or no clock to time
        return false;                       // out with: never wait
    const msg_t *m = &ring[head % CHAT_RING];
    if (!m->seq || now_us() - m->posted_us >= CHAT_WAIT_US)
        return false;
    for (unsigned i = 0; i < CHAT_MAX_PEERS; i++) {
        const peer_t *p = &peers[i];
        if (p->sh && p->next <= m->seq && for_peer(m, p))
            return true;
    }
    return false;
}

// The sender as shown: its name and slot ("alice/2"), so two names that look alike (or the same
// name twice) are told apart; a script's wall has no slot (#538).
static void who_of(const msg_t *m, char *out, size_t len) {
    if (m->slot >= 0)
        snprintf(out, len, "%s/%d", m->name, m->slot);
    else
        snprintf(out, len, "%s", m->name);
}

#define LINE_MAX_BYTES (CHAT_STAMP_MAX + CHAT_NAME_MAX + SHELL_LINE_MAX + 40)
static int format(const msg_t *m, char *buf, size_t len) {
    char who[CHAT_NAME_MAX + 8];
    who_of(m, who, sizeof(who));
    switch (m->kind) {
    case MSG_WALL:
        return snprintf(buf, len, "[wall %s %s] %s\n", m->stamp, who, m->text);
    case MSG_CHAT:
        return snprintf(buf, len, "[%s] %s: %s\n", m->stamp, who, m->text);
    case MSG_JOIN:
        return snprintf(buf, len, "-- %s %s joined the chat\n", m->stamp, who);
    default:
        return snprintf(buf, len, "-- %s %s left the chat\n", m->stamp, who);
    }
}

// A message's rows as the receiver's terminal will show them: broken before the last column,
// each row after the first starting with two spaces, so no row the sender filled can look like a
// message of its own ("[wall ...") (#538). n bytes of `in` (one line, ending in '\n') into out;
// its length. Widths are the shell's (charwidth()); a byte that isn't UTF-8 counts one column, and
// a character with U+FE0F behind it two: many terminals draw it as an emoji.
static size_t wrap(const char *in, size_t n, char *out, size_t cap, unsigned width) {
    unsigned cols = width > 4 ? width - 1 : 79;    // one column spare: no wrap at the edge
    size_t o = 0;
    unsigned col = 0;
    for (size_t i = 0; i < n && o + 8 < cap;) {
        unsigned char c = (unsigned char)in[i];
        if (c == '\n') {
            out[o++] = '\n';
            i++;
            col = 0;
            continue;
        }
        size_t len = c < 0x80 ? 1 : c >= 0xf0 ? 4 : c >= 0xe0 ? 3 : c >= 0xc0 ? 2 : 1;
        if (i + len > n)
            len = n - i;
        uint32_t cp = c;
        if (len == 2)
            cp = (uint32_t)(c & 0x1f) << 6 | ((unsigned char)in[i + 1] & 0x3f);
        else if (len == 3)
            cp = (uint32_t)(c & 0x0f) << 12 | (uint32_t)((unsigned char)in[i + 1] & 0x3f) << 6 |
                 ((unsigned char)in[i + 2] & 0x3f);
        else if (len == 4)
            cp = (uint32_t)(c & 0x07) << 18 | (uint32_t)((unsigned char)in[i + 1] & 0x3f) << 12 |
                 (uint32_t)((unsigned char)in[i + 2] & 0x3f) << 6 | ((unsigned char)in[i + 3] & 0x3f);
        int w = charwidth(cp);
        unsigned cw = w > 0 ? (unsigned)w : 0;
        if (cw < 2 && n - i >= len + 3 && !memcmp(in + i + len, "\xef\xb8\x8f", 3))
            cw = 2;
        if (col + cw > cols && col > 2) {           // the next row, behind two spaces
            out[o++] = '\n';
            out[o++] = ' ';
            out[o++] = ' ';
            col = 2;
        }
        memcpy(out + o, in + i, len);
        o += len;
        i += len;
        col += cw;
    }
    return o;
}

#define ROWS_MAX (2 * LINE_MAX_BYTES)       // a message in rows (3 bytes more each)
// The message as a terminal `width` columns wide shows it, into rows[ROWS_MAX]; its length.
static size_t rows_of(const msg_t *m, char *rows, unsigned width) {
    char buf[LINE_MAX_BYTES];
    int n = format(m, buf, sizeof(buf));
    if (n < 0)
        n = 0;
    if ((size_t)n >= sizeof(buf))
        n = sizeof(buf) - 1;
    return wrap(buf, (size_t)n, rows, ROWS_MAX, width);
}

// Output room needed besides the message: clearing the line, then redrawing the prompt and
// what's typed, with some slack for newline translation (and a wrapped line's cursor moves).
static int redraw_cost(const shell_t *sh) {
    char own[SHELL_PROMPT_MAX];
    const char *prompt = sh->ask.fn ? sh->ask.prompt : shell_prompt(sh, own);
    return 4 + (int)strlen(prompt ? prompt : "") + (int)sh->le.len + 8;
}

void chat_deliver(shell_t *sh) {
    peer_t *p = find(sh);
    if (!p || (!p->missed && p->next == head))
        return;
    if (!ring)                  // given back: nothing in it was for this peer (ring_held())
        p->next = head;
    if (shell_screen_held(sh))  // a full-screen program owns the screen, or `| more` is
        return;                 // capturing a command's output: messages wait
    char rows[ROWS_MAX];
    unsigned width = shell_width(sh);
    // Of the terminal itself, where it goes: not of the file or the pipe a running job writes to.
    int space = shell_message_space(sh) - redraw_cost(sh);
    bool hidden = false;

    if (p->missed) {
        int n = snprintf(rows, sizeof(rows), "(%lu message%s missed)\n",
                         (unsigned long)p->missed, p->missed == 1 ? "" : "s");
        if (n + 1 > space)
            return;
        shell_hide_input(sh);
        hidden = true;
        shell_write(sh, rows, (size_t)n);
        space -= n + 1;
        p->missed = 0;
    }
    while (p->next != head) {
        const msg_t *m = &ring[p->next % CHAT_RING];
        if (!for_peer(m, p)) {
            p->next++;
            continue;
        }
        int n = (int)rows_of(m, rows, width);
        if (n + 1 > space)
            break;              // the rest on a later pass
        if (!hidden) {
            shell_hide_input(sh);
            hidden = true;
        }
        shell_write(sh, rows, (size_t)n);
        space -= n + 1;
        p->next++;
    }
    if (hidden)
        shell_show_input(sh);
}

// --- peers ---------------------------------------------------------------------------------

bool chat_register(shell_t *sh, unsigned slot, const char *name, const char *from) {
    peer_t *p = find(sh);
    if (p)
        chat_unregister(sh);
    for (unsigned i = 0; i < CHAT_MAX_PEERS && !p; i++)
        if (!peers[i].sh)
            p = &peers[i];
    if (!p)
        return false;
    memset(p, 0, sizeof(*p));
    p->id = next_id++;
    p->slot = slot;
    // Messages show the slot with the name (who_of()), so names may be alike (#538).
    clean(p->name, CHAT_NAME_MAX, name && *name ? name : "?");
    clean(p->from, CHAT_FROM_MAX, from ? from : "");
    p->since_us = now_us();
    p->next = head;
    p->sh = sh;
    return true;
}

static void leave_room(peer_t *p) {
    if (!p->in_room)
        return;
    p->in_room = false;
    post_as(p, MSG_LEAVE, NULL);
}

static void chat_line(shell_t *sh, char *line, void *arg);

void chat_unregister(shell_t *sh) {
    peer_t *p = find(sh);
    if (!p)
        return;
    // At the chat prompt: its question goes too, so the room alone doesn't make a dropped SSH
    // session worth keeping (ssh/detach.h). A session that has ended has no question left.
    shell_question_drop(sh, chat_line);     // here, or in a stopped background job
    leave_room(p);
    p->sh = NULL;
}

// --- commands ------------------------------------------------------------------------------

static void cmd_who_room(shell_t *sh, const peer_t *self) {
    shell_printf(sh, "in the chat: ");
    const char *sep = "";
    for (unsigned i = 0; i < CHAT_MAX_PEERS; i++) {
        const peer_t *p = &peers[i];
        if (p->sh && p->in_room) {
            shell_printf(sh, "%s%s%s", sep, p->name, p == self ? " (you)" : "");
            sep = ", ";
        }
    }
    shell_printf(sh, "\n");
}

static void send(shell_t *sh, peer_t *self, int kind, const char *text);

// The ring couldn't be taken from the heap (ring_take()).
static void no_memory(shell_t *sh, const char *cmd, const char *what) {
    shell_eprintf(sh, "%s: not enough free memory for the messages (%u KB); %s\n", cmd,
                  (unsigned)((CHAT_RING * sizeof(msg_t) + 1023) / 1024), what);
    shell_job_failed(sh);
}

void chat_cmd_wall(shell_t *sh, char *args) {
    peer_t *self = find(sh);
    if (!args) {
        shell_eprintf(sh, "usage: wall <message>\n");
        shell_job_misused(sh);
        return;
    }
    if (!self) {
        shell_eprintf(sh, "wall: this shell can't send messages\n");
        shell_job_failed(sh);
        return;
    }
    unsigned others = 0;
    for (unsigned i = 0; i < CHAT_MAX_PEERS; i++)
        if (peers[i].sh && &peers[i] != self)
            others++;
    if (!others) {
        shell_eprintf(sh, "wall: nobody else is logged in\n");
        shell_job_failed(sh);
        return;
    }
    if (!ring_take()) {
        no_memory(sh, "wall", "not sent");
        return;
    }
    send(sh, self, MSG_WALL, args);
}

// Tab at the chat prompt, on the last word: the room's commands, and the names of the others in
// the room. Names are already filtered for the terminal (clean()); one with a space can't be
// completed as a word and isn't offered (shell/complete.h).
static bool chat_complete(shell_t *sh, shell_value_fn fn, void *arg) {
    fn("/who", "list the room", arg);
    fn("/quit", "leave the chat", arg);
    for (unsigned i = 0; i < CHAT_MAX_PEERS; i++)
        if (peers[i].sh && peers[i].sh != sh && peers[i].in_room)
            fn(peers[i].name, NULL, arg);
    return false;
}

static void ask_again(shell_t *sh) {
    shell_ask_eof(sh, "chat> ", chat_line, NULL);
    shell_ask_complete_words(sh, chat_complete);
}

static void sent(shell_t *sh, peer_t *self, int kind, const char *text) {
    post_as(self, kind, text);
    if (kind == MSG_WALL) {
        unsigned others = 0;
        for (unsigned i = 0; i < CHAT_MAX_PEERS; i++)
            if (peers[i].sh && &peers[i] != self)
                others++;
        shell_eprintf(sh, "sent to %u shell%s\n", others, others == 1 ? "" : "s");
    } else {
        ask_again(sh);
    }
}

// Job: post the waiting message (`arg`, a waiting_t) once the ring has room. Ctrl-C (or the
// session ending) drops it, and in the chat also leaves the room.
static bool wait_for_room(shell_t *sh, void *arg, bool cancel) {
    waiting_t *w = arg;
    peer_t *self = find(sh);            // NULL: its session was dropped meanwhile
    if (!cancel && self && ring_full())
        return true;
    if (w->kind == MSG_WALL) {
        if (cancel || !self) {
            shell_eprintf(sh, "wall: not sent\n");
            shell_job_failed(sh);
        } else if (!ring_take()) {      // given back while this job was stopped
            no_memory(sh, "wall", "not sent");
        } else {
            sent(sh, self, MSG_WALL, w->text);
        }
    } else if (self && self->in_room) {
        if (cancel) {
            leave_room(self);
            shell_printf(sh, "(left the chat)\n");
        } else {
            sent(sh, self, MSG_CHAT, w->text);
        }
    } else {                            // registered anew meanwhile, or not at all: out of the room
        shell_eprintf(sh, "chat: not sent\n");
    }
    heap_release(HEAP_CHAT, w);
    return false;
}

// One more line from this peer within its CHAT_PER_SEC (#538).
static bool quota_take(peer_t *p) {
    uint64_t now = now_us();
    if (now - p->quota_since_us >= 1000000) {
        p->quota_since_us = now;
        p->quota_count = 0;
    }
    if (p->quota_count >= (hooks && hooks->per_sec ? hooks->per_sec : CHAT_PER_SEC))
        return false;
    p->quota_count++;
    return true;
}

static void send(shell_t *sh, peer_t *self, int kind, const char *text) {
    if (!quota_take(self)) {
        if (kind == MSG_WALL) {
            shell_eprintf(sh, "wall: more than %d messages a second; not sent\n", CHAT_PER_SEC);
            shell_job_failed(sh);
        } else {
            shell_eprintf(sh, "chat: more than %d lines a second; not sent\n", CHAT_PER_SEC);
            ask_again(sh);
        }
        return;
    }
    if (!ring_full()) {
        sent(sh, self, kind, text);
        return;
    }
    size_t n = strlen(text) + 1;
    waiting_t *w = heap_alloc_or_reclaim_in(HEAP_CHAT, HEAP_BULK, sizeof(*w) + n);
    if (!w) {
        shell_eprintf(sh, "%s: others are still reading, and there is no memory to wait; not sent\n",
                      kind == MSG_WALL ? "wall" : "chat");
        if (kind == MSG_WALL)
            shell_job_failed(sh);
        else
            ask_again(sh);
        return;
    }
    w->kind = (uint8_t)kind;
    memcpy(w->text, text, n);
    shell_run_job(sh, wait_for_room, w);
}

static void chat_line(shell_t *sh, char *line, void *arg) {
    (void)arg;
    peer_t *self = find(sh);
    if (!self || !self->in_room)
        return;
    // Trailing spaces go first, so "/quit " (as Tab completes it) is /quit.
    size_t len = line && line != SHELL_EOF ? strlen(line) : 0;
    while (len > 0 && line[len - 1] == ' ')
        line[--len] = '\0';
    if (!line || line == SHELL_EOF || !strcmp(line, "/quit")) {    // Ctrl-C, Ctrl-D, /quit
        leave_room(self);
        shell_printf(sh, "(left the chat)\n");
        return;
    }
    if (!strcmp(line, "/who")) {
        cmd_who_room(sh, self);
    } else if (line[0] == '/' && line[1] != '/') {
        shell_printf(sh, "chat: /who lists the room; /quit, Ctrl-C or Ctrl-D leaves; "
                         "start a line with // to send a /\n");
    } else if (strspn(line, " ") < len) {
        send(sh, self, MSG_CHAT, line[0] == '/' ? line + 1 : line);
        return;
    }
    ask_again(sh);
}

void chat_cmd_chat(shell_t *sh, char *args) {
    if (sh->job.chain) {        // a pipe's reader: refused before anyone is told of who can't stay
        shell_eprintf(sh, "chat: it asks for lines: not in a pipe\n");
        shell_job_failed(sh);
        return;
    }
    peer_t *self = find(sh);
    if (args) {
        shell_eprintf(sh, "usage: chat\n");
        shell_job_misused(sh);
        return;
    }
    if (!self) {
        shell_eprintf(sh, "chat: this shell can't join the chat\n");
        shell_job_failed(sh);
        return;
    }
    bool history = ring != NULL;        // given back: no lines kept to show (CHAT_KEEP_S)
    if (!ring_take()) {
        no_memory(sh, "chat", "can't join");
        return;
    }
    // The last few chat lines still in the ring.
    uint32_t first = head > CHAT_RING ? head - CHAT_RING : 1;
    unsigned shown = 0;
    uint32_t from_seq = head;
    while (history && from_seq > first && shown < CHAT_HISTORY) {
        from_seq--;
        if (ring[from_seq % CHAT_RING].kind == MSG_CHAT)
            shown++;
    }
    char rows[ROWS_MAX];
    for (uint32_t s = from_seq; s < head; s++) {
        const msg_t *m = &ring[s % CHAT_RING];
        if (m->seq == s && m->kind == MSG_CHAT)
            shell_write(sh, rows, rows_of(m, rows, shell_width(sh)));
    }
    self->in_room = true;
    self->room_since = head;
    post_as(self, MSG_JOIN, NULL);
    cmd_who_room(sh, self);
    shell_printf(sh, "(/who lists the room; /quit, Ctrl-C or Ctrl-D leaves)\n");
    ask_again(sh);
}

static void duration(char *buf, size_t len, uint64_t us) {
    uint64_t s = us / 1000000;
    if (s >= 86400)
        snprintf(buf, len, "%llud%02lluh", (unsigned long long)(s / 86400),
                 (unsigned long long)(s / 3600 % 24));
    else if (s >= 3600)
        snprintf(buf, len, "%lluh%02llum", (unsigned long long)(s / 3600),
                 (unsigned long long)(s / 60 % 60));
    else
        snprintf(buf, len, "%llum%02llus", (unsigned long long)(s / 60),
                 (unsigned long long)(s % 60));
}

bool chat_slot(const shell_t *sh, unsigned *slot) {
    for (unsigned i = 0; sh && i < CHAT_MAX_PEERS; i++)
        if (peers[i].sh == sh) {
            *slot = peers[i].slot;
            return true;
        }
    return false;
}

void chat_cmd_who(shell_t *sh, char *args) {
    (void)args;
    uint64_t now = now_us();
    for (unsigned slot = 0; slot <= 255; slot++) {     // in slot order
        for (unsigned i = 0; i < CHAT_MAX_PEERS; i++) {
            const peer_t *p = &peers[i];
            if (!p->sh || p->slot != slot)
                continue;
            char t[16];
            duration(t, sizeof(t), now - p->since_us);
            shell_printf(sh, "%c %u  %-24s %-24s %-4s %s\n", p->sh == sh ? '*' : ' ', p->slot,
                         p->name, p->from, p->in_room ? "chat" : "", t);
        }
    }
    sshd_who_detached(sh);              // detached SSH shells aren't in the table
}

int chat_wall_from(const char *name, const char *text) {
    unsigned shells = 0;
    for (unsigned i = 0; i < CHAT_MAX_PEERS; i++)
        if (peers[i].sh)
            shells++;
    if (!shells)
        return 0;
    if (ring_full())
        return -1;
    if (!ring_take())
        return -2;
    char sender[CHAT_NAME_MAX + 1];
    clean(sender, CHAT_NAME_MAX, name);
    post(0, -1, sender, MSG_WALL, text);
    return (int)shells;
}

unsigned chat_peers(chat_peer_t *out, unsigned max) {
    uint64_t now = now_us();
    unsigned n = 0;
    for (unsigned slot = 0; slot <= 255 && n < max; slot++) {
        for (unsigned i = 0; i < CHAT_MAX_PEERS && n < max; i++) {
            const peer_t *p = &peers[i];
            if (!p->sh || p->slot != slot)
                continue;
            chat_peer_t *o = &out[n++];
            o->slot = p->slot;
            // The same sizes, both terminated: copied whole (snprintf made GCC -O2 suspect a cut).
            _Static_assert(sizeof(o->name) == sizeof(p->name), "chat_peer_t.name");
            _Static_assert(sizeof(o->from) == sizeof(p->from), "chat_peer_t.from");
            memcpy(o->name, p->name, sizeof(o->name));
            memcpy(o->from, p->from, sizeof(o->from));
            o->since_s = (uint32_t)((now - p->since_us) / 1000000);
            o->in_chat = p->in_room;
        }
    }
    return n;
}
