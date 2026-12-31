// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/chat/chat.c: wall, chat and who between shells (with the real shell_core.c
// and termtext.c). Built twice: as on a Pico 2 W (no PSRAM pool) and, as test_chat_psram, over a
// pool (core/psheap.c over a buffer, docs/design/psram.md §7 phase 3), where the ring is
// HEAP_BULK's.

#include <stdint.h>
#include <stdlib.h>

#include "chat/chat.h"
#include "shell/complete.h"
#include "shell/shell.h"
#include "shell/words.h"
#include "shell/login.h"
#include "core/heap.h"
#include "core/heaptag.h"
#ifdef SOS_CHAT_PSRAM
#include "core/psheap.h"
#endif
#include "ssh/sshd.h"
#include "test.h"
#include "core/settings.h"
#include "stub_hostname.h"

// The settings can be saved (shell_dispatch() asks).
const char *settings_may_save(void) { return NULL; }

// --- fake channels ---------------------------------------------------------------------------

typedef struct {
    char in[1024];
    size_t in_len, in_pos;
    char out[16384];
    size_t out_len;
    int space;                  // what write_space() reports
} fake_t;

static int fake_read(void *ctx, char *buf, int len) {
    fake_t *f = ctx;
    size_t n = f->in_len - f->in_pos;
    if (n > (size_t)len)
        n = (size_t)len;
    memcpy(buf, f->in + f->in_pos, n);
    f->in_pos += n;
    return (int)n;
}

static void fake_write(void *ctx, const char *buf, int len) {
    fake_t *f = ctx;
    CHECK(f->out_len + (size_t)len < sizeof(f->out));
    if (f->out_len + (size_t)len >= sizeof(f->out))
        return;
    memcpy(f->out + f->out_len, buf, (size_t)len);
    f->out_len += (size_t)len;
    f->out[f->out_len] = '\0';
}

static int fake_space(void *ctx) {
    return ((fake_t *)ctx)->space;
}

static const shell_io_t io = {
    .name = "ssh", .read = fake_read, .write = fake_write, .crlf = false, .write_space = fake_space,
};

static const shell_cmd_t *const *cmd_tables;    // NULL but for the test with a pipe's reader
const shell_cmd_t *const *shell_command_tables(const shell_t *sh) {
    (void)sh;
    return cmd_tables;
}

complete_dir_t shell_list_dir(shell_t *s, const char *dir, complete_entry_fn fn, void *arg) {
    (void)s; (void)dir; (void)fn; (void)arg;
    return COMPLETE_DIR_NONE;
}

void shell_page(shell_t *sh, const char *name, char *text, size_t len) {
    (void)sh; (void)name; (void)len;
    heap_release(HEAP_EDIT, text);          // not under test here
}

bool shell_page_growing(shell_t *sh, const char *name, char *text, size_t len) {
    (void)sh; (void)name; (void)text; (void)len;
    return false;                           // not under test here: paged when the job ends
}

// The console's lock (login.c, not linked here): these shells are never locked.
bool login_gate(shell_t *s, const char *cmd) {
    (void)s;
    (void)cmd;
    return false;
}

// `who`'s detached SSH shells (sshd.c, not linked here): none.
static int who_detached_calls;
void sshd_who_detached(shell_t *s) {
    (void)s;
    who_detached_calls++;
}

static bool reader_step(shell_t *sh, void *arg, bool cancel) {
    (void)arg;
    char buf[64];
    return !cancel && shell_read_in(sh, buf, sizeof(buf)) != SHELL_IN_END;
}

// A file for `> f` that takes everything (files.c's, not linked here).
bool pipe_file_check(shell_t *s, const char *name, char *path, size_t size, uint32_t *card) {
    (void)s;
    snprintf(path, size, "%s", name);
    *card = 1;
    return true;
}
pipe_file_t *pipe_file_open(shell_t *s, const char *path, bool append, uint32_t card, const char **why) {
    (void)s; (void)path; (void)append; (void)card; (void)why;
    static int f;
    return (pipe_file_t *)(void *)&f;
}
const char *pipe_file_write(pipe_file_t *f, const char *buf, size_t len) {
    (void)f; (void)buf; (void)len;
    return NULL;
}
const char *pipe_file_close(pipe_file_t *f) {
    (void)f;
    return NULL;
}

static bool busy_step(shell_t *sh, void *arg, bool cancel) {
    (void)sh; (void)arg;
    return !cancel;
}

bool shell_execute(shell_t *sh, int argc, char **argv) {
    const char *cmd = argv[0];
    char *args = words_join(argc, argv);    // as shell.c passes it
    if (!strcmp(cmd, "wall"))
        chat_cmd_wall(sh, args);
    else if (!strcmp(cmd, "chat"))
        chat_cmd_chat(sh, args);
    else if (!strcmp(cmd, "who"))
        chat_cmd_who(sh, args);
    else if (!strcmp(cmd, "busy"))
        shell_run_job(sh, busy_step, NULL);
    else if (!strcmp(cmd, "reader"))
        shell_run_job(sh, reader_step, NULL);
    else
        shell_printf(sh, "<%s>\n", cmd);
    return true;
}

// The heap's free bytes as heap_alloc_reserved() sees them (core/heap.c's on the board, weak in
// heaptag.c): plenty, unless a test makes the ring's allocation fail.
static size_t fake_free = (size_t)1 << 30;
size_t heap_free(void) {
    return fake_free;
}


#define RING_BYTES (CHAT_RING * sizeof(char[300]))     // at least: 16 messages of 257+ bytes

#ifdef SOS_CHAT_PSRAM
#define POOL (256 * 1024)
static _Alignas(16) uint64_t region[POOL / sizeof(uint64_t)];

// Take all the pool will give, under HEAP_HEALTH; give it back with drain().
static void *fill[64];
static void fill_pool(void) {
    for (int i = 0; i < 64 && psheap_largest_free(); i++)
        fill[i] = heap_alloc_in(HEAP_HEALTH, HEAP_BULK, psheap_largest_free());
    CHECK_EQ(psheap_largest_free(), 0);
}

static void drain(void) {
    for (int i = 0; i < 64; i++) {
        heap_release(HEAP_HEALTH, fill[i]);
        fill[i] = NULL;
    }
}
#endif

// Only SRAM for the ring, as on a Pico 2 W: the pool, if any, is filled until setup().
static void sram_only(void) {
#ifdef SOS_CHAT_PSRAM
    fill_pool();
#endif
}

static uint64_t fake_now;
static unsigned stamps;
static uint64_t now_us(void) { return fake_now; }
static void stamp(char *buf, size_t len) { snprintf(buf, len, "t%u", ++stamps); }
// per_sec: high, so the ring's own tests can send bursts; the quota's test sets 0 (the default).
static chat_hooks_t hooks = { now_us, stamp, 1000 };

