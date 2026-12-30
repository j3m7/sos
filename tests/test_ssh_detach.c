// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/ssh/detach.c: the pool of detached SSH shells (docs/design/ssh-detach.md),
// with the real shell_core.c, and for the shell_core.c helpers it uses (shell_rebind(),
// shell_worth_keeping(), shell_last_command()). The command module is faked. Built twice: as
// on a Pico 2 W (no PSRAM pool) and, as test_ssh_detach_psram, over a pool (core/psheap.c over a
// buffer, docs/design/psram.md §7 phase 3), where the ring is HEAP_BULK's.

#include <stdint.h>
#include <stdlib.h>

#include "core/heap.h"
#include "core/heaptag.h"
#ifdef SOS_DETACH_PSRAM
#include "core/psheap.h"
#endif
#include "shell/complete.h"
#include "shell/login.h"
#include "shell/shell.h"
#include "shell/words.h"
#include "ssh/detach.h"
#include "bg_entry.h"
#include "test.h"
#include "core/loopwake.h"
#include "core/settings.h"
#include "stub_hostname.h"

// The settings can be saved (shell_dispatch() asks).
const char *settings_may_save(void) { return NULL; }

// The main loop's check at a pass's end (core/loopwake.h): did a step ask for no sleep? The next
// pass's start clears it, as loop_pass_begin() does on the board.
// The next pass at once: work ready (loop_due_now()), or room back (WAKE_LOOP).
static bool hurry_take(void) {
    bool hurried = loop_due_at() == 0;
    return (loop_pass_begin() & WAKE_LOOP) || hurried;
}

// --- fake channels ---------------------------------------------------------------------------

typedef struct {
    char in[1024];
    size_t in_len, in_pos;
    char out[16384];
    size_t out_len;
    int logouts;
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

static void fake_logout(void *ctx) {
    ((fake_t *)ctx)->logouts++;
}

static int fake_space(void *ctx) {
    (void)ctx;
    return 4096;
}

static const shell_io_t io = {          // like an SSH session
    .name = "ssh", .read = fake_read, .write = fake_write, .logout = fake_logout, .crlf = true,
    .write_space = fake_space,
};

#define NF 6
static fake_t fk[NF];

static void type(fake_t *f, const char *s) {
    size_t n = strlen(s);
    memcpy(f->in + f->in_len, s, n);
    f->in_len += n;
}

static void clear(fake_t *f) {
    f->out_len = 0;
    f->out[0] = '\0';
}

// --- fake command module ---------------------------------------------------------------------

const shell_cmd_t *const *shell_command_tables(const shell_t *sh) {
    (void)sh;
    return NULL;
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
    return false;
}

bool login_gate(shell_t *s, const char *cmd) {
    (void)s; (void)cmd;
    return false;
}

static int n_executed;

// "count <n>": n steps, a line each; n over 1000 writes 600 bytes a step as its room allows.
typedef struct {
    int left;
    bool big;
} count_t;
static int count_cancels;

static bool count_step(shell_t *sh, void *arg, bool cancel) {
    count_t *c = arg;
    if (cancel) {
        count_cancels++;
        free(c);
        return false;
    }
    if (c->big) {
        static char fill[600];
        memset(fill, 'x', sizeof(fill));
        int room = shell_write_space(sh);
        size_t n = room < (int)sizeof(fill) ? (size_t)(room > 0 ? room : 0) : sizeof(fill);
        shell_write(sh, fill, n);
    } else {
        shell_printf(sh, "count %d\n", c->left);
    }
    if (--c->left > 0)
        return true;
    free(c);
    return false;
}

static void start_count(shell_t *sh, int n) {
    count_t *c = calloc(1, sizeof(*c));
    c->left = n;
    c->big = n > 1000;
    shell_run_job(sh, count_step, c);
}

bool shell_execute(shell_t *sh, int argc, char **argv) {
    const char *cmd = argv[0];
    char *args = words_join(argc, argv);
    n_executed++;
    if (!strcmp(cmd, "logout") || !strcmp(cmd, "exit"))
        shell_logout(sh);                   // as shell.c's
    else if (!strcmp(cmd, "count"))         // a job printing a line a step: `count <n>`
        start_count(sh, args ? atoi(args) : 1);
    else if (!strcmp(cmd, "echo"))
        shell_printf(sh, "%s\n", args ? args : "");
    else
        shell_printf(sh, "<%s>\n", cmd);
    return true;
}

// A job we control: steps while `run`, printing `text` each step (or, with `fill`, as much as
// shell_write_space() allows), recording the space it saw before and after.
typedef struct {
    bool run, fill;
    const char *text;
    int steps, cancels;
    int space_before, space_after;
    int keys, last_key;             // raw mode: keys given to it
} job_t;

static bool job_step(shell_t *sh, void *arg, bool cancel) {
    job_t *j = arg;
    if (cancel) {
        j->cancels++;
        return false;
    }
    j->steps++;
    j->space_before = shell_write_space(sh);
    if (j->fill) {
        static char fill[SSH_DETACH_BUDGET * 2];
        memset(fill, 'f', sizeof(fill));
        size_t n = (size_t)j->space_before;
        shell_write(sh, fill, n < sizeof(fill) ? n : sizeof(fill));
    } else if (j->text) {
        shell_printf(sh, "%s", j->text);
    }
    j->space_after = shell_write_space(sh);
    return j->run;
}

static void raw_key(shell_t *sh, int key, void *arg) {
    (void)sh;
    job_t *j = arg;
    j->keys++;
    j->last_key = key;
}

// Answers to questions.
static char answered[64];
static int n_answered;

static void on_answer(shell_t *sh, char *answer, void *arg) {
    (void)sh; (void)arg;
    snprintf(answered, sizeof(answered), "%s", answer ? answer : "(cancelled)");
    n_answered++;
}

// --- the heap --------------------------------------------------------------------------------

// SRAM's free bytes as the board's heap would say them (core/heap.c's, weak in heaptag.c):
// plenty, unless a test puts SRAM short of its reserve.
static size_t fake_free = SIZE_MAX;
size_t heap_free(void) {
    return fake_free;
}

#ifdef SOS_DETACH_PSRAM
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
#ifdef SOS_DETACH_PSRAM
    fill_pool();
#endif
}

// --- the shells, as sshd.c allocates and frees them ------------------------------------------

#define NFREED 8
static char freed_who[NFREED][48];
static char freed_why[NFREED][64];
static int n_freed;

static void free_hook(ssh_shell_t *s, const char *reason) {
    if (n_freed < NFREED) {
        snprintf(freed_who[n_freed], sizeof(freed_who[0]), "%s", s->who);
        snprintf(freed_why[n_freed], sizeof(freed_why[0]), "%s", reason);
    }
    n_freed++;
    CHECK(s->ring == NULL);                 // released by detach.c before the hook
    bool listed = false;                    // found until it is gone: a cancelled job's record names its key
    for (unsigned i = 0; i < SOS_SSH_MAX_DETACHED; i++)
        listed |= detach_get(i) == s;
    CHECK(listed);
    shell_end(&s->sh);
    shell_forget(&s->sh);                   // as sshd's free_shell(): out of shell_nth()'s list
    heap_release(HEAP_SHELL, s);
}

// Was a shell named `who` freed with `why`?
static bool was_freed(const char *who, const char *why) {
    for (int i = 0; i < n_freed && i < NFREED; i++)
        if (!strcmp(freed_who[i], who) && !strcmp(freed_why[i], why))
            return true;
    return false;
}

