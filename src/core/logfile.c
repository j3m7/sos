// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "core/logfile.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

#include "core/log.h"
#include "core/loopwake.h"

// A file, and a buffer, for each facility but "none": nothing in SOS logs without one, and what did would
// go to the first.
#define FILES (SOS_LOG_FACILITIES - 1)

static const char *const paths[FILES] = {
    LOGFILE_DIR "/kern.log", LOGFILE_DIR "/auth.log",
    LOGFILE_DIR "/daemon.log", LOGFILE_DIR "/user.log",
};

typedef struct {
    char data[LOGFILE_BUF];
    size_t len;
    uint64_t first_us;          // when its oldest line came in
    bool urgent;                // holds a warning or an error: write it out now
    bool started;               // the marker has gone in (this boot, mount or rotation)
    const char *marker;         // the next marker: "boot", "mounted" or "rotated"
} buffer_t;

static const logfile_hooks_t *hooks;
static buffer_t bufs[FILES];
static logfile_state_t state;
static int file_level = SOS_LOG_INFO;
static uint32_t stopped_generation;
static const char *error, *error_path;
static uint32_t bytes, lines, lost;
static uint32_t seen_generation;        // the mount the files were last written on
static unsigned rotate_days = 7, rotate_minute;
static bool rotated_known;              // `rotated` was read from the card (or set)
static int64_t rotated;
static uint32_t rotated_generation;     // the mount it was read on
static uint64_t last_retry_us;
static bool stopped_temporary;          // the stop was temporary: write again after a while
static uint64_t stopped_us;             // when it stopped (temporary)
static bool resumed_said;               // a temporary stop's "writing again" is still owed

void logfile_init(const logfile_hooks_t *h) {
    hooks = h;
    memset(bufs, 0, sizeof(bufs));
    state = LOGFILE_NO_CARD;
    error = error_path = NULL;
    stopped_temporary = resumed_said = false;
    bytes = lines = lost = 0;
    rotated_known = false;
    seen_generation = 0;
    for (int f = 0; f < FILES; f++)
        bufs[f].marker = "boot";
    last_retry_us = h ? h->now_us() : 0;    // logfile_start() has just tried
}

void logfile_set_rotation(unsigned days, unsigned minute) {
    rotate_days = days ? days : 1;
    rotate_minute = minute;
}

// When the next rotation is due: `rotate_days` days after the day of the last, at the time.
static int64_t next_rotation(void) {
    int64_t day = rotated - ((rotated % 86400) + 86400) % 86400;
    return day + (int64_t)rotate_days * 86400 + (int64_t)rotate_minute * 60;
}

// More than a full history needs: a round takes over 600 bytes as they are in the files (LOGFILE_BUF less two
// lines, a marker among them), and the history's 4 KB become at most four times as many there.
#define FLUSH_ROUNDS 32

static void take(void);
static const char *rotate(bool take_first);
static bool flush(int f);

// What's waiting is taken first, under whichever of the old and new levels lets more through:
// a change is logged just before it's made, and neither `log file err` (raising it) nor
// `log file info` after it (lowering it again, logged while it's still err) may filter out its
// own record.
void logfile_set_level(int level) {
    if (hooks) {
        if (level > file_level)
            file_level = level;
        take();
    }
    file_level = level;
}