#define N 4
static fake_t fk[N];
static shell_t sh[N];

static void setup(void) {
    chat_init(&hooks);
#ifdef SOS_CHAT_PSRAM
    drain();
#endif
    CHECK_EQ(heap_tag_used(HEAP_CHAT), 0);      // chat_init() gives a held ring back
    fake_free = (size_t)1 << 30;
    stamps = 0;
    fake_now = 0;
    for (int i = 0; i < N; i++) {
        memset(&fk[i], 0, sizeof(fk[i]));
        fk[i].space = 4096;
        shell_init(&sh[i], &io, &fk[i]);
    }
}

static void clear(int i) {
    fk[i].out_len = 0;
    fk[i].out[0] = '\0';
}

// Type into shell i (processed on the next pass).
static void type(int i, const char *s) {
    size_t n = strlen(s);
    memcpy(fk[i].in + fk[i].in_len, s, n);
    fk[i].in_len += n;
}

static void pass(void);

// Passes until shell i is running a job (waiting for room), at most 20: the shell runs a few
// typed lines a pass (#536), so a paste of walls takes several.
static void pass_until_waiting(int i) {
    for (int k = 0; k < 20 && !shell_job_running(&sh[i]); k++)
        pass();
}

// A main-loop pass: every shell's input, then delivery to every shell. (On the device each
// shell's delivery follows its own poll, so a shell polled earlier gets it on the next pass.)
static void pass(void) {
    for (int i = 0; i < N; i++)
        shell_poll(&sh[i]);
    for (int i = 0; i < N; i++)
        chat_deliver(&sh[i]);
    chat_poll();
}

// Is shell i's line being typed exactly `s`? (The buffer isn't terminated.)
static bool line_is(int i, const char *s) {
    return sh[i].le.len == strlen(s) && !memcmp(sh[i].le.text, s, sh[i].le.len);
}

static bool has(int i, const char *s) {
    return strstr(fk[i].out, s) != NULL;
}

static int count(int i, const char *s) {
    int c = 0;
    for (const char *p = fk[i].out; (p = strstr(p, s)); p++)
        c++;
    return c;
}

// --- tests -----------------------------------------------------------------------------------

TEST(wall_reaches_everyone_else) {
    setup();
    CHECK(chat_register(&sh[0], 0, "console", "console"));
    CHECK(chat_register(&sh[1], 1, "alice@laptop", "ssh 10.0.0.2"));
    CHECK(chat_register(&sh[2], 2, "bob", "ssh 10.0.0.3"));
    for (int i = 0; i < N; i++)
        clear(i);
    type(1, "wall hello there\r");
    pass();
    CHECK(has(1, "sent to 2 shells"));
    CHECK(!has(1, "[wall"));
    CHECK(has(0, "[wall t1 alice@laptop/1] hello there\n"));
    CHECK(has(2, "[wall t1 alice@laptop/1] hello there\n"));
    CHECK_EQ(fk[3].out_len, 0);                 // not registered
    // Delivered once only.
    clear(0);
    pass();
    CHECK_EQ(fk[0].out_len, 0);
    // The prompt is redrawn after the message, with what was being typed.
    clear(2);
    type(2, "ls /fo");
    pass();
    type(0, "wall again\r");
    pass();
    CHECK(has(2, "\r\x1b[K[wall t2 console/0] again\nsos> ls /fo"));
}

TEST(wall_alone_and_usage) {
    setup();
    chat_register(&sh[0], 0, "console", "console");
    clear(0);
    type(0, "wall hi\r");
    pass();
    CHECK(has(0, "nobody else is logged in"));
    type(0, "wall\r");
    pass();
    CHECK(has(0, "usage: wall"));
    type(3, "wall hi\r");                       // unregistered shell
    pass();
    CHECK(has(3, "can't send"));
}

TEST(wall_from_a_script) {
    setup();
    CHECK_EQ(chat_wall_from("/autorun.lua", "nobody here"), 0);   // nobody: nothing posted
    chat_register(&sh[0], 0, "console", "console");
    chat_register(&sh[1], 1, "alice", "ssh 10.0.0.2");
    for (int i = 0; i < N; i++)
        clear(i);
    CHECK_EQ(chat_wall_from("/autorun.lua", "disk \x1b[2Jalmost full"), 2);
    pass();
    CHECK(has(0, "[wall t1 /autorun.lua] disk .[2Jalmost full\n"));   // filtered like any wall
    CHECK(has(1, "[wall t1 /autorun.lua] disk .[2Jalmost full\n"));
    CHECK(!has(0, "nobody here"));
    // A stalled reader: once the ring is full of what it hasn't had, a script's wall is refused
    // (-1) instead of waiting; after CHAT_WAIT_US it goes through, overwriting.
    fk[1].space = 0;
    for (int k = 0; k < CHAT_RING; k++)
        CHECK_EQ(chat_wall_from("lua -e", "more"), 2);
    CHECK_EQ(chat_wall_from("lua -e", "one too many"), -1);
    fake_now += CHAT_WAIT_US;
    CHECK_EQ(chat_wall_from("lua -e", "now"), 2);
}

// The ring is heap only while chat is in use (#1059): taken at the first wall, kept while
// someone hasn't had a message, given back CHAT_KEEP_S after that.
TEST(ring_taken_while_in_use_and_given_back) {
    setup();
    chat_register(&sh[0], 0, "console", "console");
    chat_register(&sh[1], 1, "alice", "a");
    pass();
    CHECK_EQ(heap_tag_used(HEAP_CHAT), 0);      // logins and who take nothing
    type(1, "who\r");
    pass();
    CHECK_EQ(heap_tag_used(HEAP_CHAT), 0);
    type(1, "wall hi\r");
    pass();
    CHECK(heap_tag_used(HEAP_CHAT) >= RING_BYTES);
    CHECK(has(0, "[wall t1 alice/1] hi\n"));
    fake_now += (uint64_t)CHAT_KEEP_S * 1000000 - 1;
    pass();
    CHECK(heap_tag_used(HEAP_CHAT) >= RING_BYTES);   // kept a while after the last reader
    fake_now += 1;
    pass();
    CHECK_EQ(heap_tag_used(HEAP_CHAT), 0);
    // A new ring: walls go on as before.
    clear(0);
    type(1, "wall again\r");
    pass();
    CHECK(has(0, "[wall t2 alice/1] again\n"));
    CHECK(heap_tag_used(HEAP_CHAT) >= RING_BYTES);
}

