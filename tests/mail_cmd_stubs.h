// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The world around src/mail/mail_cmd.c, mail_send.c and mail_read.c for tests/test_mail_cmd.c
// (#516): a shell whose output is kept and whose questions are answered from a script, a clock
// the test moves, a card in RAM (the file layer's, src/fs/fs_mem.c), and TLS connections that
// reach the fake IMAP and SMTP servers (mail_fake_server.c, smtp_fake_server.c) instead of the
// network.

#ifndef SOS_TESTS_MAIL_CMD_STUBS_H
#define SOS_TESTS_MAIL_CMD_STUBS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "mail_fake_server.h"
#include "shell/shell.h"
#include "smtp_fake_server.h"

#define STUB_IMAP_PORT 993
#define STUB_SMTP_PORT 465
#define STUB_STARTTLS_PORT 587     // the same SMTP server (any of the three speaks TLS from the start,
#define STUB_OTHER_PORT 2525       // and with tls_opts_t.clear_first in the clear first)
#define STUB_OUT_MAX 65536
#define STUB_STACK_JUNK "mallory@example.net"  // what the stack holds between steps

typedef struct {
    // The shell. out: everything printed (stdout and stderr together, in order); err: stderr only.
    shell_t sh;
    shell_t other;                  // a second root shell (stub_begin(true, ...)): the console, or
                                    // root over SSH as `root/2` with W.other_ssh
    char out[STUB_OUT_MAX];
    size_t out_len;
    char err[STUB_OUT_MAX];
    size_t err_len;
    const char *answers[10];         // the next questions' answers, in order (NULL: Ctrl-C)
    unsigned nanswers, answered;
    unsigned asked;                 // questions asked
    bool secret_asked;              // a question asked with `secret`
    bool console;                   // the shell is the serial console (io->console), as root; else SSH
    bool ssh_root;                  // not the console: root over SSH (else an ordinary user's)
    bool cron_runner;               // the shell is cron's runner, its entry's user's: cron_is_runner()
    uint16_t user;                  // the ordinary user's uid (0: alice, 1000); 1001 is bob
    bool other_ssh;                 // `other` is root over SSH, slot 2, not the console
    unsigned failed;                // shell_job_failed() calls
    // The servers behind TLS: imap at STUB_IMAP_PORT, smtp at STUB_SMTP_PORT.
    fake_imap_t imap;
    fake_smtp_t smtp;
    // Before TLS, with clear_first: the answers to EHLO and STARTTLS (NULL: silence, and the
    // connection times out), and every byte the client sent there.
    const char *clear_caps, *clear_go;
    bool clear_close;               // the server closes instead of answering EHLO
    char clear_sent[256];
    size_t clear_sent_len;
    unsigned imap_opens, smtp_opens;
    bool imap_fail_connect;         // the IMAP connection fails before TLS_READY
    bool smtp_fail_connect;
    unsigned reads_per_step;        // tls_read() calls that get data in one step (0: no limit);
                                    // the rest find nothing yet, as on a network
    size_t smtp_write_per_step;     // bytes each server takes from tls_write() in one step
    size_t imap_write_per_step;     // (0: no limit): a server that reads slowly
    unsigned ms_per_step;           // the clock's move per job step (0: 10 ms)
    char log[4096];                 // log_msg()'s lines since stub_reset(), '\n' after each
    size_t log_len;
    // Calls to things the tests only count.
    unsigned views;                 // edit_view_file()
    char viewed[256];
    unsigned readers;               // mail_reader_run() calls (the reader's own tests: test_mail_reader.c)
    char reader_account[32];        // the account it was given ("" for none)
    char reader_folder[32];         // ... and the folder ("" for none)
    unsigned bigjobs;               // bigjob slots held now
    void (*before_answer)(void);    // called before a question is answered (another shell
                                    // acting meanwhile, #527)
    // The card's generation (sdcard_generation()): mounted again after `swap_at_step` job steps
    // (0: never), as a card pulled and put back mid-command (#526).
    uint32_t gen;
    unsigned swap_at_step;
    unsigned steps;                 // job steps the last command took
    // heap_free()'s answer (stub_reset(): 256 KB); from job step `short_at_step` on (0: never)
    // just HEAP_RESERVE, so that heap_alloc_reserved() fails, as on a board short of memory.
    size_t heap_free;
    unsigned short_at_step;
    // From heap_free()'s call `short_from_call` on (1: the first; 0: never), the same: each
    // heap_alloc_reserved() asks once, so this fails one allocation after another in turn.
    unsigned short_from_call, free_calls;
    // The budget mode (0: off, heap_free() as above): heap_free() is `budget` less what every
    // heap tag holds in SRAM (a block in the PSRAM pool takes nothing from the board's heap)
    // and `tls_session` for each fake connection open (tls_up), as on a board whose sum was just
    // enough at an admission (#915). With `opening_after_open`, once the
    // command opens a connection (after its admission) one more is opening elsewhere:
    // heap_reserve() grows by 64 KB until stub_reset().
    size_t budget, tls_session;
    // heap_largest_free()'s answer (0: all of heap_free()), for a heap in pieces: what an
    // admission asks. The host's allocator doesn't follow it.
    size_t largest;
    unsigned tls_up;
    bool opening_after_open;
    // shell_write_space()'s answer (stub_reset(): 4096); 0 is a full ring or a slow client.
    int write_space;
    unsigned hurries;               // shell_job_ready() calls (#1079)
    // What the steps said they wait for (#1263), since stub_reset(): steps that waited for the
    // network, and the shortest and longest of those waits; steps that went on without saying
    // anything (one that wrote output may: the output's room paces it); and steps that found
    // bytes to move right after such a wait, with a server that isn't slowed down (what they
    // moved was there before the wait, which nothing would have ended early on the board).
    // stub_done() fails on either of the last two.
    bool smtp_write_blocked;        // the SMTP server takes nothing
    unsigned net_waits, silent_steps, missed_steps;
    uint64_t net_wait_min_us, net_wait_max_us;
    // The reader's capture (shell_capture_call(), run by stub_capture() below): what the work and
    // the jobs it handed over to printed (instead of out/err) and whether one failed (instead of
    // `failed`), how the capture ended, and the feeds it took.
    char cap_text[8192];
    size_t cap_len;
    bool cap_failed;
    const char *cap_why;            // the refusal of shell_capture_call(), or of a feed
    unsigned cap_feeds;
} stub_world_t;

