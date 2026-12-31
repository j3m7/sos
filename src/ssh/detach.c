// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Detached SSH shells: see detach.h and docs/design/ssh-detach.md.

#include "ssh/detach.h"

#include <stdio.h>
#include <string.h>

#include "core/heaptag.h"
#include "core/loopwake.h"

static ssh_shell_t *detached[SOS_SSH_MAX_DETACHED];
static ssh_shell_free_fn free_shell;

static void (*identity_fn)(const shell_t *sh, char *out, size_t len);

void detach_set_identity(void (*fn)(const shell_t *sh, char *out, size_t len)) {
    identity_fn = fn;
}

static void detached_identity(const shell_t *sh, char *out, size_t len) {
    if (identity_fn)
        identity_fn(sh, out, len);
}

void detach_set_free(ssh_shell_free_fn fn) {
    free_shell = fn;
}

bool detach_login_matches(const ssh_shell_t *s, uint16_t uid, const uint8_t *key, size_t len) {
    return s->key_len && s->uid == uid && len == s->key_len && !memcmp(s->key, key, len);
}

bool detach_wanted(const ssh_shell_t *s) {
    return !s->exec && shell_worth_keeping(&s->sh);     // full-screen programs too: they redraw on attach
}

ssh_shell_t *detach_get(unsigned n) {
    return n < SOS_SSH_MAX_DETACHED ? detached[n] : NULL;
}

unsigned detach_count(void) {
    unsigned n = 0;
    for (unsigned i = 0; i < SOS_SSH_MAX_DETACHED; i++)
        n += detached[i] != NULL;
    return n;
}

const char *detach_state(const ssh_shell_t *s) {
    if (shell_busy(&s->sh))
        return "running";
    return s->sh.ask.fn ? "question open" : "idle";
}

// --- the detached channel ----------------------------------------------------------------------

static int detached_read(void *ctx, char *buf, int len) {
    (void)ctx;
    (void)buf;
    (void)len;
    return 0;
}

// Keep the newest SSH_DETACH_RING bytes.
static void detached_write(void *ctx, const char *buf, int len) {
    ssh_shell_t *s = ctx;
    if (len <= 0)
        return;
    s->pass_output += (uint32_t)len;
    size_t n = (size_t)len;
    if (!s->ring) {
        s->ring_dropped += n;
        return;
    }
    if (n > SSH_DETACH_RING) {          // only the end of it fits
        s->dropped_last = buf[n - SSH_DETACH_RING - 1];
        s->ring_dropped += s->ring_len + (n - SSH_DETACH_RING);
        buf += n - SSH_DETACH_RING;
        n = SSH_DETACH_RING;
        s->ring_start = 0;
        s->ring_len = 0;
    }
    size_t over = s->ring_len + n > SSH_DETACH_RING ? s->ring_len + n - SSH_DETACH_RING : 0;
    if (over)
        s->dropped_last = s->ring[(s->ring_start + over - 1) % SSH_DETACH_RING];
    s->ring_start = (s->ring_start + over) % SSH_DETACH_RING;
    s->ring_len -= over;
    s->ring_dropped += over;
    size_t end = (s->ring_start + s->ring_len) % SSH_DETACH_RING;
    size_t first = n < SSH_DETACH_RING - end ? n : SSH_DETACH_RING - end;
    memcpy(s->ring + end, buf, first);
    memcpy(s->ring, buf + first, n - first);
    s->ring_len += n;
}

// The per-pass budget, as for a session, so a detached job can't hold up the main loop. A
// full-screen program draws nothing while detached: it redraws whole on attach (KEY_ATTACHED).
static int detached_write_space(void *ctx) {
    ssh_shell_t *s = ctx;
    if (s->sh.job.key)
        return 0;
    return s->pass_output >= SSH_DETACH_BUDGET ? 0 : (int)(SSH_DETACH_BUDGET - s->pass_output);
}

// `exit` or `logout` typed ahead before the connection dropped: nothing to disconnect, so the
// shell goes on the next pass instead of waiting out SSH_DETACH_KEEP_US.
static void detached_logout(void *ctx) {
    ((ssh_shell_t *)ctx)->logged_out = true;
}