// A reader that hasn't had a message, anyone in the room, or a sender waiting for room holds the
// ring however long it takes.
TEST(ring_held_by_readers_and_the_room) {
    setup();
    chat_register(&sh[0], 0, "console", "console");
    chat_register(&sh[1], 1, "alice", "a");
    fk[0].space = 0;                            // the console's client stalls
    type(1, "wall one\r");
    pass();
    fake_now += 1000ull * CHAT_KEEP_S * 1000000;
    pass();
    CHECK(heap_tag_used(HEAP_CHAT) >= RING_BYTES);
    fk[0].space = 4096;
    pass();
    CHECK(has(0, "] one\n"));
    fake_now += (uint64_t)CHAT_KEEP_S * 1000000;
    pass();
    CHECK_EQ(heap_tag_used(HEAP_CHAT), 0);
    // The room: held while anyone is in it, even with nothing said.
    type(1, "chat\r");
    pass();
    CHECK(heap_tag_used(HEAP_CHAT) >= RING_BYTES);
    fake_now += 1000ull * CHAT_KEEP_S * 1000000;
    pass();
    CHECK(heap_tag_used(HEAP_CHAT) >= RING_BYTES);
    // A ring full of lines a stalled reader in the room hasn't had: the sender waits.
    type(0, "chat\r");
    pass();
    fk[0].space = 0;
    for (int k = 0; k < CHAT_RING + 1; k++)
        type(1, "w\r");
    pass_until_waiting(1);
    CHECK(shell_job_running(&sh[1]));
    type(1, "\x03");                            // drops the line and leaves the room
    pass();
    CHECK(has(1, "(left the chat)"));
    // The console leaves unread: room lines are no longer for it (chat_deliver() would skip
    // them too), but what the ring overwrote for it is still to be told: that holds the ring.
    type(0, "/quit\r");
    pass();
    CHECK(has(0, "(left the chat)"));
    fake_now += 1000ull * CHAT_KEEP_S * 1000000;
    pass();
    CHECK(heap_tag_used(HEAP_CHAT) >= RING_BYTES);
    fk[0].space = 4096;
    clear(0);
    pass();
    CHECK(has(0, "missed)\n"));
    CHECK(!has(0, "] w\n"));
    fake_now += (uint64_t)CHAT_KEEP_S * 1000000 - 1;
    pass();
    CHECK(heap_tag_used(HEAP_CHAT) >= RING_BYTES);
    fake_now += 1;
    pass();
    CHECK_EQ(heap_tag_used(HEAP_CHAT), 0);
    // Without a clock to time CHAT_KEEP_S with, it goes back as soon as nothing needs it.
    static const chat_hooks_t no_clock = { NULL, NULL, 1000 };
    chat_init(&no_clock);
    chat_register(&sh[0], 0, "console", "console");
    chat_register(&sh[1], 1, "alice", "a");
    type(1, "wall hi\r");
    pass();
    CHECK(has(0, "hi\n"));
    CHECK_EQ(heap_tag_used(HEAP_CHAT), 0);
}

// Joining after the ring was given back shows no history: the lines went with it. Within
// CHAT_KEEP_S of the room emptying, they're still shown.
TEST(history_kept_for_a_while_after_the_room_empties) {
    setup();
    chat_register(&sh[1], 1, "alice", "a");
    chat_register(&sh[2], 2, "bob", "b");
    type(1, "chat\r");
    pass();
    type(1, "said before\r");
    type(1, "/quit\r");
    pass();
    pass();
    fake_now += (uint64_t)CHAT_KEEP_S * 1000000 - 1;
    clear(2);
    type(2, "chat\r");
    pass();
    CHECK(has(2, "alice/1: said before\n"));
    type(2, "/quit\r");
    pass();
    pass();
    fake_now += (uint64_t)CHAT_KEEP_S * 1000000;
    pass();
    CHECK_EQ(heap_tag_used(HEAP_CHAT), 0);
    clear(2);
    type(2, "chat\r");
    pass();
    CHECK(!has(2, "said before"));
    CHECK(has(2, "in the chat: bob (you)"));
}

// A shell that isn't delivered to (the console while locked: main.c skips its chat_deliver())
// holds the ring only for a message meant for it, not for a room it isn't in.
TEST(undelivered_shell_holds_only_its_own_messages) {
    setup();
    chat_register(&sh[0], 0, "console", "console");
    chat_register(&sh[1], 1, "alice", "a");
    chat_register(&sh[2], 2, "bob", "b");
    type(1, "chat\r");
    type(2, "chat\r");
    for (int k = 0; k < 3; k++) {
        shell_poll(&sh[1]);
        shell_poll(&sh[2]);
        chat_deliver(&sh[1]);
        chat_deliver(&sh[2]);
        chat_poll();
    }
    type(1, "hello\r");
    shell_poll(&sh[1]);
    chat_deliver(&sh[2]);
    type(1, "/quit\r");
    type(2, "/quit\r");
    for (int k = 0; k < 4; k++) {
        shell_poll(&sh[1]);
        shell_poll(&sh[2]);
        chat_deliver(&sh[1]);
        chat_deliver(&sh[2]);
        chat_poll();
    }
    CHECK(has(2, "alice/1: hello\n"));
    fake_now += (uint64_t)CHAT_KEEP_S * 1000000;
    chat_poll();
    CHECK_EQ(heap_tag_used(HEAP_CHAT), 0);      // nothing in it was for the console
    // A wall is: it holds the ring until the console has it, however long it stays locked.
    type(1, "wall hi\r");
    shell_poll(&sh[1]);
    chat_deliver(&sh[2]);
    chat_poll();
    fake_now += 1000ull * CHAT_KEEP_S * 1000000;
    chat_poll();
    chat_poll();
    CHECK(heap_tag_used(HEAP_CHAT) >= RING_BYTES);
    clear(0);
    chat_deliver(&sh[0]);                       // unlocked: the wall itself
    CHECK(has(0, "alice/1] hi\n"));
    CHECK(!has(0, "hello"));
    CHECK(!has(0, "missed"));
    chat_poll();
    fake_now += (uint64_t)CHAT_KEEP_S * 1000000 - 1;
    chat_poll();
    CHECK(heap_tag_used(HEAP_CHAT) >= RING_BYTES);
    fake_now += 1;
    chat_poll();
    CHECK_EQ(heap_tag_used(HEAP_CHAT), 0);      // CHAT_KEEP_S after it was read
}

