// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Key mode: a boot in which the console is the only way in, for the commands that write the
// board's boot keys (docs/security/keys-on-the-board.md §4; core/keyops_board.h has them).
//
// A command at the console leaves a request and restarts. The next boot takes the request, once,
// and if it knows it runs this instead of everything else: no Wi-Fi, SSH, card, cron, scripts or
// core 1, and no shell, so none of the shell's commands exist here. It asks for the console's
// password if one is set, takes what the operation needs, shows what it does, asks for its confirmation and then for the
// BOOTSEL button, runs it, and restarts.
//
// - The request isn't a permission: one planted by something else gets a prompt, and with
//   nothing typed for KEYMODE_IDLE_MS the board starts normally again.
// - A wrong password counts as at the login (core/failcount.h), with the same delay, before the
//   next question. After KEYMODE_TRIES of them it ends.
// - The button must be seen up, then held for KEYMODE_HOLD_MS: one that is stuck or was held
//   from the start isn't an answer. It counts only while the terminal is there. Before the
//   restart it must be up again, however key mode ends: held then, it would start the USB
//   bootloader. That is waited for KEYMODE_LET_GO_MS at most, or a button that always reads as
//   held would keep the board here.
// - What was typed before the password, or before the confirmation, was asked for is thrown away, never
//   its answer. The lines an operation takes may be pasted together.
// - A terminal that comes back after being away starts again at the password: it may be someone
//   else's. While the operation runs nothing is read.
// - Ctrl-C ends it, nothing written.
//
// No hardware here, so it is unit tested on the host; core/keymode_board.c has the board's side.

#ifndef SOS_KEYMODE_H
#define SOS_KEYMODE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define KEYMODE_IDLE_MS 300000u         // nothing typed for this long: over
#define KEYMODE_HOLD_MS 1000u
#define KEYMODE_LET_GO_MS 60000u
#define KEYMODE_TRIES   5u
#define KEYMODE_LINE    160u            // the longest line
#define KEYMODE_TEXT    1400u           // what an operation says it does, at most
#define KEYMODE_INPUTS  256u            // what it keeps of the lines it took
#define KEYMODE_PASSWORD 64u            // the longest password (shell/login.h)

// --- the request -----------------------------------------------------------------------------------

typedef enum {
    KEYMODE_NONE = 0,
    KEYMODE_TRY = 1,                    // test builds: every step, and an operation that does nothing
    KEYMODE_ADD = 2,
    KEYMODE_REVOKE = 3,                 // arg: the slot
    KEYMODE_SECURE = 4,
} keymode_what_t;

typedef struct {
    keymode_what_t what;
    unsigned arg;                       // 0 to 3; 0 where it means nothing
} keymode_req_t;

// One register's worth, with a check so that what a register held by chance isn't a request.
uint32_t keymode_pack(keymode_req_t req);
// KEYMODE_NONE for anything that isn't a request keymode_pack() makes of the ones above.
keymode_req_t keymode_unpack(uint32_t word);

// How it ended, in the same register for the next start's log: key mode's own log is gone by then.
// `end` is a keymode_end_t (KEYMODE_RUNNING: it was cut short), `wrong` the wrong passwords.
uint32_t keymode_pack_result(int end, unsigned wrong);
// The line to log, or NULL if the word isn't a result. `serious`: more than a note.
const char *keymode_result_text(uint32_t word, unsigned *wrong, bool *serious);

// --- the operation and the board ---------------------------------------------------------------------

// Key mode's own memory, from the heap: a normal start doesn't hold it (keymode_board.c).
typedef struct {
    char line[KEYMODE_LINE + 1];
    char text[KEYMODE_TEXT];
    _Alignas(8) uint8_t inputs[KEYMODE_INPUTS];
} keymode_work_t;

typedef struct {
    const char *title;                  // "bootkey revoke 0"
    // Lines it needs first, `inputs` of them: `take` says what is wrong with one, and it is asked for
    // again, NULL, or keymode_enough: right, and no more are needed.
    const char *intro;
    const char *const *prompts;
    unsigned inputs;
    const char *(*take)(unsigned i, const char *line, uint8_t inputs[KEYMODE_INPUTS]);
    // Then, or first: why it can't be done, or NULL with text and answer filled in. May be NULL.
    const char *(*prepare)(char text[KEYMODE_TEXT], const uint8_t inputs[KEYMODE_INPUTS]);
    const char *text;                   // what it does, whole lines; NULL: what prepare() wrote
    const char *question;               // "Type 'yes' to go on: "
    const char *answer;                 // what must be typed, exactly
    // Does it, and says how it went. What it prints goes through `write`.
    bool (*run)(void (*write)(const char *text));
} keymode_op_t;

enum { KEYMODE_CHECK_MORE, KEYMODE_CHECK_RIGHT, KEYMODE_CHECK_WRONG };

typedef struct {
    uint64_t (*now_ms)(void);
    int (*read)(void);                  // the next key typed, or -1
    void (*write)(const char *text);
    bool (*connected)(void);            // is a terminal there?
    bool (*button)(void);               // is BOOTSEL held now?
    bool (*has_password)(void);
    bool (*check_begin)(const char *password);
    int (*check_step)(void);            // KEYMODE_CHECK_*
    void (*check_abort)(void);
    // Wrong passwords, kept across restarts: how many since a right one, one more is about to be
    // checked, and the answer was right.
    unsigned (*failures)(void);
    void (*count_attempt)(void);
    void (*clear_count)(void);
} keymode_io_t;

// --- running it --------------------------------------------------------------------------------------

typedef enum {
    KEYMODE_RUNNING,
    KEYMODE_DID,                        // the operation ran and worked
    KEYMODE_FAILED,                     // it ran and didn't
    KEYMODE_STOPPED,                    // it never ran: Ctrl-C, no answer, a wrong one
} keymode_end_t;

extern const char keymode_enough[];

// `work` is all zeros, and stays until the end.
void keymode_start(const keymode_op_t *op, const keymode_io_t *io, keymode_work_t *work);

// A bounded piece of work. Anything but KEYMODE_RUNNING: it is over and the board may restart.
keymode_end_t keymode_step(void);

// Wrong passwords so far, in this boot.
unsigned keymode_wrong(void);

#endif
