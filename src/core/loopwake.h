// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The main loop's sleep (docs/design/wake-on-event.md §3.2). A pass ends in loop_sleep(), which
// waits until the next pass is due, at most LOOP_SLEEP_MAX_US, and returns at once when work has
// arrived: a wake (loop_wake(), from any context on either core) or work found ready during the
// pass (loop_due_now(), shell_job_ready()). Pure C but for the barriers and the event signal; the
// clock and the wait are the caller's (main.c gives the SDK's), so the logic is host tested
// (tests/test_loopwake.c).
//
// The wake sources: core 1 (WAKE_CORE1: a Lua request, its output, a prompt line or a script
// ending, lua_core1.c); console input and the USB link (WAKE_CONSOLE, main.c); SSH input and
// room (WAKE_SSH_IN and WAKE_SSH_ROOM for a logged-in shell, WAKE_SSH_SFTP, WAKE_SSH_PRE before
// the login, pico-sshd/server.c); the network (WAKE_NET: TLS, NTS, SNTP, DNS, ping, the Wi-Fi
// scan and link); the loop's own work (WAKE_LOOP: a ring drained, held output shown or freed, a
// chat post, a log message).
//
// Batch job steps end early when someone types (§3.5): loop_step_more() is their loop condition.
#ifndef SOS_LOOPWAKE_H
#define SOS_LOOPWAKE_H
#include <stdbool.h>
#include <stdint.h>

// The longest sleep: 100 ms (decision 3; 1 s after a week of board use). Every poll with a time
// says so with loop_due(), so nothing timed waits for the cap (wake-on-event.md §7, phase 3).
#define LOOP_SLEEP_MAX_US 100000u

// Wake classes (§3.3, decision 2): one bit each.
#define WAKE_CORE1 (1u << 0)            // core 1 handed core 0 something (lua_core1.c)
#define WAKE_CONSOLE (1u << 1)          // console input, USB or UART (main.c)
// SSH from a connection not logged in yet: accepted, data in, lost. Passes it wakes are at least
// LOOP_GAP_US apart, so a peer that hasn't logged in can't keep core 0 busy (decision 5).
#define WAKE_SSH_PRE (1u << 2)
// SSH for a logged-in SFTP session: not typing (decision 8), so it ends no batch step.
#define WAKE_SSH_SFTP (1u << 3)
// SSH for logged-in shell session `slot`: data in, connection lost (pico-sshd/server.c).
#define WAKE_SSH_SLOTS 8                // slots with a bit of their own (SOS_SSH_MAX_SESSIONS: at most 6)
#define WAKE_SSH_IN(slot) (1u << (4 + (slot)))
#define WAKE_SSH_IN_ALL (((1u << WAKE_SSH_SLOTS) - 1) << 4)
// SSH output room freed for logged-in shell session `slot` (pico-sshd/server.c's sent callback,
// and its poll for a send nothing else restarts). Input and room are separate classes: during a
// transfer room comes with every ACK, and nothing that waits for input is woken by it (§3.3).
#define WAKE_SSH_ROOM(slot) (1u << (4 + WAKE_SSH_SLOTS + (slot)))
#define WAKE_SSH_ROOM_ALL (((1u << WAKE_SSH_SLOTS) - 1) << (4 + WAKE_SSH_SLOTS))
// The network: a TLS connection opened, data in or lost; an NTS, DNS or ping answer; a Wi-Fi
// scan result; the Wi-Fi link lost or back.
#define WAKE_NET (1u << (4 + 2 * WAKE_SSH_SLOTS))
// The loop's own work made room or data appear: a background or detached shell's ring drained,
// background output shown, a chat post, a job ended.
#define WAKE_LOOP (1u << (5 + 2 * WAKE_SSH_SLOTS))
// The web server: a connection opened, data in, acknowledged or lost. Strangers cause them, so they
// keep the gap as WAKE_SSH_PRE does.
#define WAKE_HTTPD (1u << (6 + 2 * WAKE_SSH_SLOTS))
#define WAKE_STRANGERS (WAKE_SSH_PRE | WAKE_HTTPD)
// The console's USB buffer has room again (shell/console_board.c). Not WAKE_CONSOLE, which is typing.
#define WAKE_CONSOLE_ROOM (1u << (7 + 2 * WAKE_SSH_SLOTS))
// A program asks for something of a file, and nothing but native_poll() serves it. Apart from WAKE_CORE1, so that
// native_poll() can tell it from everything else the loop is wanted for (loop_wanted()).
#define WAKE_FILE_CALL (1u << (8 + 2 * WAKE_SSH_SLOTS))
#define WAKE_CLASSES (9 + 2 * WAKE_SSH_SLOTS)   // bits in use (the counters' wakes by class)

// Somebody outside: who types, and every connection.
#define WAKE_OUTSIDE (((1u << WAKE_CLASSES) - 1) & ~(WAKE_CORE1 | WAKE_LOOP | WAKE_FILE_CALL))