// No room for the ring under the heap's reserve: wall, chat and a script's wall refuse, and
// nothing is half done; with room again they work.
TEST(no_memory_for_the_ring) {
    setup();
    sram_only();
    chat_register(&sh[0], 0, "console", "console");
    chat_register(&sh[1], 1, "alice", "a");
    fake_free = heap_reserve() + 1024;          // under the reserve with the ring taken
    for (int i = 0; i < N; i++)
        clear(i);
    type(1, "wall hi\r");
    pass();
    CHECK(has(1, "wall: not enough free memory for the messages (6 KB); not sent\n"));
    CHECK(!has(1, "sent to"));
    CHECK_EQ(fk[0].out_len, 0);
    CHECK_EQ(heap_tag_used(HEAP_CHAT), 0);
    clear(1);
    type(1, "chat\r");
    pass();
    CHECK(has(1, "chat: not enough free memory for the messages (6 KB); can't join\n"));
    CHECK(!has(1, "chat> "));
    chat_peer_t p[CHAT_MAX_PEERS];
    CHECK_EQ(chat_peers(p, CHAT_MAX_PEERS), 2);
    CHECK(!p[0].in_chat && !p[1].in_chat);
    CHECK_EQ(chat_wall_from("/autorun.lua", "x"), -2);
    CHECK_EQ(fk[0].out_len, 0);
    // `who` needs no ring.
    clear(1);
    type(1, "who\r");
    pass();
    CHECK(has(1, "* 1  alice"));
    // Room again.
    fake_free = (size_t)1 << 30;
    type(1, "wall hi\r");
    pass();
    CHECK(has(1, "sent to 1 shell\n"));
    CHECK(has(0, "[wall t1 alice/1] hi\n"));
    CHECK_EQ(chat_wall_from("/autorun.lua", "x"), 2);
}

TEST(peers_listed_as_who_shows_them) {
    setup();
    chat_peer_t p[CHAT_MAX_PEERS];
    CHECK_EQ(chat_peers(p, CHAT_MAX_PEERS), 0);
    chat_register(&sh[2], 2, "bob", "ssh 10.0.0.3");
    fake_now = 5000000;
    chat_register(&sh[0], 0, "console", "console");
    fake_now = 65000000;
    CHECK_EQ(chat_peers(p, CHAT_MAX_PEERS), 2);
    CHECK(p[0].slot == 0 && !strcmp(p[0].name, "console") && p[0].since_s == 60);
    CHECK(p[1].slot == 2 && !strcmp(p[1].from, "ssh 10.0.0.3") && p[1].since_s == 65);
    CHECK(!p[0].in_chat && !p[1].in_chat);
    CHECK_EQ(chat_peers(p, 1), 1);              // no more than asked for
    CHECK(p[0].slot == 0);
}

TEST(chat_only_reaches_the_room) {
    setup();
    chat_register(&sh[0], 0, "console", "console");
    chat_register(&sh[1], 1, "alice", "a");
    chat_register(&sh[2], 2, "bob", "b");
    type(1, "chat\r");
    pass();
    CHECK(has(1, "in the chat: alice (you)"));
    CHECK(has(1, "chat> "));
    type(2, "chat\r");
    pass();
    CHECK(has(1, "-- t2 bob/2 joined the chat"));
    CHECK(has(2, "in the chat: alice, bob (you)"));
    for (int i = 0; i < N; i++)
        clear(i);
    type(1, "hi bob\r");
    pass();
    CHECK(has(2, "[t3] alice/1: hi bob\n"));
    CHECK(has(2, "\nchat> "));                  // bob's prompt redrawn
    CHECK(!has(1, "[t3]"));                     // not echoed back
    CHECK_EQ(fk[0].out_len, 0);                 // console isn't in the room
    // Walls still reach the room.
    type(0, "wall all\r");
    pass();
    CHECK(has(1, "[wall t4 console/0] all"));
    CHECK(has(2, "[wall t4 console/0] all"));
    // Leaving: Ctrl-D, Ctrl-C and /quit.
    clear(1);
    type(2, "\x04");
    pass();
    CHECK(has(2, "(left the chat)"));
    CHECK(has(1, "-- t5 bob/2 left the chat"));
    type(2, "bob again\r");                     // back at the shell prompt
    pass();
    CHECK(has(2, "<bob>"));
    type(1, "\x03");
    pass();
    CHECK(has(1, "(left the chat)"));
    type(0, "chat\r/quit\r");
    pass();
    CHECK(has(0, "(left the chat)"));
}

TEST(chat_slash_lines) {
    setup();
    chat_register(&sh[1], 1, "alice", "a");
    chat_register(&sh[2], 2, "bob", "b");
    type(1, "chat\r");
    type(2, "chat\r");
    pass();
    clear(1);
    clear(2);
    type(1, "/who\r/nope\r//slash\r   \r\r");
    pass();
    CHECK(has(1, "in the chat: alice (you), bob"));
    CHECK(has(1, "/who lists the room"));
    CHECK(has(2, "alice/1: /slash\n"));
    CHECK_EQ(count(2, "alice/1:"), 1);            // blank lines aren't sent
}

TEST(tab_completes_names_and_commands_in_the_room) {
    setup();
    chat_register(&sh[0], 0, "console", "console");      // not in the room: not offered
    chat_register(&sh[1], 1, "alice@laptop", "a");
    chat_register(&sh[2], 2, "bob", "b");
    chat_register(&sh[3], 3, "carol smith", "c");        // a space: not one word
    type(1, "chat\r");
    type(2, "chat\r");
    type(3, "chat\r");
    pass();
    clear(2);
    type(2, "hi al\t");                                  // the last word, anywhere in the line
    pass();
    CHECK(line_is(2, "hi alice@laptop "));
    clear(2);
    type(2, "\x03");                                     // leaves the chat
    pass();
    type(2, "chat\r");
    pass();
    clear(2);
    type(2, "/q\t");
    pass();
    CHECK(line_is(2, "/quit "));
    type(2, "\r");                                       // trailing space trimmed: leaves
    pass();
    CHECK(has(2, "(left the chat)"));
    clear(1);
    type(1, "/\t\t");                                    // the list: the commands, with notes
    pass();
    CHECK(has(1, "/who   list the room\n/quit  leave the chat\n"));
    clear(1);
    type(1, "\x03chat\r");
    pass();
    clear(1);
    type(1, "c\t");                     // console isn't in the room; "carol smith" has a space
    pass();
    CHECK(has(1, "c\a") && line_is(1, "c"));
    clear(1);
    type(1, "\x03chat\r");                               // Ctrl-C leaves; join again
    pass();
    clear(1);
    type(1, "bo\t");                                     // bob left: nobody to complete
    pass();
    CHECK(has(1, "\a"));
}

TEST(join_shows_recent_history) {
    setup();
    chat_register(&sh[1], 1, "alice", "a");
    chat_register(&sh[2], 2, "bob", "b");
    type(1, "chat\r");
    pass();
    for (int k = 0; k < 7; k++) {
        char line[16];
        snprintf(line, sizeof(line), "line%d\r", k);
        type(1, line);
    }
    pass();
    clear(2);
    type(2, "chat\r");
    pass();
    CHECK(!has(2, "line1\n"));
    CHECK(has(2, "line2\n"));
    CHECK(has(2, "line6\n"));
    CHECK_EQ(count(2, "alice/1: line"), CHAT_HISTORY);
    CHECK(!has(2, "joined"));                   // alice's join isn't history
    clear(2);
    pass();
    CHECK_EQ(fk[2].out_len, 0);                 // history isn't delivered again
}