// Before a reset (wdog_reboot(), the crash tests): until the history has nothing more, which may take
// several rounds, as a round ends with the first full buffer. A failed write ends it, and so do
// LOGFILE_FLUSH_MOST_MS and FLUSH_ROUNDS, for lines that keep coming: the watchdog runs on. Paused for a while (a temporary failure), it
// tries once anyway: the cause may be gone, and the reset would lose what waits in RAM. A write
// that works there ends the pause, as logfile_poll() would: the reset may not come (a crash test
// that doesn't reset), and flush() has already taken stopped_temporary away (#888).
void logfile_flush(void) {
    if (!hooks || !hooks->card_ready())
        return;
    if (state == LOGFILE_STOPPED && !stopped_temporary)
        return;
    uint64_t from = hooks->now_us();
    for (unsigned round = 0; round < FLUSH_ROUNDS; round++) {
        take();
        bool wrote = false;
        for (int f = 0; f < FILES; f++) {
            if (!bufs[f].len)
                continue;
            if (!flush(f))
                return;
            wrote = true;
        }
        if (!wrote)
            return;
        if (state == LOGFILE_STOPPED) {
            state = LOGFILE_WRITING;
            error = error_path = NULL;
        }
        if (hooks->now_us() - from >= LOGFILE_FLUSH_MOST_MS * 1000ull)
            return;
    }
}

int logfile_level(void) { return file_level; }

// The number of a facility's file; FILES or more: there is no such facility.
static unsigned file_of(int priority) {
    unsigned f = (unsigned)(priority & SOS_LOG_FACILITY_MASK) >> 3;
    return f ? f - 1 : 0;
}

const char *logfile_path(int facility) {
    unsigned f = file_of(facility);
    return f < FILES ? paths[f] : NULL;
}

void logfile_status(logfile_status_t *st) {
    st->state = hooks ? state : LOGFILE_OFF;
    st->error = error;
    st->error_path = error_path;
    st->temporary = state == LOGFILE_STOPPED && stopped_temporary;
    st->card_mounted = hooks && hooks->card_ready();
    st->bytes = bytes;
    st->lines = lines;
    st->lost = lost;
    st->buffered = 0;
    for (int f = 0; f < FILES; f++)
        st->buffered += bufs[f].len;
    st->rotate_days = rotate_days;
    st->rotate_minute = rotate_minute;
    st->rotated_known = rotated_known;
    st->rotated = rotated;
    st->next_rotation = rotated_known ? next_rotation() : 0;
}

// "2026-11-26T14:03:12.345Z" for a message logged `uptime_ms` after boot, or "+12.345" (since
// boot) while the clock isn't set.
static void stamp(char *out, size_t len, uint64_t uptime_ms) {
    int64_t wall;
    uint64_t now = hooks->now_us();
    if (hooks->wall_us(&wall)) {
        uint64_t age_us = now > uptime_ms * 1000 ? now - uptime_ms * 1000 : 0;
        int64_t t_ms = (wall - (int64_t)age_us) / 1000;
        time_t secs = (time_t)(t_ms / 1000);
        struct tm tm;
        gmtime_r(&secs, &tm);
        // Each field bounded to its digits, so the compiler sees the text fits (it can't know
        // a struct tm's ranges); for any real date the result is the same.
        snprintf(out, len, "%04u-%02u-%02uT%02u:%02u:%02u.%03uZ",
                 (unsigned)(tm.tm_year + 1900) % 10000u, (unsigned)(tm.tm_mon + 1) % 100u,
                 (unsigned)tm.tm_mday % 100u, (unsigned)tm.tm_hour % 100u,
                 (unsigned)tm.tm_min % 100u, (unsigned)tm.tm_sec % 100u,
                 (unsigned)(((t_ms % 1000) + 1000) % 1000));
    } else {
        snprintf(out, len, "+%llu.%03llu", (unsigned long long)(uptime_ms / 1000),
                 (unsigned long long)(uptime_ms % 1000));
    }
}

// Add a line to a facility's buffer (the caller made sure it fits).
static void put(int f, const char *line, size_t n) {
    buffer_t *b = &bufs[f];
    if (!b->len)
        b->first_us = hooks->now_us();
    memcpy(b->data + b->len, line, n);
    b->len += n;
}