#define LOOP_GAP_US 1000u               // decision 5's gap

// Any context, either core: work of these classes has arrived for the loop. Sets the bits with
// an atomic OR, then __dsb(), then __sev(), so a sleep that has checked the bits and is about to
// wait returns at once. The bits live in main SRAM: exclusives work across both cores only there
// (RP2350 datasheet §2.1.6.2; outside it, an exclusive loop runs forever).
void loop_wake(uint32_t classes);

// During a pass: the next pass should start no later than `at_us`.
void loop_due(uint64_t at_us);
// During a pass: the next pass should start at once (work is ready). shell_job_ready() calls
// it.
void loop_due_now(void);
// When the next pass is due, as asked in this pass: 0 for at once, UINT64_MAX for no time asked.
uint64_t loop_due_at(void);

// The main loop's side. loop_pass_begin(), at the top of a pass, takes the wake bits (for this
// pass's polls; acquire order, so what the waker wrote before its wake is seen) and clears the
// due time. loop_sleep(), at the end, waits: `clock` reads the time, `wait` waits for an event or
// until the time given (it may return early; the SDK's best_effort_wfe_or_timeout()).
uint32_t loop_pass_begin(void);
void loop_sleep(uint64_t (*clock)(void), void (*wait)(uint64_t until_us));

// For a poll that would go on with its own work in this pass: is anything else waiting for the loop? True when a wake of
// another class than `own` began this pass or came since, or when a time asked for in this pass is over, or one that the polls
// after this one asked for in the last pass (work that was ready counts as that): they haven't had their turn yet.
bool loop_wanted(uint32_t own, uint64_t now_us);
// Did a wake of `classes` begin this pass, or come since?
bool loop_woken_by(uint32_t classes);
// That poll is done: who asks for a time from here on in this pass comes after it. Without this call everybody does.
void loop_rest_follows(void);
// Takes the bits of `classes` before their pass. Whoever calls it looks for their work after it, and wakes the loop again if
// it leaves some.
void loop_take(uint32_t classes);

// Waits for jobs (§3.4): a job that waits for wakes of some classes keeps the pass it began to
// wait in, loop_pass_now() (the count of loop_pass_begin() calls). loop_woken_since() is true once
// a later pass has taken the bit of one of `classes`. A wake that comes during the step that set
// the wait is taken by the next pass, so it counts; one taken by the pass the step ran in came
// before the step, which saw its work. Kept per class, not per job, so a job its shell doesn't
// poll in some pass still sees that pass's wakes.
uint32_t loop_pass_now(void);
bool loop_woken_since(uint32_t classes, uint32_t since);

// A batch job step's loop condition (§3.5): true while the step should do another round. `t0_us`
// is when the step began and `now_us` the time now, both on the caller's clock; `rounds` the
// rounds done in this step. With 0 rounds it is true, so a step always does at least one. Past
// that, false once `budget_us` has run out, or when typing waits:
//  - a WAKE_CONSOLE or WAKE_SSH_IN came during this step, the stepping session's own excepted
//    (its client's window adjusts for the job's output would end every step);
//  - or a check set with loop_typing_check() says so: input that no shell has read yet and its
//    shell can read now (sshd: a shell session's; main.c: the console's). Unlike the wakes, this
//    holds for a keystroke that came before the step, until its shell reads it.
// A job that ends its step here returns true (more to do), as when its budget runs out.
bool loop_step_more(uint64_t t0_us, uint64_t now_us, uint64_t budget_us, unsigned rounds);
// The stepping session's own wake bit (WAKE_SSH_IN(slot)), around its shell's poll; 0 after, and
// for every other caller.
void loop_step_own(uint32_t own);
// The state checks for loop_step_more(), one for each source: `own` as loop_step_own() set it.
// NULL for none.
#define LOOP_TYPING_SSH 0
#define LOOP_TYPING_CONSOLE 1
#define LOOP_TYPING_CHECKS 2
void loop_typing_check(unsigned which, bool (*typing)(uint32_t own));

// What started each pass, and the wait's work (`load polls`, test builds). Since the last reset.
typedef struct {
    uint32_t passes;                    // loop_sleep() calls
    uint32_t by_due_now;                // no sleep: work was ready (loop_due_now())
    uint32_t by_wake;                   // a wake ended the sleep, or came before it
    uint32_t by_due;                    // a due time ended it
    uint32_t by_cap;                    // LOOP_SLEEP_MAX_US ended it
    uint32_t waits;                     // wait() calls (more than sleeps: early returns)
    uint32_t wakes[WAKE_CLASSES];       // passes that took each class's bit
    uint32_t gap_holds;                 // waits held to decision 5's gap
    uint32_t gave_way;                  // steps loop_step_more() ended for typing
    uint32_t awake_run;                 // passes in a row without a sleep, now
    uint32_t awake_run_max;             // ... the longest run
} loopwake_stats_t;

const loopwake_stats_t *loop_stats(void);
void loop_stats_reset(void);

#endif