// Its room is back at the next pass (detach_poll()), or once attached (KEY_ATTACHED).
static uint32_t detached_room_wake(void *ctx) {
    (void)ctx;
    return WAKE_LOOP;
}

// No terminal while detached: no cursor editing until a session attaches it again.
static int detached_columns(void *ctx) {
    (void)ctx;
    return -1;
}

const shell_io_t detach_io = {
    .name = "ssh (detached)",
    .read = detached_read,
    .write = detached_write,
    .logout = detached_logout,
    .crlf = true,               // the ring holds what the terminal would have got
    .console = false,
    .write_space = detached_write_space,
    .room_wake = detached_room_wake,
    .columns = detached_columns,
    .detached = true,
    .identity = detached_identity,
};

// --- detaching and attaching -------------------------------------------------------------------

static void release(unsigned i, const char *reason) {
    ssh_shell_t *s = detached[i];
    heap_release(HEAP_SHELL, s->ring);
    s->ring = NULL;
    if (free_shell)
        free_shell(s, reason);              // still in its entry: what ends says whose it was
    detached[i] = NULL;                     // (sshd.c's session_identity())
}

bool detach_shell(ssh_shell_t *s, uint64_t now, const char **why) {
    if (s->slot < 0) {                  // a caller's mistake: it would take a second entry
        *why = "already detached";
        return false;
    }
    if (!free_shell) {                  // detach_set_free() not called: it could never be freed
        *why = "not set up";
        return false;
    }
    int entry = -1;
    for (unsigned i = 0; i < SOS_SSH_MAX_DETACHED && entry < 0; i++)
        if (!detached[i])
            entry = (int)i;
    if (entry < 0) {                    // all taken: the oldest idle one makes room
        for (unsigned i = 0; i < SOS_SSH_MAX_DETACHED; i++)
            if (detached[i]->idle_us &&
                (entry < 0 || detached[i]->idle_us < detached[entry]->idle_us))
                entry = (int)i;
        if (entry < 0) {
            *why = "no room";           // running work is never ended to make room
            return false;
        }
    }
    // Bulk (docs/design/psram.md §5): what the terminal would have shown, written by
    // detached_write() and replayed by detach_attach(), both on the main loop (sshd_poll()), never
    // from lwIP's callbacks. The shell itself stays internal (§3.3). A fallback takes SRAM as the
    // heap_alloc() before the pool did, reserve or not (heap_alloc_bulk_unreserved(), §4.3): a
    // detach is an SSH session's own memory, so a dropped connection keeps its running work.
    char *ring = heap_alloc_bulk_unreserved(HEAP_SHELL, SSH_DETACH_RING);
    if (!ring) {
        *why = "out of memory";
        return false;
    }
    if (detached[entry])
        release((unsigned)entry, "idle, room for a newly detached shell");
    detached[entry] = s;
    s->ring = ring;
    s->ring_start = s->ring_len = s->ring_dropped = 0;
    s->dropped_last = 0;
    s->pass_output = 0;
    s->slot = -1;
    s->detached_us = now;
    s->idle_us = shell_busy(&s->sh) ? 0 : (now ? now : 1);     // 0 means not idle
    s->logged_out = false;
    shell_rebind(&s->sh, &detach_io, s);
    return true;
}

static void duration(char *out, size_t len, uint64_t us) {
    uint64_t m = us / 60000000;
    if (m < 60)
        snprintf(out, len, "%um", (unsigned)m);
    else
        snprintf(out, len, "%uh%02um", (unsigned)(m / 60), (unsigned)(m % 60));
}