static ssh_shell_t *new_shell_as(const char *who, fake_t *f, uint8_t key, uint16_t uid);
static ssh_shell_t *new_shell(const char *who, fake_t *f, uint8_t key) {
    return new_shell_as(who, f, key, 0);
}

static ssh_shell_t *new_shell_as(const char *who, fake_t *f, uint8_t key, uint16_t uid) {
    ssh_shell_t *s = heap_zalloc(HEAP_SHELL, sizeof(ssh_shell_t));
    CHECK(s != NULL);
    memset(f, 0, sizeof(*f));
    shell_init(&s->sh, &io, f);
    snprintf(s->who, sizeof(s->who), "%s", who);
    snprintf(s->from, sizeof(s->from), "192.168.1.79");
    for (unsigned i = 0; i < 32; i++)
        s->key[i] = (uint8_t)(key + i);
    s->key_len = 32;
    s->uid = uid;
    s->slot = 0;
    clear(f);
    return s;
}

// End a shell that was never detached (or failed to detach), as sshd does.
static void drop(ssh_shell_t *s) {
    shell_end(&s->sh);
    shell_forget(&s->sh);                   // `&` walks shell_nth(): no freed shell left in it
    heap_release(HEAP_SHELL, s);
}

static void setup(void) {
#ifdef SOS_DETACH_PSRAM
    drain();
#endif
    fake_free = SIZE_MAX;
    memset(fk, 0, sizeof(fk));
    detach_set_free(free_hook);
    n_freed = 0;
    n_executed = 0;
    n_answered = 0;
    answered[0] = '\0';
    memset(freed_who, 0, sizeof(freed_who));
    memset(freed_why, 0, sizeof(freed_why));
}

static void finish(void) {
    detach_free_all("end of test");
    CHECK_EQ(detach_count(), 0);
    CHECK_EQ(heap_tag_used(HEAP_SHELL), 0);
}

// The ring, linearised.
static char ring_out[SSH_DETACH_RING + 1];
static const char *ring_text(const ssh_shell_t *s) {
    for (size_t i = 0; i < s->ring_len; i++)
        ring_out[i] = s->ring[(s->ring_start + i) % SSH_DETACH_RING];
    ring_out[s->ring_len] = '\0';
    return ring_out;
}

// What is no longer listed: the key whose first byte is `gone_key`, for the user `gone_uid` (or
// for every user, with ANY_USER). A login is listed unless it is that one.
#define ANY_USER 0xffff
static int gone_key = -1;
static uint16_t gone_uid;
static bool listed(uint16_t uid, const uint8_t *key, size_t len) {
    return !(len && key[0] == gone_key && (gone_uid == ANY_USER || gone_uid == uid));
}

#define MIN_US (60ull * 1000000)

// --- detach_wanted ---------------------------------------------------------------------------

TEST(wanted_only_with_something_to_keep) {
    setup();
    ssh_shell_t *s = new_shell("alice", &fk[0], 1);
    CHECK(!detach_wanted(s));                       // idle prompt
    type(&fk[0], "ech");                            // a half-typed line alone isn't worth it
    shell_poll(&s->sh);
    CHECK(!detach_wanted(s));
    CHECK(!shell_worth_keeping(&s->sh));

    job_t j = {.run = true};
    shell_run_job(&s->sh, job_step, &j);
    CHECK(detach_wanted(s));                        // a job
    type(&fk[0], "echo hi\r");                      // typed ahead while it runs
    shell_poll(&s->sh);
    j.run = false;
    shell_poll(&s->sh);                             // the job ends; the input still waits
    CHECK(!shell_job_running(&s->sh));
    CHECK(s->sh.ahead.len > 0);
    CHECK(detach_wanted(s));                        // typed-ahead input
    shell_poll(&s->sh);                             // runs it
    CHECK_EQ(s->sh.ahead.len, 0);
    CHECK(!detach_wanted(s));

    shell_ask(&s->sh, "Name? ", false, on_answer, NULL);
    CHECK(detach_wanted(s));                        // an open question
    type(&fk[0], "bob\r");
    shell_poll(&s->sh);
    CHECK(!strcmp(answered, "bob"));
    CHECK(!detach_wanted(s));

    job_t r = {.run = true};
    shell_run_raw(&s->sh, job_step, raw_key, &r);
    CHECK(shell_worth_keeping(&s->sh));
    CHECK(detach_wanted(s));                        // a full-screen program too
    drop(s);
    CHECK_EQ(r.cancels, 1);
    finish();
}

// --- detach_shell ----------------------------------------------------------------------------

TEST(detach_keeps_question_and_history) {
    setup();
    ssh_shell_t *s = new_shell("alice", &fk[0], 1);
    type(&fk[0], "echo one\recho two\r");
    shell_poll(&s->sh);
    shell_ask(&s->sh, "Name? ", false, on_answer, NULL);
    const char *why = NULL;
    CHECK(detach_shell(s, 1000, &why));
    CHECK(s->sh.io == &detach_io);
    CHECK(s->sh.ctx == s);
    CHECK_EQ(s->slot, -1);
    CHECK(s->ring != NULL);
    CHECK_EQ(s->ring_len, 0);
    CHECK_EQ(s->detached_us, 1000);
    CHECK_EQ(s->idle_us, 1000);                     // an open question is idle
    CHECK(s->sh.ask.fn == on_answer);
    CHECK(!strcmp(shell_last_command(&s->sh), "echo two"));
    CHECK_EQ(detach_count(), 1);
    CHECK(detach_get(0) == s);
    CHECK(detach_get(1) == NULL);
    CHECK(detach_get(SOS_SSH_MAX_DETACHED) == NULL);
    CHECK(!strcmp(detach_state(s), "question open"));
    fk[0].in_len = fk[0].in_pos = 0;
    detach_poll(2000, NULL, NULL);                        // nothing happens to it
    CHECK(s->sh.ask.fn == on_answer);
    CHECK_EQ(n_answered, 0);
    CHECK_EQ(fk[0].logouts, 0);
    finish();
    CHECK(was_freed("alice", "end of test"));
}

// Without a free function nothing detached could ever be freed (sshd once forgot to set it: a
// released shell then left the table unfreed and unlogged), so detaching is refused.
TEST(no_free_function_no_detach) {
    setup();
    detach_set_free(NULL);
    ssh_shell_t *s = new_shell("alice", &fk[0], 1);
    job_t j = {.run = true, .text = "tick\n"};
    shell_run_job(&s->sh, job_step, &j);
    const char *why = NULL;
    CHECK(!detach_shell(s, 5, &why));
    CHECK(why && !strcmp(why, "not set up"));
    CHECK_EQ(detach_count(), 0);
    CHECK(s->sh.io == &io);                         // untouched
    j.run = false;
    drop(s);
    detach_set_free(free_hook);
    finish();
}

// A detached shell that runs a root line is freed when its key may no longer `sudo`; one that runs
// nothing of root's is not (docs/design/sudo.md §5.3).
static bool sudo_ok;
static bool key_may(const uint8_t *key, size_t len) { (void)key, (void)len; return sudo_ok; }
TEST(a_detached_root_line_ends_with_its_keys_right) {
    setup();
    ssh_shell_t *s = new_shell("alice", &fk[0], 1);
    job_t j = {.run = true, .text = "tick\n"};
    shell_run_job(&s->sh, job_step, &j);
    const char *why = NULL;
    CHECK(detach_shell(s, 5, &why));
    sudo_ok = false;
    detach_poll(10, NULL, key_may);
    CHECK_EQ(j.steps, 1);
    CHECK_EQ(detach_count(), 1);
    s->sh.job.elevated = SHELL_ELEVATED_LEFT;
    sudo_ok = true;
    detach_poll(20, NULL, key_may);
    CHECK_EQ(j.steps, 2);
    CHECK_EQ(detach_count(), 1);
    sudo_ok = false;
    detach_poll(30, NULL, key_may);
    CHECK_EQ(detach_count(), 0);
    CHECK(was_freed("alice", "its key may no longer sudo, and it ran a root command"));
    finish();
}