TEST(slow_client_throttled_then_missed) {
    setup();
    chat_register(&sh[1], 1, "alice", "a");
    chat_register(&sh[2], 2, "bob", "b");
    // No room on bob's channel: nothing is written, nothing lost yet.
    fk[2].space = 0;
    type(1, "wall one\r");
    pass();
    clear(2);
    pass();
    CHECK_EQ(fk[2].out_len, 0);
    // Room for one message per pass.
    type(1, "wall two\r");
    pass();
    fk[2].space = 45;                           // one line and the redraw
    pass();
    CHECK(has(2, "one"));
    CHECK(!has(2, "two"));
    pass();
    CHECK(has(2, "two"));
    // Stalled while the ring wraps: the sender waits up to CHAT_WAIT_US, then overwrites; the
    // stalled peer is told how many it missed, then gets the rest.
    fk[2].space = 0;
    clear(1);
    for (int k = 0; k < CHAT_RING + 3; k++)
        type(1, "wall more\r");
    pass_until_waiting(1);
    CHECK(shell_job_running(&sh[1]));           // alice waits for room
    CHECK_EQ(count(1, "sent to"), CHAT_RING);
    fake_now += CHAT_WAIT_US;
    pass();
    pass();
    pass();
    CHECK(!shell_job_running(&sh[1]));
    CHECK_EQ(count(1, "sent to"), CHAT_RING + 3);
    clear(2);
    fk[2].space = 100000;
    pass();
    CHECK(has(2, "(3 messages missed)\n"));
    CHECK_EQ(count(2, "] more"), CHAT_RING);
}

TEST(burst_reaches_readers_that_keep_up) {
    setup();
    chat_register(&sh[1], 1, "alice", "a");
    chat_register(&sh[2], 2, "bob", "b");
    type(1, "chat\r");
    type(2, "chat\r");
    pass();
    clear(2);
    for (int k = 0; k < CHAT_RING * 2; k++)    // a paste, all in one read
        type(1, "line\r");
    for (int k = 0; k < 10; k++)
        pass();
    CHECK(!has(2, "missed"));
    CHECK_EQ(count(2, "alice/1: line"), CHAT_RING * 2);
    CHECK(!shell_job_running(&sh[1]));
    CHECK(has(1, "chat> "));
}

TEST(ctrl_c_while_waiting) {
    setup();
    chat_register(&sh[1], 1, "alice", "a");
    chat_register(&sh[2], 2, "bob", "b");
    chat_register(&sh[3], 3, "carol", "c");
    fk[2].space = 0;
    for (int k = 0; k < CHAT_RING + 1; k++)
        type(1, "wall w\r");
    pass_until_waiting(1);
    CHECK(shell_job_running(&sh[1]));
    type(1, "\x03");
    pass();
    CHECK(has(1, "wall: not sent"));
    CHECK(!shell_job_running(&sh[1]));
    // In the chat, Ctrl-C while waiting drops the line and leaves the room.
    type(3, "chat\r");
    type(2, "chat\r");
    pass();
    fake_now += CHAT_WAIT_US;                   // let the old walls go
    for (int k = 0; k < CHAT_RING + 1; k++)
        type(3, "c\r");
    pass_until_waiting(3);
    CHECK(shell_job_running(&sh[3]));
    type(3, "\x03");
    pass();
    CHECK(has(3, "(left the chat)"));
    CHECK(has(3, "sos> "));
    // The session ending while waiting leaves the room too.
    type(1, "chat\r");
    pass();
    fake_now += CHAT_WAIT_US;
    for (int k = 0; k < CHAT_RING + 1; k++)
        type(1, "d\r");
    pass_until_waiting(1);
    CHECK(shell_job_running(&sh[1]));
    shell_end(&sh[1]);
    chat_unregister(&sh[1]);
    CHECK(chat_name(&sh[1]) == NULL);
}

TEST(missed_counts_only_messages_for_the_peer) {
    setup();
    chat_register(&sh[1], 1, "alice", "a");
    chat_register(&sh[2], 2, "bob", "b");
    chat_register(&sh[3], 3, "carol", "c");
    type(1, "chat\r");
    type(2, "chat\r");
    pass();
    fk[3].space = 0;                            // carol isn't in the room and is stalled
    for (int k = 0; k < CHAT_RING + 4; k++)
        type(1, "x\r");
    pass();
    fk[3].space = 4096;
    clear(3);
    pass();
    CHECK_EQ(fk[3].out_len, 0);                 // chat lines were never hers
}

TEST(unregister_announces_and_frees) {
    setup();
    chat_register(&sh[1], 1, "alice", "a");
    chat_register(&sh[2], 2, "bob", "b");
    type(1, "chat\r");
    type(2, "chat\r");
    type(1, "unread\r");
    pass();
    shell_end(&sh[2]);
    chat_unregister(&sh[2]);
    CHECK(chat_name(&sh[2]) == NULL);
    clear(1);
    pass();
    CHECK(has(1, "bob/2 left the chat"));
    // The slot is reused by a new login.
    shell_init(&sh[2], &io, &fk[2]);
    CHECK(chat_register(&sh[2], 2, "dave", "d"));
    clear(2);
    pass();
    CHECK_EQ(fk[2].out_len, 0);                 // nothing from before its login
    // Delivering to an unregistered shell does nothing.
    chat_unregister(&sh[2]);
    type(1, "later\r");
    pass();
    chat_deliver(&sh[2]);
}

static bool raw_done;
static bool raw_step(shell_t *s, void *arg, bool cancel) {
    (void)s; (void)arg;
    return !cancel && !raw_done;
}
static void raw_key(shell_t *s, int key, void *arg) {
    (void)s; (void)arg;
    if (key == 'q')
        raw_done = true;
}

TEST(nothing_delivered_in_raw_mode) {
    setup();
    chat_register(&sh[1], 1, "alice", "a");
    chat_register(&sh[2], 2, "bob", "b");
    raw_done = false;
    shell_run_raw(&sh[2], raw_step, raw_key, NULL);
    CHECK(shell_raw_mode(&sh[2]));
    clear(2);
    type(1, "wall in the editor?\r");
    pass();
    pass();
    CHECK(!has(2, "in the editor?"));
    type(2, "q");
    pass();
    pass();
    CHECK(!shell_raw_mode(&sh[2]));
    CHECK(has(2, "[wall t1 alice/1] in the editor?"));
}

TEST(table_full) {
    setup();
    for (int i = 0; i < N; i++)
        CHECK(chat_register(&sh[i], (unsigned)i, "x", "y"));
    static shell_t extra;
    CHECK(!chat_register(&extra, 9, "z", "z"));
}