void detach_attach(ssh_shell_t *s, const shell_io_t *io, void *ctx, int slot, uint64_t now) {
    unsigned label = 0;
    for (unsigned i = 0; i < SOS_SSH_MAX_DETACHED; i++)
        if (detached[i] == s) {
            detached[i] = NULL;
            label = i + 1;
        }
    s->slot = slot;
    shell_rebind(&s->sh, io, ctx);

    char line[96], ago[16];
    duration(ago, sizeof(ago), now - s->detached_us);
    int n = snprintf(line, sizeof(line), "attached to d%u (detached %s ago)\r\n", label, ago);
    io->write(ctx, line, n);

    if (s->sh.job.key) {                    // a full-screen program: it redraws, nothing to replay
        heap_release(HEAP_SHELL, s->ring);
        s->ring = NULL;
        s->ring_start = s->ring_len = s->ring_dropped = 0;
        s->idle_us = 0;
        shell_attached(&s->sh);         // background jobs' held output: once it has ended
        shell_raw_key(&s->sh, KEY_ATTACHED);
        return;
    }

    // The ring, from its first whole line when its start was overwritten (a cut line, or a cut
    // escape sequence, would show as garbage). Its bytes are already as the terminal wants them.
    size_t skip = 0;
    if (s->ring_dropped && s->ring_len && s->dropped_last != '\n') {
        while (skip < s->ring_len && s->ring[(s->ring_start + skip) % SSH_DETACH_RING] != '\n')
            skip++;
        skip = skip < s->ring_len ? skip + 1 : 0;   // no newline at all: show it as it is
    }
    if (s->ring_dropped + skip) {
        n = snprintf(line, sizeof(line), "[... %u bytes not shown ...]\r\n",
                     (unsigned)(s->ring_dropped + skip));
        io->write(ctx, line, n);
    }
    size_t start = (s->ring_start + skip) % SSH_DETACH_RING, left = s->ring_len - skip;
    while (left) {
        size_t chunk = left < SSH_DETACH_RING - start ? left : SSH_DETACH_RING - start;
        io->write(ctx, s->ring + start, (int)chunk);
        start = (start + chunk) % SSH_DETACH_RING;
        left -= chunk;
    }
    heap_release(HEAP_SHELL, s->ring);
    s->ring = NULL;
    s->ring_start = s->ring_len = s->ring_dropped = 0;
    s->idle_us = 0;
    // The replay may end with the prompt (the job finished while detached), or show nothing of
    // an open question's prompt (asked before the drop): erase the last line and draw it again.
    shell_hide_input(&s->sh);
    shell_show_input(&s->sh);
    // Then the background jobs' held output, at the prompt, in job order (jobs.md §3.4).
    shell_attached(&s->sh);
}

void detach_poll(uint64_t now, bool (*listed)(uint16_t uid, const uint8_t *key, size_t len),
                 bool (*may_sudo)(const uint8_t *key, size_t len)) {
    for (unsigned i = 0; i < SOS_SSH_MAX_DETACHED; i++) {
        ssh_shell_t *s = detached[i];
        if (!s)
            continue;
        // Before the shell's step: a key or user that was removed runs nothing more.
        if (listed && !listed(s->uid, s->key, s->key_len)) {
            release(i, "its key is no longer listed for its user");
            continue;
        }
        if (may_sudo && shell_any_elevated(&s->sh) && !may_sudo(s->key, s->key_len)) {
            release(i, "its key may no longer sudo, and it ran a root command");
            continue;
        }
        if (s->ended) {                 // `logout d<n>`: nothing more of it runs either
            release(i, "root ended it");
            continue;
        }
        s->pass_output = 0;
        if (!s->logged_out)
            shell_poll(&s->sh);
        // More than half the budget went out in this pass: the shell has been held to it, and
        // the ring (which keeps the newest) always takes more, so the next pass comes at once
        // (wake-on-event.md §3.1). A job that prints a little on every step still sleeps.
        if (!s->logged_out && s->pass_output > SSH_DETACH_BUDGET / 2)
            loop_wake(WAKE_LOOP);           // the shell's, after its poll: room next pass
        if (s->logged_out) {
            release(i, "logged out");
        } else if (shell_busy(&s->sh)) {
            s->idle_us = 0;
        } else if (!s->idle_us) {
            s->idle_us = now ? now : 1;
        } else if (now - s->idle_us >= SSH_DETACH_KEEP_US) {
            release(i, "idle for 30 minutes");
        }
        if (detached[i] && detached[i]->idle_us)    // the loop's next pass by then
            loop_due(detached[i]->idle_us + SSH_DETACH_KEEP_US);
    }
}

void detach_free_all(const char *reason) {
    for (unsigned i = 0; i < SOS_SSH_MAX_DETACHED; i++)
        if (detached[i])
            release(i, reason);
}
