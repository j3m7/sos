// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The command line that a native program runs. See progrun.h.

#include "native/progrun.h"

#include <stdio.h>
#include <string.h>

#include "pico/time.h"

#include "core/heaptag.h"
#include "files/openfiles_abi.h"
#include "shell/words.h"

_Static_assert(SOS_RUN_LINE > SHELL_LINE_MAX && sizeof(sos_run_t) == 272 && sizeof(sos_run_info_t) == 140, "a promise to programs");

// What root's programs run is in the log: nobody typed it. A line that is one of the last few isn't said again, and there is a limit,
// so that a program can't drive older entries out of the log. Of each part two words, as `sudo` does: what follows can be a password.
static void record(progrun_t *r, const shell_t *sh, const char *name) {
    for (unsigned i = 0; i < PROGRUN_LOGGED; i++)
        if (!strcmp(r->logged[i], r->line))
            return;
    bool all = true;
    char part[SHELL_LINE_MAX + 1];
    for (size_t at = 0; r->line[at];) {
        const size_t was = at;
        words_next_part(r->line, &at, part, sizeof part);
        const char *cmd = part + strspn(part, " ");
        size_t n = strcspn(cmd, " ");
        if (cmd[n])
            n += 1 + strcspn(cmd + n + 1, " ");
        unsigned left_out;
        if (*cmd && !log_spare_take(&r->spare, time_us_64(), &left_out)) {      // an entry for each part: each counts
            all = false;
            if (left_out)
                shell_log_change_as(sh, SHELL_UID_ROOT, "%.24s runs many lines: most are left out here from now on", name);
        } else if (*cmd) {
            if (left_out)
                shell_log_change_as(sh, SHELL_UID_ROOT, "%.24s: %u left out", name, left_out);
            shell_log_change_as(sh, SHELL_UID_ROOT, "%.24s runs: %.*s%s", name, (int)(n < 60 ? n : 60), cmd, cmd[n] || n > 60 ? " ..." : "");
        }
        if (at <= was)
            break;
    }
    if (all)                            // else it is still to be said
        snprintf(r->logged[r->next_logged++ % PROGRUN_LOGGED], sizeof r->logged[0], "%s", r->line);
}

static void over(progrun_t *r, unsigned state, const char *why) {
    r->sh = NULL;
    r->state = (uint16_t)state;
    if (why)
        snprintf(r->why, sizeof r->why, "%s", why);
}

// An end that came while the shell was in it. Afterwards *r may be gone.
static void late_end(progrun_t *r) {
    r->ending = false;
    progrun_end(r);
}

bool progrun_wants_through(const uint8_t *data, uint32_t len) {
    uint32_t flags = 0;
    if (len >= offsetof(sos_run_t, flags) + sizeof flags)
        memcpy(&flags, data + offsetof(sos_run_t, flags), sizeof flags);
    return flags & SOS_RUN_THROUGH;
}

// What became of a line that goes through.
static void through_is(progrun_t *r, shell_sub_result_t is) {
    switch (is) {
    case SHELL_SUB_RUNS:
        return;
    case SHELL_SUB_DONE:
    case SHELL_SUB_FAILED:
        r->flags = is == SHELL_SUB_FAILED ? SOS_RUN_FAILED : 0;
        over(r, SOS_RUN_OVER, NULL);
        return;
    case SHELL_SUB_WAITS:               // (never here)
    case SHELL_SUB_ASKED:
        over(r, SOS_RUN_REFUSED, "asks a question");
        return;
    case SHELL_SUB_SCREEN:
        over(r, SOS_RUN_REFUSED, "needs the screen");
        return;
    }
}

int32_t progrun_start(progrun_t *r, shell_t *sh, const char *name, const char *cwd, const uint8_t *data, uint32_t len) {
    sos_run_t q;
    if (r->open)
        return -SOS_EBUSY;
    if (len < sizeof q)
        return -SOS_EINVAL;
    memcpy(&q, data, sizeof q);
    const bool through = q.flags == SOS_RUN_THROUGH;
    if (q.bytes != len || (q.flags && !through) || q.keep > SOS_RUN_KEEP_MAX || !q.keep != through)
        return -SOS_EINVAL;
    for (uint32_t i = sizeof q; i < len; i++)
        if (data[i])
            return -SOS_EINVAL;
    const size_t n = strnlen(q.line, sizeof q.line);
    if (n > SHELL_LINE_MAX)
        return -SOS_EINVAL;
    for (size_t i = 0; i < n; i++)
        if ((unsigned char)q.line[i] < ' ' || q.line[i] == 0x7f)
            return -SOS_EINVAL;
    if (through && sh->program_through)
        return -SOS_EPERM;
    if (through && !n)
        return -SOS_EINVAL;
    memcpy(r->line, q.line, n + 1);
    if (shell_is_root(sh) && !words_list_check(r->line))     // (else it is refused)
        record(r, sh, name);
    r->open = true;
    r->through = through;
    r->keep = q.keep;
    r->flags = 0;
    r->len = r->at = 0;
    r->why[0] = '\0';
    char says[sizeof r->why];
    const char *why;
    r->stepping = true;
    if (through) {
        shell_sub_result_t is;
        r->sh = sh;
        r->state = SOS_RUN_GOES_ON;
        const bool began = shell_through_start(sh, &r->line_of, r->line, cwd, &is, &why);
        r->stepping = false;
        if (!began) {
            over(r, SOS_RUN_REFUSED, why);
            r->flags = SOS_RUN_UNBEGUN;
        } else {
            r->ran_through = true;
            through_is(r, is);
        }
        if (r->ending)
            late_end(r);
        return SOS_RUN_HANDLE;
    }
    why = shell_program_line_start(sh, r->line, sizeof r->line, q.keep, says, sizeof says);
    r->stepping = false;
    if (why) {
        over(r, why == shell_capture_no_memory ? SOS_RUN_NO_MEMORY : SOS_RUN_REFUSED, says[0] ? says : why);
    } else {
        r->sh = sh;
        r->state = SOS_RUN_GOES_ON;
    }
    if (r->ending)
        late_end(r);
    else if (!why)
        (void)progrun_step(r);          // over at once, unless the command is a job
    return SOS_RUN_HANDLE;
}