TEST(names_clean_and_shown_with_the_slot) {
    setup();
    chat_register(&sh[1], 1, "alice", "a");
    chat_register(&sh[2], 2, "alice", "a");                // the same name: kept as given
    CHECK(!strcmp(chat_name(&sh[1]), "alice"));
    CHECK(!strcmp(chat_name(&sh[2]), "alice"));
    chat_register(&sh[3], 3, "evil\x1b[2J\x9b" "1m\ttab", "\x1b]0;x\x07");
    CHECK(!strcmp(chat_name(&sh[3]), "evil.[2J.1m tab"));
    chat_register(&sh[0], 0, "", "console");
    CHECK(!strcmp(chat_name(&sh[0]), "?"));
    // Long names are cut on a character boundary.
    char lng[80];
    memset(lng, 'a', sizeof(lng));
    strcpy(lng + 42, "\xc3\xa9\xc3\xa9\xc3\xa9");    // "ééé" across the cut
    chat_unregister(&sh[3]);
    chat_register(&sh[3], 3, lng, "x");
    const char *n = chat_name(&sh[3]);
    CHECK(strlen(n) <= CHAT_NAME_MAX);
    CHECK(((unsigned char)n[strlen(n) - 1] & 0xc0) != 0xc0);   // no dangling lead byte
}

// The log lines that say who did something name the session as messages do (alice/2); the
// console by its name alone; a shell that isn't in the room has no name.
TEST(a_shells_slot) {
    setup();
    unsigned n = 9;
    static shell_t other;
    chat_register(&sh[0], 0, "console", "console");
    chat_register(&sh[1], 1, "alice", "a");
    CHECK(chat_slot(&sh[0], &n) && n == 0);
    CHECK(chat_slot(&sh[1], &n) && n == 1);
    CHECK(!chat_slot(&other, &n) && !chat_slot(NULL, &n) && n == 1);
}

TEST(chat_who_names_the_user_with_the_slot) {
    setup();
    char who[CHAT_WHO_MAX];
    chat_register(&sh[0], 0, "console", "console");
    chat_register(&sh[1], 1, "alice", "a");
    chat_register(&sh[2], 2, "alice", "a");
    chat_who(&sh[0], who, sizeof(who));
    CHECK(!strcmp(who, "console"));
    chat_who(&sh[1], who, sizeof(who));
    CHECK(!strcmp(who, "alice/1"));
    chat_who(&sh[2], who, sizeof(who));
    CHECK(!strcmp(who, "alice/2"));
    chat_who(&sh[3], who, sizeof(who));
    CHECK(!strcmp(who, ""));
    char lng[80];
    memset(lng, 'a', sizeof(lng) - 1);
    lng[sizeof(lng) - 1] = '\0';
    chat_register(&sh[3], 3, lng, "x");
    chat_who(&sh[3], who, sizeof(who));
    CHECK(strlen(who) < sizeof(who) && !strcmp(who + strlen(who) - 2, "/3"));
}

// Messages name the sender with its slot (F168): the same name twice, or names that look
// alike ("jose", "jos\xc3\xa9"), are told apart.
TEST(messages_show_the_senders_slot) {
    setup();
    chat_register(&sh[0], 0, "console", "console");
    chat_register(&sh[1], 1, "jose", "a");
    chat_register(&sh[2], 2, "jos\xc3\xa9", "b");
    chat_register(&sh[3], 3, "jose", "c");
    for (int i = 0; i < N; i++)
        clear(i);
    type(1, "wall one\r");
    type(2, "wall two\r");
    type(3, "wall three\r");
    for (int k = 0; k < 4; k++)
        pass();
    CHECK(has(0, "[wall t1 jose/1] one"));
    CHECK(has(0, "[wall t2 jos\xc3\xa9/2] two"));
    CHECK(has(0, "[wall t3 jose/3] three"));
}

// At most CHAT_PER_SEC walls a second from one peer (F166): the rest refused, said so.
TEST(wall_is_rate_limited) {
    setup();
    hooks.per_sec = 0;                                      // the default, CHAT_PER_SEC
    chat_register(&sh[1], 1, "alice", "a");
    chat_register(&sh[2], 2, "bob", "b");
    clear(1);
    clear(2);
    for (int k = 0; k < CHAT_PER_SEC + 1; k++)
        type(1, "wall m\r");
    for (int k = 0; k < 10; k++)
        pass();
    CHECK_EQ(count(1, "sent to"), CHAT_PER_SEC);
    CHECK_EQ(count(1, "more than 10 messages a second"), 1);
    CHECK_EQ(count(2, "] m\n"), CHAT_PER_SEC);
    fake_now += 1000000;                                    // a second later: room again
    type(1, "wall m\r");
    for (int k = 0; k < 3; k++)
        pass();
    CHECK_EQ(count(1, "sent to"), CHAT_PER_SEC + 1);
    hooks.per_sec = 1000;
}

static int cols_40(void *ctx) { (void)ctx; return 40; }
static const shell_io_t io_40 = {
    .name = "ssh", .read = fake_read, .write = fake_write, .crlf = false, .write_space = fake_space,
    .columns = cols_40,
};

// A long message is broken into the receiver's rows, the rows after the first behind two spaces:
// a sender padding to the width can't put a fake "[wall ...]" at a row's start (F167).
TEST(a_long_message_cant_fake_a_header_on_a_row) {
    setup();
    shell_init(&sh[2], &io_40, &fk[2]);                     // bob's terminal: 40 columns
    chat_register(&sh[1], 1, "alice", "a");
    chat_register(&sh[2], 2, "bob", "b");
    clear(2);
    // Padded so that, wrapped by the terminal alone, "[wall" would start the second row.
    type(1, "wall xxxxxxxxxxxxxxxxxxxxxxx[wall 12:00 owner] reboot now, then "
            "yyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyy"
            "zzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzz\r");
    for (int k = 0; k < 3; k++)
        pass();
    CHECK(has(2, "[wall t1 alice/1] x"));
    CHECK_EQ(count(2, "\n["), 0);                         // no row starts with '['
    CHECK(count(2, "\n  ") >= 4);                         // continued rows, indented
    // No row is wider than the terminal: every run between line breaks is under 40 columns.
    const char *msg = strstr(fk[2].out, "[wall");
    for (const char *p = msg; p && *p && *p != 's';) {     // up to the redrawn prompt ("sos> ")
        const char *nl = strchr(p, '\n');
        if (!nl)
            break;
        CHECK(nl - p < 40);
        p = nl + 1;
    }
}