TEST(detached_job_keeps_running) {
    setup();
    ssh_shell_t *s = new_shell("alice", &fk[0], 1);
    job_t j = {.run = true, .text = "tick\n"};
    shell_run_job(&s->sh, job_step, &j);
    shell_poll(&s->sh);
    CHECK_EQ(j.steps, 1);
    clear(&fk[0]);
    const char *why = NULL;
    CHECK(detach_shell(s, 5, &why));
    CHECK_EQ(s->idle_us, 0);                        // busy
    CHECK(!strcmp(detach_state(s), "running"));
    detach_poll(10, NULL, NULL);
    detach_poll(20, NULL, NULL);
    detach_poll(30, NULL, NULL);
    CHECK_EQ(j.steps, 4);
    CHECK_EQ(fk[0].out_len, 0);                     // nothing reaches the old channel
    CHECK(!strcmp(ring_text(s), "tick\r\ntick\r\ntick\r\n"));   // as the terminal would get it
    CHECK_EQ(s->idle_us, 0);
    j.run = false;
    detach_poll(40, NULL, NULL);                          // the job ends: the prompt goes in the ring
    CHECK(!strcmp(ring_text(s), "tick\r\ntick\r\ntick\r\ntick\r\nsos> "));
    CHECK_EQ(s->idle_us, 40);
    CHECK(!strcmp(detach_state(s), "idle"));
    // Attached: the replay ends with the prompt, which is erased and drawn once more.
    detach_attach(s, &io, &fk[1], 0, 40);
    CHECK(!strcmp(fk[1].out, "attached to d1 (detached 0m ago)\r\n"
                             "tick\r\ntick\r\ntick\r\ntick\r\nsos> \r\x1b[Ksos> "));
    drop(s);
    finish();
    CHECK_EQ(j.cancels, 0);
}

// --- the ring --------------------------------------------------------------------------------

TEST(ring_keeps_the_newest_bytes) {
    setup();
    ssh_shell_t *s = new_shell("alice", &fk[0], 1);
    shell_ask(&s->sh, "Name? ", false, on_answer, NULL);
    const char *why = NULL;
    CHECK(detach_shell(s, 1, &why));
    shell_printf(&s->sh, "hello\n");
    CHECK(!strcmp(ring_text(s), "hello\r\n"));
    CHECK_EQ(s->ring_dropped, 0);

    // 3000 + 3000 bytes: the ring wraps and keeps the last 4096.
    static char a[3000], b[3000], want[SSH_DETACH_RING];
    for (size_t i = 0; i < sizeof(a); i++) {
        a[i] = (char)('a' + i % 26);
        b[i] = (char)('A' + i % 26);
    }
    shell_write(&s->sh, a, sizeof(a));
    shell_write(&s->sh, b, sizeof(b));
    CHECK_EQ(s->ring_len, SSH_DETACH_RING);
    CHECK_EQ(s->ring_dropped, 7 + 6000 - SSH_DETACH_RING);
    size_t from_a = SSH_DETACH_RING - sizeof(b);
    memcpy(want, a + sizeof(a) - from_a, from_a);
    memcpy(want + from_a, b, sizeof(b));
    CHECK_MEM(ring_text(s), want, SSH_DETACH_RING);
    CHECK(s->ring_start != 0);                      // it did wrap

    // One write larger than the ring (sshd's channel gets them whole, not through shell_write's
    // 256-byte translation buffer): only its end is kept.
    static char big[SSH_DETACH_RING + 1000];
    for (size_t i = 0; i < sizeof(big); i++)
        big[i] = (char)('0' + i % 10);
    size_t dropped = s->ring_dropped;
    detach_io.write(s, big, (int)sizeof(big));
    CHECK_EQ(s->ring_len, SSH_DETACH_RING);
    CHECK_EQ(s->ring_dropped, dropped + SSH_DETACH_RING + 1000);
    CHECK_MEM(ring_text(s), big + 1000, SSH_DETACH_RING);

    // An exact fit, then one byte more.
    static char fit[SSH_DETACH_RING];
    memset(fit, 'z', sizeof(fit));
    dropped = s->ring_dropped;
    detach_io.write(s, fit, (int)sizeof(fit));
    CHECK_EQ(s->ring_dropped, dropped + SSH_DETACH_RING);
    CHECK_MEM(ring_text(s), fit, SSH_DETACH_RING);
    detach_io.write(s, "!", 1);
    CHECK_EQ(s->ring_dropped, dropped + SSH_DETACH_RING + 1);
    CHECK_EQ(ring_text(s)[SSH_DETACH_RING - 1], '!');
    CHECK_EQ(ring_text(s)[0], 'z');
    detach_io.write(s, "", 0);                      // nothing
    CHECK_EQ(s->ring_len, SSH_DETACH_RING);
    finish();
}

// --- detach_attach ---------------------------------------------------------------------------

TEST(attach_replays_and_redraws) {
    setup();
    ssh_shell_t *s = new_shell("alice", &fk[0], 1);
    type(&fk[0], "echo one\r");
    shell_poll(&s->sh);
    shell_ask(&s->sh, "Name? ", false, on_answer, NULL);
    type(&fk[0], "ab\x1b[");                        // a half-typed answer, then half an arrow
    shell_poll(&s->sh);
    const uint64_t t0 = 7 * MIN_US;
    const char *why = NULL;
    CHECK(detach_shell(s, t0, &why));
    clear(&fk[0]);
    // 500 lines of 10 bytes on the terminal: the first 904 bytes are overwritten, so the replay
    // starts at line 91 and 910 bytes are not shown.
    for (int i = 0; i < 500; i++)
        shell_printf(&s->sh, "line %03d\n", i);
    CHECK_EQ(s->ring_dropped, 5000 - SSH_DETACH_RING);
    // The keys decoder must start afresh on the new channel even if something left it mid-way.
    keys_feed(&s->sh.in.keys, 0x1b);
    keys_feed(&s->sh.in.keys, '[');

    detach_attach(s, &io, &fk[1], 3, t0 + 12 * MIN_US + 5);
    CHECK(s->sh.io == &io);
    CHECK(s->sh.ctx == &fk[1]);
    CHECK_EQ(s->slot, 3);
    CHECK(s->ring == NULL);
    CHECK_EQ(s->ring_len, 0);
    CHECK_EQ(s->ring_dropped, 0);
    CHECK_EQ(s->idle_us, 0);
    CHECK(detach_get(0) == NULL);
    CHECK_EQ(detach_count(), 0);
    const char *out = fk[1].out;
    const char *head = "attached to d1 (detached 12m ago)\r\n"
                       "[... 910 bytes not shown ...]\r\n"
                       "line 091\r\nline 092\r\n";
    CHECK(!strncmp(out, head, strlen(head)));
    const char *tail = "line 498\r\nline 499\r\n\r\x1b[KName? ab";
    CHECK(fk[1].out_len >= strlen(tail) && !strcmp(out + fk[1].out_len - strlen(tail), tail));
    CHECK(strstr(out, "line 090") == NULL);
    CHECK_EQ(fk[0].out_len, 0);                     // nothing to the old channel
    CHECK(s->sh.ask.fn == on_answer);
    CHECK(!strcmp(shell_last_command(&s->sh), "echo one"));
    // The key typed on the new terminal arrives intact (not eaten as the end of "ESC [").
    type(&fk[1], "x\r");
    shell_poll(&s->sh);
    CHECK(!strcmp(answered, "abx"));
    // It is attached: detach_poll doesn't touch it, and it's for sshd to free.
    detach_poll(t0 + 100 * MIN_US, NULL, NULL);
    CHECK_EQ(n_freed, 0);
    drop(s);
    finish();
}