static void put_line(int f, uint64_t uptime_ms, const char *level, const char *text) {
    char line[LOGFILE_LINE_MAX];
    char when[32];
    if (!bufs[f].started) {
        char boot[136];                 // "SOS <release> (<commit>), last reset: <why>"
        hooks->boot_text(boot, sizeof(boot));
        // The boot's own time; a mount's or rotation's marker, the time of the line it comes
        // before (lines logged while no card was in come after a mount, earlier than it).
        bool boot_marker = !strcmp(bufs[f].marker, "boot");
        stamp(when, sizeof(when), boot_marker ? 0 : uptime_ms);
        int n = boot_marker
                    ? snprintf(line, sizeof(line), "%s --- boot: %s ---\n", when, boot)
                    : snprintf(line, sizeof(line), "%s --- %s; this boot: %s ---\n", when,
                               !strcmp(bufs[f].marker, "rotated") ? "rotated" : "card mounted",
                               boot);
        put(f, line, n < (int)sizeof(line) ? (size_t)n : sizeof(line) - 1);
        bufs[f].started = true;
    }
    stamp(when, sizeof(when), uptime_ms);
    int n = snprintf(line, sizeof(line), "%s %s %s\n", when, level, text);
    if (n >= (int)sizeof(line)) {           // cut, keeping the newline
        n = (int)sizeof(line) - 1;
        line[n - 1] = '\n';
    }
    put(f, line, (size_t)n);
    lines++;
}

// Room the next line may need: the longest line, and the boot marker if it hasn't gone in yet.
static bool full(const buffer_t *b) {
    size_t need = b->started ? LOGFILE_LINE_MAX : 2 * LOGFILE_LINE_MAX;
    return LOGFILE_BUF - b->len < need;
}

// Room in every buffer for the next line, whichever file it's for: one more entry can be taken.
static bool room_everywhere(void) {
    for (int f = 0; f < FILES; f++)
        if (full(&bufs[f]))
            return false;
    return true;
}

// A write, rename or the rotation time failed: stop until the next mount, or, when the failure
// was temporary (memory short, #194), until LOGFILE_RETRY_TEMP_MS have passed. Into the history
// only: the writer is stopped, so this can't loop. The files get it once writing works again. A
// temporary failure that repeats while retrying isn't logged again: one line per shortage.
static void stop(const char *what, const char *path, const char *why) {
    bool again = stopped_temporary;         // retrying after a temporary stop
    state = LOGFILE_STOPPED;
    stopped_generation = hooks->card_generation();
    stopped_temporary = hooks->temporary && hooks->temporary();
    stopped_us = hooks->now_us();
    error = why;
    error_path = path;
    if (stopped_temporary) {
        if (!again)
            log_msg(SOS_LOG_DAEMON | SOS_LOG_WARNING,
                    "log: %s %s failed (%s); trying again every %u s", what, path, why,
                    LOGFILE_RETRY_TEMP_MS / 1000);
        resumed_said = true;
        return;
    }
    resumed_said = false;
    log_msg(SOS_LOG_DAEMON | SOS_LOG_ERR,
            "log: %s %s failed (%s); log files stopped until the card is mounted again", what,
            path, why);
}

// While stopped: true if it's time to try again (another mount, or a temporary stop's wait over).
static bool may_resume(void) {
    if (hooks->card_generation() != stopped_generation)
        return true;
    return stopped_temporary &&
           hooks->now_us() - stopped_us >= (uint64_t)LOGFILE_RETRY_TEMP_MS * 1000;
}

// Write a buffer out. False if the write failed (the writer has stopped).
static bool flush(int f) {
    buffer_t *b = &bufs[f];
    if (!b->len)
        return true;
    const char *why = "write failed";
    if (!hooks->append(paths[f], b->data, b->len, &why)) {
        stop("writing", paths[f], why);
        return false;
    }
    bytes += (uint32_t)b->len;
    b->len = 0;
    b->urgent = false;
    if (resumed_said) {                     // into the history; the files get it next flush
        resumed_said = false;
        stopped_temporary = false;
        log_msg(SOS_LOG_DAEMON | SOS_LOG_NOTICE, "log: writing the files again");
    }
    return true;
}