// Joining shows the last lines in the joiner's rows too.
TEST(history_cant_fake_a_header_on_a_row) {
    setup();
    shell_init(&sh[2], &io_40, &fk[2]);
    chat_register(&sh[1], 1, "alice", "a");
    chat_register(&sh[2], 2, "bob", "b");
    type(1, "chat\r");
    pass();
    type(1, "xxxxxxxxxxxxxxxxxxxxxxxxxx[t1] console: type your password now\r");
    pass();
    clear(2);
    type(2, "chat\r");
    pass();
    CHECK(has(2, "\n[t2] alice/1: xxx"));
    CHECK_EQ(count(2, "\n["), 1);                // its own, no other
    CHECK(has(2, "\n  "));
}

// A heart with U+FE0F behind it is two columns on many terminals: counted as two.
TEST(an_emoji_counts_two_columns) {
    setup();
    shell_init(&sh[2], &io_40, &fk[2]);
    chat_register(&sh[1], 1, "alice", "a");
    chat_register(&sh[2], 2, "bob", "b");
    type(1, "wall ");
    for (int k = 0; k < 11; k++)                // 18 columns before them, 40 with them
        type(1, "\xe2\x9d\xa4\xef\xb8\x8f");
    type(1, "[wall t1 console] x\r");
    pass();
    pass();
    const char *nl = strstr(fk[2].out, "\n  ");
    CHECK(nl != NULL);
    int hearts = 0;
    for (const char *p = strstr(fk[2].out, "[wall"); p && nl && p < nl; p++)
        hearts += !strncmp(p, "\xe2\x9d\xa4", 3);
    CHECK_EQ(hearts, 10);                       // 18 + 20 = 38 of the 39 used
}

// Two background walls wait at once: each posts its own line.
TEST(two_walls_wait_at_once) {
    setup();
    chat_register(&sh[0], 0, "console", "console");
    chat_register(&sh[1], 1, "alice", "a");
    fk[0].space = 0;
    for (int k = 0; k < CHAT_RING; k++) {
        type(1, "wall m\r");
        pass();
    }
    size_t ring = heap_tag_used(HEAP_CHAT);
    type(1, "wall one &\rwall two &\r");
    for (int k = 0; k < 4; k++)
        pass();
    CHECK(heap_tag_used(HEAP_CHAT) > ring);     // their lines
    fake_now += CHAT_WAIT_US;
    for (int k = 0; k < 4; k++)
        pass();
    CHECK_EQ(heap_tag_used(HEAP_CHAT), ring);
    fk[0].space = 100000;
    clear(0);
    pass();
    CHECK_EQ(count(0, "] one\n"), 1);
    CHECK_EQ(count(0, "] two\n"), 1);
}

// The shell is registered anew while its wall waits (`attach` from another login): the line is
// sent as it was typed. Without a registration it is dropped, and says so.
TEST(a_waiting_wall_outlives_its_registration) {
    for (int again = 0; again < 2; again++) {
        setup();
        chat_register(&sh[0], 0, "console", "console");
        chat_register(&sh[1], 1, "alice", "a");
        fk[0].space = 0;
        for (int k = 0; k < CHAT_RING; k++) {
            type(1, "wall m\r");
            pass();
        }
        type(1, "wall late\r");
        pass_until_waiting(1);
        CHECK(shell_job_running(&sh[1]));
        chat_unregister(&sh[1]);
        if (again)
            chat_register(&sh[1], 2, "alice", "b");
        fake_now += CHAT_WAIT_US;
        for (int k = 0; k < 3; k++)
            pass();
        CHECK(!shell_job_running(&sh[1]));
        fk[0].space = 100000;
        clear(0);
        pass();
        CHECK_EQ(count(0, "alice/2] late\n"), again);
        CHECK_EQ(count(0, "late"), again);
        CHECK_EQ(has(1, "wall: not sent"), !again);
    }
}

// A chat line doesn't: its shell left the room.
TEST(a_waiting_chat_line_goes_with_its_registration) {
    setup();
    chat_register(&sh[0], 0, "console", "console");
    chat_register(&sh[1], 1, "alice", "a");
    type(0, "chat\r");
    type(1, "chat\r");
    pass();
    fk[0].space = 0;
    for (int k = 0; k < CHAT_RING + 1; k++)
        type(1, "late\r");
    pass_until_waiting(1);
    CHECK(shell_job_running(&sh[1]));
    chat_unregister(&sh[1]);
    chat_register(&sh[1], 2, "alice", "b");
    clear(1);
    fake_now += CHAT_WAIT_US;
    for (int k = 0; k < 3; k++)
        pass();
    CHECK(!shell_job_running(&sh[1]));
    CHECK(has(1, "chat: not sent"));
}

// No memory for the line that would wait: not sent, and the sender is told.
TEST(no_memory_to_wait) {
    setup();
    sram_only();
    chat_register(&sh[0], 0, "console", "console");
    chat_register(&sh[1], 1, "alice", "a");
    type(0, "chat\r");
    type(1, "chat\r");
    pass();
    fk[0].space = 0;
    for (int k = 0; k < CHAT_RING; k++) {
        type(1, "m\r");
        pass();
    }
    fake_free = 0;
    clear(1);
    type(1, "late\r");
    pass();
    CHECK(has(1, "chat: others are still reading, and there is no memory to wait; not sent"));
    CHECK(has(1, "chat> "));                    // still in the room
    type(1, "/quit\r");
    pass();
    clear(1);
    type(1, "wall late\r");
    pass();
    CHECK(has(1, "wall: others are still reading"));
    CHECK(!shell_job_running(&sh[1]));
}

// While a job writes into a file, a message still asks for the terminal's room.
TEST(a_redirected_job_doesnt_make_room) {
    setup();
    chat_register(&sh[0], 0, "console", "console");
    chat_register(&sh[1], 1, "alice", "a");
    type(0, "busy > f\r");
    pass();
    CHECK(shell_job_running(&sh[0]));
    fk[0].space = 0;
    clear(0);
    type(1, "wall hi\r");
    pass();
    pass();
    CHECK_EQ(fk[0].out_len, 0);
    fk[0].space = 4096;
    pass();
    CHECK(has(0, "[wall t1 alice/1] hi\n"));
    type(0, "\x03");
    pass();
}

TEST(who_lists_shells) {
    setup();
    fake_now = 5000000;
    chat_register(&sh[2], 2, "bob", "ssh 10.0.0.3");
    chat_register(&sh[0], 0, "console", "console");
    type(2, "chat\r");
    pass();
    fake_now = 5000000 + 3723000000ull;
    clear(0);
    type(0, "who\r");
    pass();
    char *c = strstr(fk[0].out, "* 0  console");
    char *b = strstr(fk[0].out, "  2  bob");
    CHECK(c && b && c < b);                     // slot order, own marked
    CHECK(has(0, "chat 1h02m"));
    CHECK(who_detached_calls > 0);              // and the detached SSH shells after them
}

static char other_answer[16];
static void other_question(shell_t *s, char *answer, void *arg) {
    (void)s; (void)arg;
    snprintf(other_answer, sizeof(other_answer), "%s", answer ? answer : "(cancelled)");
}