// A full-screen program: nothing is replayed, the program gets KEY_ATTACHED and redraws itself.
TEST(attach_full_screen_gets_key_attached) {
    setup();
    ssh_shell_t *s = new_shell("alice", &fk[0], 1);
    job_t r = {.run = true};
    shell_run_raw(&s->sh, job_step, raw_key, &r);
    CHECK(detach_wanted(s));
    const char *why = NULL;
    CHECK(detach_shell(s, MIN_US, &why));
    detach_poll(MIN_US + 1, NULL, NULL);
    CHECK(r.steps > 0);                             // it goes on running
    CHECK_EQ(r.space_before, 0);                    // and draws nothing
    shell_write(&s->sh, "\x1b[?1049l", 8);         // whatever it did write isn't replayed
    CHECK_EQ(r.keys, 0);
    clear(&fk[1]);
    detach_attach(s, &io, &fk[1], 2, 13 * MIN_US);
    CHECK(s->ring == NULL);
    CHECK_EQ(s->slot, 2);
    CHECK_EQ(r.keys, 1);
    CHECK_EQ(r.last_key, KEY_ATTACHED);
    CHECK(!strcmp(fk[1].out, "attached to d1 (detached 12m ago)\r\n"));
    // Keys from the new terminal reach it.
    type(&fk[1], "q");
    shell_poll(&s->sh);
    CHECK_EQ(r.last_key, 'q');
    drop(s);
    CHECK_EQ(r.cancels, 1);
    finish();
}

// The overwritten part ended on a line break: the ring starts on a whole line, none is skipped.
TEST(attach_drop_on_line_boundary_skips_nothing) {
    setup();
    ssh_shell_t *s = new_shell("alice", &fk[0], 1);
    job_t j = {.run = true};
    shell_run_job(&s->sh, job_step, &j);
    const char *why = NULL;
    CHECK(detach_shell(s, 0, &why));
    // 522 lines of 8 bytes ("l00000\r\n"): the ring holds 512 of them exactly, 10 are dropped.
    for (int i = 0; i < 522; i++)
        shell_printf(&s->sh, "l%05d\n", i);
    CHECK_EQ(s->ring_dropped, 80);
    clear(&fk[1]);
    detach_attach(s, &io, &fk[1], 1, MIN_US);
    const char *head = "attached to d1 (detached 1m ago)\r\n"
                       "[... 80 bytes not shown ...]\r\n"
                       "l00010\r\nl00011\r\n";
    CHECK(!strncmp(fk[1].out, head, strlen(head)));
    drop(s);
    finish();
}

TEST(attach_without_drops_shows_all) {
    setup();
    ssh_shell_t *a = new_shell("alice", &fk[0], 1);
    ssh_shell_t *b = new_shell("bob", &fk[1], 2);
    shell_ask(&a->sh, "A? ", false, on_answer, NULL);
    job_t j = {.run = true, .text = "out"};         // no newline: the replay ends mid-line
    shell_run_job(&b->sh, job_step, &j);
    const char *why = NULL;
    CHECK(detach_shell(a, 0, &why));
    CHECK(detach_shell(b, 0, &why));
    CHECK(detach_get(1) == b);
    detach_poll(10, NULL, NULL);
    detach_poll(20, NULL, NULL);
    CHECK(!strcmp(ring_text(b), "outout"));
    detach_attach(b, &io, &fk[2], 1, 65 * MIN_US);
    // d2, no "not shown" line, all the ring; a job runs, so no prompt: a newline to end its line.
    CHECK(!strcmp(fk[2].out, "attached to d2 (detached 1h05m ago)\r\noutout\r\n"));
    CHECK(detach_get(1) == NULL);
    CHECK(detach_get(0) == a);
    // The job goes on, on the new channel.
    clear(&fk[2]);
    shell_poll(&b->sh);
    CHECK_EQ(j.steps, 3);
    CHECK(!strcmp(fk[2].out, "out"));
    // a: nothing written while detached, the question's prompt again.
    detach_attach(a, &io, &fk[3], 2, 0);
    CHECK(!strcmp(fk[3].out, "attached to d1 (detached 0m ago)\r\n\r\x1b[KA? "));
    CHECK_EQ(detach_count(), 0);
    drop(a);
    drop(b);
    CHECK_EQ(j.cancels, 1);
    finish();
}

TEST(attach_ring_without_newline_after_drop) {
    setup();
    ssh_shell_t *s = new_shell("alice", &fk[0], 1);
    shell_ask(&s->sh, "Q? ", false, on_answer, NULL);
    const char *why = NULL;
    CHECK(detach_shell(s, 0, &why));
    static char big[SSH_DETACH_RING + 10];
    memset(big, 'y', sizeof(big));
    detach_io.write(s, big, (int)sizeof(big));
    detach_attach(s, &io, &fk[1], 0, 0);
    // No line boundary at all: shown as it is, with the 10 dropped bytes noted.
    const char *head = "attached to d1 (detached 0m ago)\r\n[... 10 bytes not shown ...]\r\nyyy";
    CHECK(!strncmp(fk[1].out, head, strlen(head)));
    CHECK_EQ(fk[1].out_len, strlen("attached to d1 (detached 0m ago)\r\n[... 10 bytes not shown "
                                   "...]\r\n") + SSH_DETACH_RING + strlen("\r\x1b[KQ? "));
    drop(s);
    finish();
}

// --- the output budget -----------------------------------------------------------------------

TEST(write_space_budget_per_pass) {
    setup();
    ssh_shell_t *s = new_shell("alice", &fk[0], 1);
    job_t j = {.run = true, .fill = true};
    shell_run_job(&s->sh, job_step, &j);
    const char *why = NULL;
    CHECK(detach_shell(s, 0, &why));
    CHECK_EQ(shell_write_space(&s->sh), SSH_DETACH_BUDGET);
    detach_poll(1, NULL, NULL);
    CHECK_EQ(j.space_before, SSH_DETACH_BUDGET);
    CHECK_EQ(j.space_after, 0);
    CHECK_EQ(s->ring_len, SSH_DETACH_BUDGET);
    detach_poll(2, NULL, NULL);                           // a new pass, a new budget
    CHECK_EQ(j.space_before, SSH_DETACH_BUDGET);
    CHECK_EQ(j.space_after, 0);
    CHECK_EQ(s->ring_len, SSH_DETACH_RING);
    shell_write(&s->sh, "x", 1);                    // over budget, still kept
    CHECK_EQ(shell_write_space(&s->sh), 0);
    CHECK_EQ(s->ring_dropped, 1);
    // Raw mode: nothing at all.
    detach_poll(3, NULL, NULL);
    job_t r = {.run = true};
    shell_run_raw(&s->sh, job_step, raw_key, &r);
    CHECK_EQ(shell_write_space(&s->sh), 0);
    detach_poll(4, NULL, NULL);
    CHECK_EQ(r.space_before, 0);
    finish();
    CHECK_EQ(r.cancels, 1);
}