static bool due(const buffer_t *b, uint64_t now) {
    return b->len && (b->urgent || full(b) ||
                      now - b->first_us >= (uint64_t)LOGFILE_FLUSH_MS * 1000);
}

static void poll_once(void);

// The loop's next pass by the time something here is due (wake-on-event.md §2.1): a buffer's
// flush (at once past LOGFILE_FLUSHES_PER_POLL), the next rotation, a retry. now_us() is the
// loop's clock.
static void poll_due(void) {
    uint64_t now = hooks->now_us();
    if (state == LOGFILE_STOPPED) {
        if (stopped_temporary)
            loop_due(stopped_us + (uint64_t)LOGFILE_RETRY_TEMP_MS * 1000);
        return;                             // or a new mount
    }
    if (state == LOGFILE_NO_CARD) {
        if (hooks->retry_mount) {
            uint64_t last = last_retry_us;
            if (hooks->last_mount_us && hooks->last_mount_us() > last)
                last = hooks->last_mount_us();
            loop_due(last + (uint64_t)LOGFILE_RETRY_MS * 1000);
        }
        return;
    }
    for (int f = 0; f < FILES; f++) {
        const buffer_t *b = &bufs[f];
        if (b->len)
            loop_due(due(b, now) ? 0 : b->first_us + (uint64_t)LOGFILE_FLUSH_MS * 1000);
    }
    int64_t wall_us;
    if (rotated_known && hooks->wall_us(&wall_us)) {
        int64_t left = next_rotation() * 1000000 - wall_us;
        loop_due(left > 0 ? now + (uint64_t)left : 0);
    }
}

void logfile_poll(void) {
    if (!hooks)
        return;
    poll_once();
    poll_due();
}

static void poll_once(void) {
    if (state == LOGFILE_STOPPED) {
        if (may_resume()) {
            error = error_path = NULL;      // mounted again since, or a temporary wait over
            if (hooks->card_generation() != stopped_generation)
                stopped_temporary = resumed_said = false;   // a fresh mount: say nothing more
        } else if (hooks->card_ready()) {
            return;                         // the card is still mounted: wait for a new mount
        }
        // Stopped with no card mounted (a card that stopped answering is dropped, #191): the
        // quiet retry below goes on, and its mount (a new generation) resumes the files.
    }
    if (!hooks->card_ready()) {
        uint64_t now = hooks->now_us();
        // Not within LOGFILE_RETRY_MS of any mount attempt (logfile.h, last_mount_us): never a
        // second blocking card init in the main-loop pass of another.
        uint64_t last = last_retry_us;
        if (hooks->last_mount_us && hooks->last_mount_us() > last)
            last = hooks->last_mount_us();
        if (hooks->retry_mount && now - last >= (uint64_t)LOGFILE_RETRY_MS * 1000) {
            last_retry_us = now;
            hooks->retry_mount();
        }
        if (!hooks->card_ready()) {
            state = LOGFILE_NO_CARD;
            return;
        }
    }
    state = LOGFILE_WRITING;

    // Another mount (perhaps another card): each file that already had its marker gets one
    // again, so every card's files say which boot their lines are from.
    uint32_t gen = hooks->card_generation();
    if (gen != seen_generation) {
        seen_generation = gen;
        for (int f = 0; f < FILES; f++)
            if (bufs[f].started) {
                bufs[f].started = false;
                bufs[f].marker = "mounted";
            }
    }

    // Rotation: the last one's time is read once per mount (another card has its own); none
    // yet starts the count now. Due: rotate before taking anything more, so what's logged from
    // now on goes to the new files (what was taken before goes to the old ones).
    int64_t wall_us;
    if (rotated_known && rotated_generation != gen)
        rotated_known = false;
    if (!rotated_known && hooks->wall_us(&wall_us)) {
        rotated_generation = gen;
        rotated_known = hooks->load_rotated(&rotated);
        // Kept while the clock was wrong (more than a day ahead): start the count now instead
        // of waiting for that day.
        if (rotated_known && rotated > wall_us / 1000000 + 86400)
            rotated_known = false;
        if (!rotated_known) {
            const char *why = "write failed";
            rotated = wall_us / 1000000;
            if (!hooks->save_rotated(rotated, &why)) {
                stop("writing", LOGFILE_DIR "/.rotated", why);
                return;
            }
            rotated_known = true;
        }
    }
    if (rotated_known && hooks->wall_us(&wall_us) && wall_us / 1000000 >= next_rotation()) {
        if (rotate(false))
            return;
    }
    take();

    // Write out what's due, a few files per pass.
    uint64_t now = hooks->now_us();
    for (int f = 0, done = 0; f < FILES && done < LOGFILE_FLUSHES_PER_POLL; f++) {
        if (!due(&bufs[f], now))
            continue;
        if (!flush(f))
            return;
        done++;
    }
}