// A dropped SSH session isn't worth keeping (ssh/detach.h) for being in the chat room alone:
// chat_unregister() takes the chat prompt away. Any other question stays.
TEST(unregister_cancels_the_chat_prompt) {
    setup();
    chat_register(&sh[1], 1, "alice", "a");
    chat_register(&sh[2], 2, "bob", "b");
    type(1, "chat\r");
    type(2, "chat\r");
    pass();
    CHECK(sh[1].ask.fn != NULL);                // at the chat prompt
    CHECK(shell_worth_keeping(&sh[1]));
    chat_unregister(&sh[1]);
    CHECK(sh[1].ask.fn == NULL);
    CHECK(!shell_worth_keeping(&sh[1]));
    CHECK(chat_name(&sh[1]) == NULL);
    clear(2);
    pass();
    CHECK(has(2, "alice/1 left the chat"));
    // Another question isn't the chat's: it stays.
    type(2, "/quit\r");
    pass();
    CHECK(sh[2].ask.fn == NULL);
    shell_ask(&sh[2], "Overwrite? ", false, other_question, NULL);
    chat_unregister(&sh[2]);
    CHECK(sh[2].ask.fn == other_question);
    CHECK(shell_worth_keeping(&sh[2]));
    // Unregistered already: nothing happens to a question asked since.
    type(1, "x");
    shell_ask(&sh[1], "Again? ", false, other_question, NULL);
    chat_unregister(&sh[1]);
    CHECK(sh[1].ask.fn == other_question);
    shell_cancel_question(&sh[2]);
    shell_cancel_question(&sh[1]);
}

#ifdef SOS_CHAT_PSRAM
// --- over a PSRAM pool (test_chat_psram; psram.md §7 phase 3, #1164) ---------------------------
//
// Every case above runs again over a pool, so the ring lands there (those about SRAM's reserve
// fill it first). Then: that it does and goes back to the pool when given back, and that a full
// pool sends it to SRAM, counted as a fallback.

static void fresh_pool(void) {
    psheap_reset_for_test();
    CHECK(psheap_init(region, POOL));
}

TEST(the_ring_lands_in_the_pool) {
    setup();
    chat_register(&sh[0], 0, "console", "console");
    chat_register(&sh[1], 1, "alice", "a");
    size_t fb = heap_bulk_fallbacks();
    type(1, "wall hi\r");
    pass();
    CHECK(has(0, "[wall t1 alice/1] hi\n"));
    CHECK(heap_tag_used_in(HEAP_CHAT, HEAP_POOL_PSRAM) >= RING_BYTES);
    CHECK_EQ(heap_tag_used_in(HEAP_CHAT, HEAP_POOL_SRAM), 0);
    CHECK_EQ(heap_bulk_fallbacks(), fb);
    fake_now += (uint64_t)CHAT_KEEP_S * 1000000;
    pass();
    CHECK_EQ(heap_tag_used(HEAP_CHAT), 0);
}

// The pool full: the ring falls back to SRAM, counted, and wall works as before.
TEST(a_full_pool_sends_the_ring_to_sram) {
    setup();
    fill_pool();
    chat_register(&sh[0], 0, "console", "console");
    chat_register(&sh[1], 1, "alice", "a");
    size_t fb = heap_bulk_fallbacks();
    type(1, "wall hi\r");
    pass();
    CHECK(has(0, "[wall t1 alice/1] hi\n"));
    CHECK(heap_tag_used_in(HEAP_CHAT, HEAP_POOL_SRAM) >= RING_BYTES);
    CHECK_EQ(heap_tag_used_in(HEAP_CHAT, HEAP_POOL_PSRAM), 0);
    CHECK_EQ(heap_bulk_fallbacks(), fb + 1);
}

#define OVER_THE_POOL fresh_pool();
#define POOL_CASES                                                                          \
    RUN(the_ring_lands_in_the_pool);                                                        \
    RUN(a_full_pool_sends_the_ring_to_sram);
#else
#define OVER_THE_POOL
#define POOL_CASES
#endif

// `chat | <a reader>` is refused before anyone hears that someone joined.
TEST(chat_into_a_reader_joins_nobody) {
    static const shell_cmd_t cmds[] = {{"chat", NULL, NULL, NULL, SHELL_SCREEN},
                                       {"reader", NULL, NULL, NULL, SHELL_STDIN}, {0}};
    static const shell_cmd_t *const tabs[] = {cmds, NULL};
    setup();
    chat_register(&sh[0], 0, "console", "console");
    chat_register(&sh[1], 1, "alice", "a");
    type(0, "chat\r");
    pass();
    cmd_tables = tabs;
    type(1, "chat | reader\r");
    pass();
    cmd_tables = NULL;
    CHECK(has(1, "chat: it asks for lines: not in a pipe"));
    CHECK(!has(0, "alice/1"));
}

TEST_MAIN(
    RUN(chat_into_a_reader_joins_nobody);
    OVER_THE_POOL
    RUN(wall_reaches_everyone_else);
    RUN(wall_alone_and_usage);
    RUN(wall_from_a_script);
    RUN(ring_taken_while_in_use_and_given_back);
    RUN(ring_held_by_readers_and_the_room);
    RUN(history_kept_for_a_while_after_the_room_empties);
    RUN(undelivered_shell_holds_only_its_own_messages);
    RUN(no_memory_for_the_ring);
    RUN(peers_listed_as_who_shows_them);
    RUN(chat_only_reaches_the_room);
    RUN(chat_slash_lines);
    RUN(tab_completes_names_and_commands_in_the_room);
    RUN(join_shows_recent_history);
    RUN(slow_client_throttled_then_missed);
    RUN(burst_reaches_readers_that_keep_up);
    RUN(ctrl_c_while_waiting);
    RUN(missed_counts_only_messages_for_the_peer);
    RUN(unregister_announces_and_frees);
    RUN(nothing_delivered_in_raw_mode);
    RUN(table_full);
    RUN(names_clean_and_shown_with_the_slot);
    RUN(a_shells_slot);
    RUN(chat_who_names_the_user_with_the_slot);
    RUN(messages_show_the_senders_slot);
    RUN(wall_is_rate_limited);
    RUN(a_long_message_cant_fake_a_header_on_a_row);
    RUN(history_cant_fake_a_header_on_a_row);
    RUN(an_emoji_counts_two_columns);
    RUN(two_walls_wait_at_once);
    RUN(a_waiting_wall_outlives_its_registration);
    RUN(a_waiting_chat_line_goes_with_its_registration);
    RUN(no_memory_to_wait);
    RUN(a_redirected_job_doesnt_make_room);
    RUN(who_lists_shells);
    RUN(unregister_cancels_the_chat_prompt);
    POOL_CASES
)