// wake-on-event.md §3.1: a detached shell held to its budget hurries the next pass (its ring
// always takes more); one that prints a little on each step still sleeps.
TEST(budget_used_hurries_the_next_pass) {
    setup();
    ssh_shell_t *s = new_shell("alice", &fk[0], 1);
    job_t j = {.run = true, .fill = true};
    shell_run_job(&s->sh, job_step, &j);
    const char *why = NULL;
    CHECK(detach_shell(s, 0, &why));
    (void)hurry_take();
    detach_poll(1, NULL, NULL);
    CHECK_EQ(s->pass_output, SSH_DETACH_BUDGET);
    CHECK(hurry_take());
    detach_poll(2, NULL, NULL);                           // still held to it
    CHECK(hurry_take());
    j.fill = false;
    j.text = "a line\n";
    detach_poll(3, NULL, NULL);
    CHECK(s->pass_output > 0 && s->pass_output <= SSH_DETACH_BUDGET / 2);
    CHECK(!hurry_take());
    finish();
}

// --- cleanup ---------------------------------------------------------------------------------

TEST(idle_shell_freed_after_keep_time) {
    setup();
    ssh_shell_t *s = new_shell("alice", &fk[0], 1);
    shell_ask(&s->sh, "Q? ", false, on_answer, NULL);
    const char *why = NULL;
    CHECK(detach_shell(s, 1000, &why));
    detach_poll(1000 + SSH_DETACH_KEEP_US - 1, NULL, NULL);
    CHECK_EQ(detach_count(), 1);
    CHECK_EQ(n_freed, 0);
    detach_poll(1000 + SSH_DETACH_KEEP_US, NULL, NULL);
    CHECK_EQ(detach_count(), 0);
    CHECK_EQ(n_freed, 1);
    CHECK(was_freed("alice", "idle for 30 minutes"));
    finish();
}

TEST(busy_shell_kept_and_idle_clock_restarts) {
    setup();
    ssh_shell_t *s = new_shell("alice", &fk[0], 1);
    job_t j = {.run = true};
    shell_run_job(&s->sh, job_step, &j);
    const char *why = NULL;
    CHECK(detach_shell(s, 0, &why));
    detach_poll(3 * SSH_DETACH_KEEP_US, NULL, NULL);      // busy: never freed for time
    detach_poll(10 * SSH_DETACH_KEEP_US, NULL, NULL);
    CHECK_EQ(n_freed, 0);
    CHECK_EQ(s->idle_us, 0);
    const uint64_t t1 = 11 * SSH_DETACH_KEEP_US;
    j.run = false;
    detach_poll(t1, NULL, NULL);                          // the job ends: idle from now
    CHECK_EQ(s->idle_us, t1);
    j.run = true;
    shell_run_job(&s->sh, job_step, &j);            // busy again (as typed-ahead input would be)
    detach_poll(t1 + SSH_DETACH_KEEP_US - 1, NULL, NULL);
    CHECK_EQ(s->idle_us, 0);
    const uint64_t t2 = t1 + SSH_DETACH_KEEP_US;
    j.run = false;
    detach_poll(t2, NULL, NULL);
    CHECK_EQ(s->idle_us, t2);
    detach_poll(t1 + SSH_DETACH_KEEP_US + 10, NULL, NULL);    // the old clock would have freed it
    CHECK_EQ(n_freed, 0);
    detach_poll(t2 + SSH_DETACH_KEEP_US, NULL, NULL);
    CHECK(was_freed("alice", "idle for 30 minutes"));
    CHECK_EQ(j.cancels, 0);
    finish();
}

TEST(a_key_no_longer_listed_for_its_user_frees) {
    setup();
    ssh_shell_t *a = new_shell("alice", &fk[0], 1);
    ssh_shell_t *b = new_shell("bob", &fk[1], 50);
    job_t ja = {.run = true}, jb = {.run = true};
    shell_run_job(&a->sh, job_step, &ja);
    shell_run_job(&b->sh, job_step, &jb);
    const char *why = NULL;
    CHECK(detach_shell(a, 0, &why));
    CHECK(detach_shell(b, 0, &why));
    gone_key = 0;
    detach_poll(1, listed, NULL);
    CHECK_EQ(n_freed, 0);
    CHECK(jb.steps > 0);
    int steps = jb.steps;
    gone_key = 50;                                  // bob's key is removed
    gone_uid = ANY_USER;
    detach_poll(2, listed, NULL);
    CHECK_EQ(jb.steps, steps);                      // it runs nothing more
    CHECK_EQ(n_freed, 1);
    CHECK(was_freed("bob", "its key is no longer listed for its user"));
    CHECK_EQ(jb.cancels, 1);                        // its job cancelled by shell_end()
    CHECK(detach_get(0) == a);
    CHECK(detach_get(1) == NULL);
    finish();
    CHECK(was_freed("alice", "end of test"));
}

// One key logged in as two users (docs/design/users.md §5.3): taking the key off one of them
// frees that user's detached shell and leaves the other's alone; `user del` and `key del` do the
// same through the one question the poll asks, "is this key still listed for this user".
TEST(a_user_taken_off_a_shared_key_frees_only_its_shells) {
    setup();
    ssh_shell_t *a = new_shell_as("root", &fk[0], 7, 0);
    ssh_shell_t *b = new_shell_as("bob", &fk[1], 7, 1001);      // the same key
    job_t j[2] = {{.run = true}, {.run = true}};
    shell_run_job(&a->sh, job_step, &j[0]);
    shell_run_job(&b->sh, job_step, &j[1]);
    const char *why = NULL;
    CHECK(detach_shell(a, 0, &why) && detach_shell(b, 0, &why));
    gone_key = 7;
    gone_uid = 1001;                                // `key del 1 bob`, or `user del bob`
    detach_poll(1, listed, NULL);
    CHECK_EQ(n_freed, 1);
    CHECK(was_freed("bob", "its key is no longer listed for its user"));
    CHECK_EQ(j[0].cancels, 0);
    CHECK_EQ(j[1].cancels, 1);
    CHECK(detach_get(0) == a && detach_get(1) == NULL);
    gone_uid = 1002;                                // a user that has no shell here
    detach_poll(2, listed, NULL);
    CHECK_EQ(n_freed, 1);
    gone_uid = 0;                                   // then root's
    detach_poll(3, listed, NULL);
    CHECK_EQ(n_freed, 2);
    CHECK(was_freed("root", "its key is no longer listed for its user"));
    CHECK_EQ(detach_count(), 0);
    gone_key = -1;
    finish();
}

TEST(typed_ahead_logout_frees) {
    setup();
    ssh_shell_t *s = new_shell("alice", &fk[0], 1);
    job_t j = {.run = true};
    shell_run_job(&s->sh, job_step, &j);
    type(&fk[0], "echo bye\rlogout\r");             // typed while the job ran
    shell_poll(&s->sh);
    CHECK(s->sh.ahead.len > 0);
    const char *why = NULL;
    CHECK(detach_shell(s, 0, &why));
    detach_poll(1, NULL, NULL);                           // the job steps on
    j.run = false;
    detach_poll(2, NULL, NULL);                           // it ends; the input waits for the next pass
    CHECK_EQ(n_freed, 0);
    CHECK_EQ(s->idle_us, 0);                        // typed-ahead input: busy
    detach_poll(3, NULL, NULL);                           // runs it: echo, then logout
    CHECK_EQ(n_executed, 2);
    CHECK_EQ(n_freed, 1);
    CHECK(was_freed("alice", "logged out"));
    CHECK_EQ(fk[0].logouts, 0);                     // not the old channel's logout
    finish();
}