// Take what the history has into the buffers, while every buffer has room for one more line.
static void take(void) {
    log_entry_t e;
    while (room_everywhere()) {
        unsigned dropped = log_file_lost();
        if (dropped) {
            char text[80];
            snprintf(text, sizeof(text), "[log: %u message%s lost before they were written]",
                     dropped, dropped == 1 ? "" : "s");
            for (int f = 0; f < FILES; f++)
                put_line(f, hooks->now_us() / 1000, "warning", text);
            lost += dropped;
            continue;
        }
        if (!log_file_next(&e))
            break;
        int level = e.priority & SOS_LOG_LEVEL_MASK;
        if (level > file_level)
            continue;
        unsigned f = file_of(e.priority);
        if (f >= FILES)
            f = 0;
        put_line((int)f, e.uptime_ms, log_level_name(level), e.text);
        if (level <= SOS_LOG_WARNING)
            bufs[f].urgent = true;
    }
}

// By hand: what's been logged until now belongs to the old files. One take(): with more than the buffers
// hold waiting in the history, the rest goes to the new ones.
const char *logfile_rotate(void) {
    return rotate(true);
}

static const char *rotate(bool take_first) {
    if (!hooks)
        return "the log files aren't started";
    if (state == LOGFILE_STOPPED && hooks->card_generation() == stopped_generation &&
        !stopped_temporary)
        return error;                       // (a temporary stop: by hand, try now)
    if (!hooks->card_ready())
        return "no card mounted";
    // What's buffered belongs to the old files.
    if (take_first)
        take();
    for (int f = 0; f < FILES; f++)
        if (!flush(f))
            return error;
    // A rename failing part-way leaves the files before it rotated and .rotated as it was, so
    // after the next mount the rotation is due again and those files are rotated a second time
    // (their fresh .1 replaced by an almost empty one). Only on a card failing mid-operation, and
    // at most one period's lines: accepted rather than tracking each file's rotation.
    for (int f = 0; f < FILES; f++) {
        const char *why = "rename failed";
        if (!hooks->rotate_file(paths[f], &why)) {
            stop("rotating", paths[f], why);
            return error;
        }
        if (bufs[f].started) {              // the new file starts with a marker
            bufs[f].started = false;
            bufs[f].marker = "rotated";
        }                                   // (one not written this boot keeps its boot marker)
    }
    // The time is kept only with the clock set: without it the count goes on from the last.
    int64_t wall_us;
    if (hooks->wall_us(&wall_us)) {
        const char *why = "write failed";
        rotated = wall_us / 1000000;
        rotated_known = true;
        rotated_generation = hooks->card_generation();
        if (!hooks->save_rotated(rotated, &why)) {
            stop("writing", LOGFILE_DIR "/.rotated", why);
            return error;
        }
    }
    state = LOGFILE_WRITING;
    log_msg(SOS_LOG_DAEMON | SOS_LOG_NOTICE, "log: files rotated");
    return NULL;
}