extern stub_world_t W;

// The files holds (files/holds.h, #849), counted per card as files.c does. stub_most_holders:
// the most held at once during the last command; stub_hold_leaks: commands that ended with holds
// still counted (each said on stdout); stub_bad_releases: holds given back twice.
extern int stub_holders, stub_bad_releases, stub_most_holders;
extern unsigned stub_hold_leaks;

// A new world: a fresh card mounted, empty output, both servers reset, the clock at 1 s.
void stub_reset(void);
// Free what stub_reset() made (the card).
void stub_done(void);

// Run `mail <args...>` as typed (argv[0] is "mail"), then step its job and answer its questions
// until nothing is left to do or `max_steps` pass; the clock moves 10 ms per step. True if it
// finished.
bool stub_mail(unsigned max_steps, int argc, const char *const *argv);
#define MAIL(...) stub_mail(100000, (int)(sizeof((const char *[]){__VA_ARGS__}) / sizeof(char *)), \
                            (const char *[]){__VA_ARGS__})
#define MAIL_STEPS(n, ...) stub_mail(n, (int)(sizeof((const char *[]){__VA_ARGS__}) / sizeof(char *)), \
                                    (const char *[]){__VA_ARGS__})
// Start a command and step nothing: its first question, if it asks one, stays open. On the
// second shell (`other`: two root shells; the console, or root over SSH with W.other_ssh) or on `sh`
// (the console, root over SSH, or an ordinary user over SSH: W.console, W.ssh_root).
void stub_begin(bool other, int argc, const char *const *argv);
// Go on stepping a command stub_mail() left running (it returned false), as stub_mail() does.
bool stub_continue(unsigned max_steps);
// The same with Ctrl-C after `steps` steps of the job.
bool stub_mail_cancel(unsigned steps, int argc, const char *const *argv);

// Work of the reader's, run under the capture: `fn(sh, arg)` through shell_capture_call() with
// a block of `cap` bytes, then shell_capture_feed() once per pass (the clock moves 10 ms and the
// stack is written over each time) until it says DONE or GONE, or `max_steps` passes are
// used (MORE: go on with stub_capture_more(), or end it with stub_capture_cancel()). W.cap_text,
// cap_failed and cap_why are filled in. SHELL_CAPTURE_GONE with cap_why set and no text: refused.
shell_capture_t stub_capture(unsigned max_steps, shell_capture_fn fn, void *arg, size_t cap);
shell_capture_t stub_capture_more(unsigned max_steps);
// One feed with Ctrl-C: the capture ends, nothing kept.
shell_capture_t stub_capture_cancel(void);

// The questions' answers for the next command: answers[i] (NULL: Ctrl-C at that question).
void stub_answers(unsigned n, const char *const *answers);

// Whether the output (W.out) holds `text`.
bool stub_said(const char *text);

void stub_clock_add_ms(uint64_t ms);

#endif