TEST(ctrl_d_and_direct_logout_free) {
    setup();
    ssh_shell_t *a = new_shell("alice", &fk[0], 1);
    ssh_shell_t *b = new_shell("bob", &fk[1], 2);
    job_t ja = {.run = true};
    shell_run_job(&a->sh, job_step, &ja);
    type(&fk[0], "\x04");                           // Ctrl-D typed ahead
    shell_poll(&a->sh);
    shell_ask(&b->sh, "Q? ", false, on_answer, NULL);
    const char *why = NULL;
    CHECK(detach_shell(a, 0, &why));
    CHECK(detach_shell(b, 0, &why));
    ja.run = false;
    detach_poll(1, NULL, NULL);
    CHECK_EQ(n_freed, 0);
    detach_poll(2, NULL, NULL);
    CHECK(was_freed("alice", "logged out"));
    b->sh.io->logout(b->sh.ctx);                    // as `logout` from a script would
    CHECK(b->logged_out);
    detach_poll(3, NULL, NULL);
    CHECK(was_freed("bob", "logged out"));
    CHECK_EQ(n_freed, 2);
    CHECK_EQ(fk[0].logouts + fk[1].logouts, 0);
    finish();
}

// --- a full pool -----------------------------------------------------------------------------

TEST(pool_full_of_busy_shells_refuses) {
    setup();
    ssh_shell_t *s[SOS_SSH_MAX_DETACHED];
    job_t j[SOS_SSH_MAX_DETACHED + 1];
    memset(j, 0, sizeof(j));
    const char *why = NULL;
    char name[16];
    for (unsigned i = 0; i < SOS_SSH_MAX_DETACHED; i++) {
        snprintf(name, sizeof(name), "s%u", i);
        s[i] = new_shell(name, &fk[i], (uint8_t)(i + 1));
        j[i].run = true;
        shell_run_job(&s[i]->sh, job_step, &j[i]);
        CHECK(detach_shell(s[i], 100 + i, &why));
    }
    CHECK_EQ(detach_count(), SOS_SSH_MAX_DETACHED);
    ssh_shell_t *x = new_shell("extra", &fk[NF - 1], 99);
    j[SOS_SSH_MAX_DETACHED].run = true;
    shell_run_job(&x->sh, job_step, &j[SOS_SSH_MAX_DETACHED]);
    x->slot = 4;
    why = NULL;
    size_t used = heap_tag_used(HEAP_SHELL);
    CHECK(!detach_shell(x, 500, &why));
    CHECK(why && !strcmp(why, "no room"));
    CHECK(x->sh.io == &io);                         // untouched
    CHECK(x->sh.ctx == &fk[NF - 1]);
    CHECK_EQ(x->slot, 4);
    CHECK(x->ring == NULL);
    CHECK_EQ(x->detached_us, 0);
    CHECK(shell_job_running(&x->sh));
    CHECK_EQ(heap_tag_used(HEAP_SHELL), used);      // no ring left behind
    CHECK_EQ(n_freed, 0);                           // running work isn't ended to make room
    for (unsigned i = 0; i < SOS_SSH_MAX_DETACHED; i++)
        CHECK(detach_get(i) == s[i]);

    // One of them goes idle: it makes room.
    j[0].run = false;
    detach_poll(600, NULL, NULL);
    CHECK(s[0]->idle_us == 600);
    CHECK(detach_shell(x, 700, &why));
    CHECK(was_freed("s0", "idle, room for a newly detached shell"));
    CHECK_EQ(n_freed, 1);
    CHECK(detach_get(0) == x);
    CHECK_EQ(x->slot, -1);
    CHECK(x->sh.io == &detach_io);
    CHECK_EQ(detach_count(), SOS_SSH_MAX_DETACHED);
    finish();
}

TEST(pool_full_oldest_idle_makes_room) {
    setup();
    ssh_shell_t *a = new_shell("alice", &fk[0], 1);
    ssh_shell_t *b = new_shell("bob", &fk[1], 2);
    ssh_shell_t *c = new_shell("carol", &fk[2], 3);
    shell_ask(&a->sh, "A? ", false, on_answer, NULL);
    shell_ask(&b->sh, "B? ", false, on_answer, NULL);
    shell_ask(&c->sh, "C? ", false, on_answer, NULL);
    const char *why = NULL;
    CHECK(detach_shell(a, 200, &why));              // entry 0, idle since 200
    CHECK(detach_shell(b, 100, &why));              // entry 1, idle since 100: the oldest
    CHECK(detach_shell(c, 300, &why));
    CHECK(was_freed("bob", "idle, room for a newly detached shell"));
    CHECK_EQ(n_freed, 1);
    CHECK(detach_get(0) == a);
    CHECK(detach_get(1) == c);
    finish();
}

// SRAM short of its reserve, as on a Pico 2 W (or a Plus with its pool full): the ring takes it
// from the reserve as heap_alloc() always let it (heap_alloc_bulk_unreserved(), #1164, #1163): a
// dropped connection keeps its running work. Only a full pool counts a fallback; a Pico 2 W has
// none to fall back from.
TEST(a_detach_short_of_the_reserve_still_gets_its_ring) {
    setup();
    sram_only();
    ssh_shell_t *s = new_shell("alice", &fk[0], 1);
    job_t j = {.run = true};
    shell_run_job(&s->sh, job_step, &j);
    fake_free = HEAP_RESERVE;
    size_t fb = heap_bulk_fallbacks();
    const char *why = NULL;
    CHECK(detach_shell(s, 100, &why));
    CHECK(s->ring != NULL);
    CHECK(heap_pool_of(s->ring) == HEAP_POOL_SRAM);
#ifdef SOS_DETACH_PSRAM
    CHECK_EQ(heap_bulk_fallbacks(), fb + 1);
#else
    CHECK_EQ(heap_bulk_fallbacks(), fb);
#endif
    CHECK(shell_job_running(&s->sh));
    fake_free = SIZE_MAX;
    finish();
    CHECK_EQ(j.cancels, 1);
}

// --- keys and freeing all --------------------------------------------------------------------

TEST(a_login_matches_with_the_same_user_and_the_same_key) {
    setup();
    ssh_shell_t *s = new_shell_as("alice", &fk[0], 1, 1000);
    uint8_t k[SSH_KEY_BLOB_MAX];
    memcpy(k, s->key, s->key_len);
    CHECK(detach_login_matches(s, 1000, k, s->key_len));
    CHECK(!detach_login_matches(s, 1001, k, s->key_len));       // the same key, another user
    CHECK(!detach_login_matches(s, 0, k, s->key_len));          // root, the same key
    CHECK(!detach_login_matches(s, 1000, k, (size_t)s->key_len - 1));
    CHECK(!detach_login_matches(s, 1000, k, (size_t)s->key_len + 1));
    k[31] ^= 1;
    CHECK(!detach_login_matches(s, 1000, k, s->key_len));
    k[31] ^= 1;
    k[0] ^= 0x80;
    CHECK(!detach_login_matches(s, 1000, k, s->key_len));
    s->key_len = 0;                                 // no key recorded: nothing matches
    CHECK(!detach_login_matches(s, 1000, k, 0));
    CHECK(!detach_login_matches(s, 1000, k, 32));
    drop(s);
    finish();
}