bool progrun_step(progrun_t *r) {
    if (!r->sh || r->stepping)
        return false;
    if (r->through) {
        r->stepping = true;
        const shell_sub_result_t is = shell_through_step(r->sh, &r->line_of, false);
        r->stepping = false;
        through_is(r, is);
        if (r->ending) {
            late_end(r);
            return true;
        }
        return !r->sh;
    }
    char *text;
    size_t len;
    bool failed;
    const char *why;
    r->stepping = true;
    const shell_capture_t is = shell_program_line_feed(r->sh, false, &text, &len, &failed, &why);
    r->stepping = false;
    if (is == SHELL_CAPTURE_DONE) {
        r->text = text;
        r->len = len;
        r->flags = (uint16_t)((failed ? SOS_RUN_FAILED : 0) | (len >= r->keep ? SOS_RUN_FULL : 0));
        over(r, SOS_RUN_OVER, NULL);
    } else if (is == SHELL_CAPTURE_GONE) {
        over(r, SOS_RUN_REFUSED, why ? why : "it stopped");
    }
    if (r->ending) {
        late_end(r);
        return true;
    }
    return !r->sh;
}

int32_t progrun_info(const progrun_t *r, uint32_t room, uint8_t *data, uint32_t *out) {
    *out = 0;
    if (!r || !r->open)
        return -SOS_EBADF;
    if (room < sizeof(sos_run_info_t))
        return -SOS_EINVAL;
    sos_run_info_t i = { .bytes = sizeof i, .state = r->state, .flags = r->flags, .len = (uint32_t)r->len };
    snprintf(i.why, sizeof i.why, "%s", r->why);
    memcpy(data, &i, sizeof i);
    *out = sizeof i;
    return (int32_t)sizeof i;
}

int32_t progrun_read(progrun_t *r, uint32_t room, uint8_t *data, uint32_t *out) {
    *out = 0;
    if (!r || !r->open)
        return -SOS_EBADF;
    if (r->sh)
        return -SOS_EAGAIN;
    size_t n = r->len - r->at;
    n = n < room ? n : room;
    n = n < SOS_IO_MAX ? n : SOS_IO_MAX;
    if (n)
        memcpy(data, r->text + r->at, n);
    r->at += n;
    *out = (uint32_t)n;
    return (int32_t)n;
}

void progrun_end(progrun_t *r) {
    if (!r)
        return;
    if (r->stepping) {
        r->ending = true;
        return;
    }
    if (r->sh && r->through) {
        shell_t *sh = r->sh;
        if (r->in_step) {
            r->stepping = true;
            (void)shell_through_step(sh, &r->line_of, true);
            r->stepping = r->ending = false;
        } else {
            shell_through_forget(&r->line_of);     // the shell has gone, and ended its job before (native_forget())
        }
        over(r, SOS_RUN_REFUSED, "it was ended");
    } else if (r->sh) {
        char *text;
        size_t len;
        bool failed;
        const char *why;
        shell_t *sh = r->sh;
        r->stepping = true;
        (void)shell_program_line_feed(sh, true, &text, &len, &failed, &why);
        r->stepping = r->ending = false;
        over(r, SOS_RUN_REFUSED, "it was ended");
    }
    heap_release(HEAP_EDIT, r->text);
    r->text = NULL;
    r->len = r->at = 0;
    if (r->gone)
        heap_release(HEAP_NATIVE, r);
}

void progrun_stopped(progrun_t *r) {
    if (!r->sh || !r->through || r->stepping)
        return;
    shell_t *sh = r->sh;
    r->stepping = true;
    (void)shell_through_step(sh, &r->line_of, true);
    r->stepping = false;
    over(r, SOS_RUN_STOPPED, "stopped");
    if (r->ending)
        late_end(r);
}

void progrun_free(progrun_t *r) {
    if (r)
        r->gone = true;                 // by progrun_end(), now or as the step that is under way returns
    progrun_end(r);
}
