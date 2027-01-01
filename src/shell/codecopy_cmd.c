// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "shell/codecopy_cmd.h"

#include <stdio.h>

#include "core/heap.h"
#include "core/heaptag.h"
#include "core/settings.h"
#include "native/codecopy.h"
#include "shell/progmem_text.h"
#include "shell/progline.h"

#define LOOK_US 100000u                 // how often to see how far it is

typedef struct {
    unsigned i, n;                      // the next one of the list; those shown, or there before it is emptied
    uint32_t bytes;                     // of these
    progline_t progress;
} job_t;

static bool over(job_t *j) {
    heap_release(HEAP_NATIVE, j);
    return false;
}

// Asks for each line anew: other things happen between two of them.
static bool list_step(shell_t *sh, void *arg, bool cancel) {
    job_t *j = arg;
    const codearea_t *a = codecopy_area();
    char line[PROGMEM_LINE], name[CODEAREA_NAME + 1];
    if (cancel || !a)
        return over(j);
    if (!shell_job_room(sh, 2 * PROGMEM_LINE))
        return true;
    const codearea_copy_t *c = j->n < CODEAREA_COPIES ? codearea_list(a, j->i++) : NULL;
    if (!c) {
        if (j->n) {
            progmem_copies_sum(j->n, j->bytes, line);
            shell_printf(sh, "%s\n", line);
        }
        if (codecopy_off())
            shell_printf(sh, "flash: off%s: nothing is copied, and no program starts from a copy\n",
                         settings_unread(SETREC_SYSTEM) ? ", as the setting can't be read (dmesg says why)" : "");
        return over(j);
    }
    if (!j->n++)
        shell_printf(sh, "\n" PROGMEM_COPIES "\n");
    codearea_name(a, c, name);
    progmem_copy(c, name, line);
    shell_printf(sh, "%s\n", line);
    j->bytes += c->units * CODEAREA_UNIT;
    shell_job_ready(sh);
    return true;
}

static void refused(shell_t *sh, const char *why) {
    shell_eprintf(sh, "progmem: %s\n", why);
    shell_job_failed(sh);
}

static void run(shell_t *sh, shell_job_fn step, unsigned n, uint32_t bytes) {
    job_t *j = heap_zalloc(HEAP_NATIVE, sizeof *j);
    if (!j) {
        refused(sh, "out of memory");
        return;
    }
    j->n = n;
    j->bytes = bytes;
    progline_start(&j->progress, sh, step != list_step);
    shell_run_job(sh, step, j);
}

void codecopy_cmd_list(shell_t *sh) {
    if (codecopy_look())
        run(sh, list_step, 0, 0);
    else
        refused(sh, "out of memory");
}

// How many copies there are, and the flash they take; of them, those that wait for their programs' ends.
static unsigned count(const codearea_t *a, uint32_t *bytes, unsigned *waiting) {
    const codearea_copy_t *c;
    unsigned n = 0;
    *bytes = *waiting = 0;
    if (!a)
        return 0;
    for (; (c = codearea_list(a, n)); n++) {
        *bytes += c->units * CODEAREA_UNIT;
        *waiting += c->state == CODEAREA_LEAVING;
    }
    return n;
}

// It is done by the main loop (codecopy_poll()): this only says so.
static bool empty_step(shell_t *sh, void *arg, bool cancel) {
    job_t *j = arg;
    const codearea_t *a = codecopy_area();
    if (!cancel && a && codearea_emptying(a)) {
        if (progline_due(&j->progress, sh)) {
            char text[32];
            snprintf(text, sizeof text, "erasing %u%%", codearea_emptied(a));
            progline_draw(&j->progress, sh, text, NULL);
        }
        shell_job_wait_until(sh, shell_now_us() + LOOK_US);
        return true;
    }
    progline_clear(&j->progress, sh);
    if (cancel) {
        shell_eprintf(sh, "progmem: the erasing goes on without this command\n");
        return over(j);
    }
    unsigned waiting;
    uint32_t bytes;
    const unsigned stay = count(a, &bytes, &waiting);
    if (a && codearea_left(a))
        refused(sh, "a part of the flash can't be erased: what was there may still be readable");
    else
        shell_printf(sh, "erased %u %s, %lu KB\n", j->n > stay ? j->n - stay : 0, j->n == stay + 1 ? "copy" : "copies",
                     (unsigned long)(j->bytes > bytes ? (j->bytes - bytes) / 1024 : 0));
    if (waiting)
        shell_printf(sh, "%u %s in use and will be erased when the programs end ('progmem'). If the board restarts before that, "
                         "run 'progmem empty' again.\n", waiting, waiting == 1 ? "copy is" : "copies are");
    return over(j);
}

void codecopy_cmd_empty(shell_t *sh) {
    if (!shell_require_root(sh))
        return;
    unsigned waiting;
    uint32_t bytes;
    const unsigned n = count(codecopy_look(), &bytes, &waiting);
    const char *no = codecopy_empty();
    if (no)
        refused(sh, no);
    else
        run(sh, empty_step, n, bytes);
}

void codecopy_cmd_switch(shell_t *sh, bool on) {
    if (!shell_require_root(sh))
        return;
    // As saved: flash isn't written for nothing.
    if (settings_unread(SETREC_SYSTEM) || on != !settings()->code_flash_off) {
        if (!shell_change_failed(sh, settings_set(code_flash_off, !on))) {
            codecopy_switched();
            shell_log_change(sh, "progmem: flash %s", on ? "on" : "off");
        } else if (on || !codecopy_off()) {
            return;                     // else it is off already, as the settings can't be read
        }
    }
    if (on) {
        shell_printf(sh, "flash: on: programs are copied to flash, and start from there\n");
        return;
    }
    shell_printf(sh, "flash: off: nothing is copied any more, and no program starts from a copy\n");
    unsigned waiting;
    uint32_t bytes;
    const codearea_t *a = codecopy_look();
    const unsigned n = count(a, &bytes, &waiting);
    if (!a)                             // the setting holds all the same
        shell_printf(sh, "what is in flash already stays there, where whoever has the board can read it: 'progmem empty' erases it\n");
    else if (n)
        shell_printf(sh, "%u %s still in flash, %lu KB, where whoever has the board can read %s: 'progmem empty' erases %s\n", n,
                     n == 1 ? "copy is" : "copies are", (unsigned long)(bytes / 1024), n == 1 ? "it" : "them", n == 1 ? "it" : "them");
    else                                // one that was given up has no header, and isn't in the list
        shell_printf(sh, "no copy is in flash, but parts of one may be, where whoever has the board can read them: 'progmem empty' erases those\n");
}