TEST(root_matches_only_root) {
    setup();
    ssh_shell_t *s = new_shell_as("root", &fk[0], 1, 0);
    CHECK(detach_login_matches(s, 0, s->key, s->key_len));
    CHECK(!detach_login_matches(s, 1000, s->key, s->key_len));
    drop(s);
    finish();
}

TEST(free_all_frees_everything) {
    setup();
    ssh_shell_t *a = new_shell("alice", &fk[0], 1);
    ssh_shell_t *b = new_shell("bob", &fk[1], 2);
    job_t j = {.run = true};
    shell_run_job(&a->sh, job_step, &j);
    shell_ask(&b->sh, "B? ", false, on_answer, NULL);
    const char *why = NULL;
    CHECK(detach_shell(a, 0, &why));
    CHECK(detach_shell(b, 0, &why));
    detach_free_all("sshd stopped");
    CHECK_EQ(n_freed, 2);
    CHECK(was_freed("alice", "sshd stopped"));
    CHECK(was_freed("bob", "sshd stopped"));
    CHECK_EQ(j.cancels, 1);
    CHECK_EQ(detach_count(), 0);
    CHECK_EQ(heap_tag_used(HEAP_SHELL), 0);
    detach_free_all("again");                       // nothing left
    CHECK_EQ(n_freed, 2);
    finish();
}

// --- shell_core.c helpers --------------------------------------------------------------------

TEST(rebind_keeps_the_session) {
    setup();
    static shell_t sh;
    memset(&fk[0], 0, sizeof(fk[0]));
    memset(&fk[1], 0, sizeof(fk[1]));
    shell_init(&sh, &io, &fk[0]);
    CHECK(!strcmp(shell_last_command(&sh), ""));    // empty history
    strcpy(sh.cwd, "/data");
    type(&fk[0], "echo one\recho two\recho two\rpar");
    shell_poll(&sh);
    CHECK(!strcmp(shell_last_command(&sh), "echo two"));
    shell_ask(&sh, "Q? ", false, on_answer, NULL);
    job_t j = {.run = true};
    shell_run_job(&sh, job_step, &j);
    type(&fk[0], "zz\r");
    shell_poll(&sh);
    CHECK_EQ(sh.ahead.len, 3);
    keys_feed(&sh.in.keys, 0x1b);                      // mid-sequence, after a CR
    sh.in.last_was_cr = true;
    sh.in.tab_pressed = true;
    size_t hist = sh.hist.len;

    shell_rebind(&sh, &detach_io, &fk[1]);
    CHECK(sh.io == &detach_io);
    CHECK(sh.ctx == &fk[1]);
    CHECK(sh.job.fn == job_step && sh.job.arg == &j);
    CHECK(sh.ask.fn == on_answer);
    CHECK(!strcmp(sh.ask.prompt, "Q? "));
    CHECK_EQ(sh.ahead.len, 3);
    CHECK(!memcmp(sh.ahead.buf, "zz\r", 3));
    CHECK_EQ(sh.le.len, 3);
    CHECK(!memcmp(sh.le.text, "par", 3));
    CHECK_EQ(sh.hist.len, hist);
    CHECK(!strcmp(shell_last_command(&sh), "echo two"));
    CHECK(!strcmp(sh.cwd, "/data"));
    CHECK(!sh.in.last_was_cr);
    CHECK(!sh.in.tab_pressed);
    CHECK_EQ(keys_feed(&sh.in.keys, 'A'), 'A');        // decoder reset: a plain key again
    CHECK(shell_worth_keeping(&sh));
    shell_end(&sh);
    CHECK_EQ(j.cancels, 1);
    CHECK(!strcmp(shell_last_command(&sh), ""));    // wiped at the end
    CHECK(!shell_job_running(&sh));
    CHECK(sh.ask.fn == NULL);
    finish();
}

// --- background jobs (docs/design/jobs.md) ----------------------------------------------------

// A finished background job's notice isn't put into a detached shell's ring (it could be pushed
// out before anyone reads it): it waits, and shows after attach.
TEST(background_notices_wait_for_attach) {
    setup();
    ssh_shell_t *s = new_shell("alice", &fk[0], 1);
    type(&fk[0], "count 3 &\r");
    shell_poll(&s->sh);
    CHECK(strstr(fk[0].out, "[1] count 3") != NULL);
    const char *why = NULL;
    CHECK(detach_shell(s, 1000, &why));
    for (int i = 0; i < 8; i++)
        detach_poll(2000 + (uint64_t)i, NULL, NULL);
    CHECK_EQ(bg_at(&s->sh, 0)->state, SHELL_BG_DONE);
    CHECK(strstr(ring_text(s), "[1] done") == NULL);
    CHECK(detach_wanted(s));                        // the unshown notice keeps it
    clear(&fk[1]);
    detach_attach(s, &io, &fk[1], 0, 3000);
    for (int i = 0; i < 3; i++)
        shell_poll(&s->sh);
    CHECK(strstr(fk[1].out, "[1] done: count 3\r\ncount 3\r\ncount 2\r\ncount 1\r\n") != NULL);
    CHECK_EQ(bg_at(&s->sh, 0)->state, 0);
    drop(s);
    finish();
}

// A job paused at its held-output limit isn't "busy": a detached shell holding only that is idle,
// and its expiry ends the job.
TEST(a_paused_background_job_lets_a_detached_shell_expire) {
    setup();
    count_cancels = 0;
    ssh_shell_t *s = new_shell("alice", &fk[0], 1);
    type(&fk[0], "count 5000 &\r");
    shell_poll(&s->sh);
    for (int i = 0; i < 20; i++)
        shell_poll(&s->sh);
    CHECK_EQ(bg_at(&s->sh, 0)->held.len, (size_t)SHELL_JOB_RING);
    CHECK(!shell_busy(&s->sh));
    CHECK(shell_worth_keeping(&s->sh));
    const char *why = NULL;
    CHECK(detach_shell(s, 1000, &why));
    detach_poll(2000, NULL, NULL);
    CHECK_EQ(detach_count(), 1);
    detach_poll(2000 + SSH_DETACH_KEEP_US + 1, NULL, NULL);
    CHECK_EQ(detach_count(), 0);
    CHECK(was_freed("alice", "idle for 30 minutes"));
    CHECK_EQ(count_cancels, 1);
    finish();
}

// `attach` replays the detach ring (the foreground's output), then at the prompt each background
// job in number order: [1]'s done notice with its output, [2] still running with what it held;
// [3], stopped, keeps its output for `fg` and isn't told again (jobs.md §3.4, #719).
TEST(attach_replays_the_ring_then_the_jobs_in_order) {
    setup();
    ssh_shell_t *s = new_shell("alice", &fk[0], 1);
    type(&fk[0], "count 12 &\r");                   // [1]: done while detached
    shell_poll(&s->sh);
    type(&fk[0], "count 400 &\r");                 // [2]: still running at attach
    shell_poll(&s->sh);
    type(&fk[0], "count 300\r");
    shell_poll(&s->sh);
    shell_poll(&s->sh);
    type(&fk[0], "\x1a");                          // [3]: stopped
    shell_poll(&s->sh);
    shell_poll(&s->sh);
    CHECK_EQ(bg_at(&s->sh, 2)->state, SHELL_BG_STOPPED);
    type(&fk[0], "count 4\r");                     // the foreground, printing while detached
    shell_poll(&s->sh);
    const char *why = NULL;
    CHECK(detach_shell(s, 1000, &why));
    for (int i = 0; i < 40; i++)
        detach_poll(2000 + (uint64_t)i, NULL, NULL);
    CHECK_EQ(bg_at(&s->sh, 0)->state, SHELL_BG_DONE);
    CHECK_EQ(bg_at(&s->sh, 1)->state, SHELL_BG_RUNNING);
    CHECK(bg_at(&s->sh, 1)->held.len > 0);
    CHECK(strstr(ring_text(s), "count 1") != NULL);    // the foreground's, in the detach ring
    CHECK(strstr(ring_text(s), "[1]") == NULL);
    clear(&fk[1]);
    detach_attach(s, &io, &fk[1], 0, 3000);
    for (int i = 0; i < 10; i++)
        shell_poll(&s->sh);
    const char *out = fk[1].out;
    const char *fgout = strstr(out, "count 1\r\n");
    const char *done = strstr(out, "[1] done: count 12\r\ncount 12\r\ncount 11\r\n");
    const char *run = strstr(out, "[2] running: count 400\r\ncount 400\r\n");
    CHECK(fgout && done && run);
    CHECK(fgout < done && done < run);
    CHECK(strstr(out, "[3]") == NULL);              // told at ^Z; its output waits for `fg`
    CHECK(!run || strstr(run + 1, "[2] running") == NULL);  // once
    CHECK(!bg_at(&s->sh, 1)->replay);
    CHECK_EQ(bg_at(&s->sh, 0)->state, 0);
    drop(s);
    finish();
}

// A job that ends between `attach` and the prompt (a foreground job still running) is shown once,
// by its done notice, not also as running.
TEST(a_job_ending_before_the_prompt_is_shown_once) {
    setup();
    ssh_shell_t *s = new_shell("alice", &fk[0], 1);
    type(&fk[0], "count 30 &\r");
    shell_poll(&s->sh);
    type(&fk[0], "count 200\r");                   // the foreground: the prompt waits for it
    shell_poll(&s->sh);
    const char *why = NULL;
    CHECK(detach_shell(s, 1000, &why));
    for (int i = 0; i < 4; i++)
        detach_poll(2000 + (uint64_t)i, NULL, NULL);
    CHECK_EQ(bg_at(&s->sh, 0)->state, SHELL_BG_RUNNING);
    clear(&fk[1]);
    detach_attach(s, &io, &fk[1], 0, 3000);
    CHECK(bg_at(&s->sh, 0)->replay);
    for (int i = 0; i < 400 && bg_at(&s->sh, 0)->state != 0; i++)
        shell_poll(&s->sh);
    CHECK_EQ(bg_at(&s->sh, 0)->state, 0);
    const char *done = strstr(fk[1].out, "[1] done: count 30\r\ncount 30\r\n");
    CHECK(done != NULL);
    CHECK(strstr(fk[1].out, "[1] running") == NULL);
    CHECK(!done || strstr(done + 1, "[1] done") == NULL);
    drop(s);
    finish();
}

#ifdef SOS_DETACH_PSRAM
// --- over a PSRAM pool (test_ssh_detach_psram; psram.md §7 phase 3, #1164) ---------------------
//
// Every case above runs again over a pool, so a ring lands there. Then: that it does and is given
// back on attach, and that a full pool sends it to SRAM, counted as a fallback.

static void fresh_pool(void) {
    psheap_reset_for_test();
    CHECK(psheap_init(region, POOL));
}

TEST(the_ring_lands_in_the_pool) {
    setup();
    ssh_shell_t *s = new_shell("alice", &fk[0], 1);
    shell_ask(&s->sh, "Name? ", false, on_answer, NULL);
    size_t fb = heap_bulk_fallbacks(), sram = heap_tag_used_in(HEAP_SHELL, HEAP_POOL_SRAM);
    const char *why = NULL;
    CHECK(detach_shell(s, 100, &why));
    CHECK(psheap_owns(s->ring));
    CHECK(heap_tag_used_in(HEAP_SHELL, HEAP_POOL_PSRAM) >= SSH_DETACH_RING);
    CHECK_EQ(heap_tag_used_in(HEAP_SHELL, HEAP_POOL_SRAM), sram);
    CHECK_EQ(heap_bulk_fallbacks(), fb);
    shell_printf(&s->sh, "hello\n");
    CHECK(!strcmp(ring_text(s), "hello\r\n"));
    detach_attach(s, &io, &fk[1], 0, 200);
    CHECK(strstr(fk[1].out, "hello\r\n") != NULL);
    CHECK(s->ring == NULL);
    CHECK_EQ(heap_tag_used_in(HEAP_SHELL, HEAP_POOL_PSRAM), 0);
    drop(s);
    finish();
}

TEST(a_full_pool_sends_the_ring_to_sram) {
    setup();
    fill_pool();
    ssh_shell_t *s = new_shell("alice", &fk[0], 1);
    shell_ask(&s->sh, "Name? ", false, on_answer, NULL);
    size_t fb = heap_bulk_fallbacks(), sram = heap_tag_used_in(HEAP_SHELL, HEAP_POOL_SRAM);
    const char *why = NULL;
    CHECK(detach_shell(s, 100, &why));
    CHECK(heap_pool_of(s->ring) == HEAP_POOL_SRAM);
    CHECK(heap_tag_used_in(HEAP_SHELL, HEAP_POOL_SRAM) >= sram + SSH_DETACH_RING);
    CHECK_EQ(heap_tag_used_in(HEAP_SHELL, HEAP_POOL_PSRAM), 0);
    CHECK_EQ(heap_bulk_fallbacks(), fb + 1);
    shell_printf(&s->sh, "hello\n");
    CHECK(!strcmp(ring_text(s), "hello\r\n"));
    finish();
}

#define OVER_THE_POOL fresh_pool();
#define POOL_CASES                                                                          \
    RUN(the_ring_lands_in_the_pool);                                                        \
    RUN(a_full_pool_sends_the_ring_to_sram);
#else
#define OVER_THE_POOL
#define POOL_CASES
#endif

TEST_MAIN(
    OVER_THE_POOL
    RUN(wanted_only_with_something_to_keep);
    RUN(detach_keeps_question_and_history);
    RUN(no_free_function_no_detach);
    RUN(a_detached_root_line_ends_with_its_keys_right);
    RUN(detached_job_keeps_running);
    RUN(ring_keeps_the_newest_bytes);
    RUN(attach_replays_and_redraws);
    RUN(attach_full_screen_gets_key_attached);
    RUN(attach_drop_on_line_boundary_skips_nothing);
    RUN(attach_without_drops_shows_all);
    RUN(attach_ring_without_newline_after_drop);
    RUN(write_space_budget_per_pass);
    RUN(budget_used_hurries_the_next_pass);
    RUN(idle_shell_freed_after_keep_time);
    RUN(busy_shell_kept_and_idle_clock_restarts);
    RUN(a_key_no_longer_listed_for_its_user_frees);
    RUN(a_user_taken_off_a_shared_key_frees_only_its_shells);
    RUN(typed_ahead_logout_frees);
    RUN(ctrl_d_and_direct_logout_free);
    RUN(pool_full_of_busy_shells_refuses);
    RUN(pool_full_oldest_idle_makes_room);
    RUN(a_login_matches_with_the_same_user_and_the_same_key);
    RUN(root_matches_only_root);
    RUN(free_all_frees_everything);
    RUN(rebind_keeps_the_session);
    RUN(background_notices_wait_for_attach);
    RUN(a_paused_background_job_lets_a_detached_shell_expire);
    RUN(attach_replays_the_ring_then_the_jobs_in_order);
    RUN(a_job_ending_before_the_prompt_is_shown_once);
    RUN(a_detach_short_of_the_reserve_still_gets_its_ring);
    POOL_CASES
)
