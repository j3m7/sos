// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

// The `timectl` and `nts` commands (moved from shell/shell.c, docs/design/build-features.md §4.1).

#include "time/time_cmd.h"
#include "core/board.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "core/config.h"
#include "core/log.h"
#include "core/settings.h"
#include "time/nts.h"
#include "time/rtc.h"
#include "time/timeconv.h"
#include "time/timesync.h"
#include "time/timetrust.h"
#include "time/tzzone.h"

static void show_ntp_sync_hours(shell_t *sh) {
    unsigned h = settings()->ntp_sync_hours;
    if (h)
        shell_printf(sh, "ntp sync: every %u h\n", h);
    else
        shell_printf(sh, "ntp sync: off (RTC only; 'timectl sync' syncs once)\n");
}

// `timectl auto [off | <hours>]`: periodic NTS sync (a setting, so root's to change).
static void cmd_time_auto(shell_t *sh, const char *value) {
    while (*value == ' ')
        value++;
    if (!*value) {
        show_ntp_sync_hours(sh);
        return;
    }
    if (!shell_require_root(sh))
        return;
    unsigned long hours = 0;
    if (strcmp(value, "off")) {
        char *end;
        hours = strtoul(value, &end, 10);
        if (*end || end == value || hours < 1 || hours > CONFIG_NTP_SYNC_HOURS_MAX) {
            shell_eprintf(sh, "not changed: give 'off' or hours from 1 to %u\n",
                          CONFIG_NTP_SYNC_HOURS_MAX);
            shell_job_failed(sh);
            return;
        }
    }
    if (shell_change_failed(sh, settings_set(ntp_sync_hours, (uint16_t)hours)))
        return;
    if (hours)
        shell_log_change(sh, "config: ntp sync every %lu h", hours);
    else
        shell_log_change(sh, "config: ntp sync off");
    show_ntp_sync_hours(sh);
}

// `timectl cal [off | <ppm>]`: RTC calibration (a setting, so root's to change). The value is
// how fast the RTC runs, in ppm (negative: slow); the RTC is then slowed, or sped up, by the
// nearest amount its offset register can do.
static void cmd_time_cal(shell_t *sh, const char *value) {
    char cal[40];
    while (*value == ' ')
        value++;
    if (!*value) {
        timesync_cal_str(cal, sizeof(cal));
        shell_printf(sh, "rtc calibration: %s\n", cal);
        return;
    }
    if (!shell_require_root(sh))
        return;
    int32_t mppm = 0;
    int steps = 0;
    if (strcmp(value, "off") &&
        (!timeconv_parse_ppm(value, &mppm) || !timeconv_cal_steps(mppm, &steps))) {
        shell_eprintf(sh, "not changed: give 'off', or how fast the RTC runs in ppm, from %d to %d "
                          "(negative: slow)\n",
                      TIMECONV_CAL_STEPS_MIN * TIMECONV_CAL_STEP_MPPM / 1000,
                      TIMECONV_CAL_STEPS_MAX * TIMECONV_CAL_STEP_MPPM / 1000);
        shell_job_failed(sh);
        return;
    }
    if (shell_change_failed(sh, settings_set(rtc_offset, (int8_t)steps)))
        return;
    bool applied = timesync_apply_cal();
    timesync_cal_str(cal, sizeof(cal));
    shell_log_change(sh, "config: rtc calibration %s", cal);
    shell_printf(sh, "rtc calibration: %s%s\n", cal,
                 applied ? "" : " (saved, but the RTC didn't take it)");
}

static void show_ntp_server(shell_t *sh) {
    const char *s = settings()->ntp_server;
    if (*s)
        shell_printf(sh, "nts server: %s\n", s);
    else
        shell_printf(sh, "nts server: %s (build default)\n", SOS_NTS_SERVER);
}

// `timectl server [<name> | default]`: NTS server (a setting, so root's to change). Its
// certificate chain must end at a trusted root (`tls roots`).
static void cmd_time_server(shell_t *sh, const char *value) {
    while (*value == ' ')
        value++;
    if (!*value) {
        show_ntp_server(sh);
        return;
    }
    if (!shell_require_root(sh))
        return;
    const sos_config_t *c = settings();
    char server[sizeof(c->ntp_server)] = {0};       // empty: the default
    if (strcmp(value, "default")) {
        const char *err = config_check_ntp_server(value);
        if (err) {
            shell_eprintf(sh, "not changed: %s\n", err);
            shell_job_failed(sh);
            return;
        }
        snprintf(server, sizeof(server), "%s", value);
    }
    if (shell_change_failed(sh, settings_set_array(ntp_server, server)))
        return;
    shell_log_change(sh, "config: nts server set to '%s'",
                     c->ntp_server[0] ? c->ntp_server : SOS_NTS_SERVER);
    show_ntp_server(sh);
    shell_eprintf(sh, "used from the next sync ('timectl sync' to sync now)\n");
}

#define TIME_SET_FORMS "YYYY-MM-DD HH:MM[:SS] (UTC) or Unix seconds"

// `timectl set <YYYY-MM-DD HH:MM[:SS] | unix s>` (root's): the last resort when no sync works
// (docs/design/time-trust.md §3.6). The clock and the RTC take it, unverified.
static void cmd_time_set(shell_t *sh, const char *value) {
    while (*value == ' ')
        value++;
    if (!*value) {
        shell_eprintf(sh, "usage: timectl set <" TIME_SET_FORMS ">\n");
        shell_job_misused(sh);
        return;
    }
    if (!shell_require_root(sh))
        return;
    int64_t t;
    if (!timetrust_parse(value, &t)) {
        shell_eprintf(sh, "not set: give the time as " TIME_SET_FORMS "\n");
        shell_job_failed(sh);
        return;
    }
    char buf[24], date[24];
    switch (timesync_set_by_hand(t)) {
    case TIMESYNC_SET_RANGE:
        shell_eprintf(sh, "not set: the time must be from this firmware's build to 2099-12-31\n");
        shell_job_failed(sh);
        return;
    case TIMESYNC_SET_BUSY:
        shell_eprintf(sh, "not set: a sync is running ('timectl' shows it); try again when it ends\n");
        shell_job_failed(sh);
        return;
    case TIMESYNC_SET_NO_RTC:
        shell_eprintf(sh, "the RTC didn't take it: the clock is set until the next boot\n");
        break;
    case TIMESYNC_SET_OK:
        break;
    }
    timeconv_format(t, buf, sizeof(buf));
    shell_log_change(sh, "config: clock set by hand to %s UTC", buf);
    shell_eprintf(sh, "time:   %s UTC (set by hand, not verified since boot)\n", buf);
    int64_t floor = timesync_floor();
    if (timetrust_set_warns(t, floor)) {
        timeconv_format(floor, date, sizeof(date));
        shell_eprintf(sh, "warning: earlier than the last time NTS verified (%.10s UTC); a sync "
                          "will move the clock forward again\n", date);
    }
}

static void on_floor_reset(shell_t *sh, char *answer, void *arg) {
    (void)arg;
    if (!answer || strcmp(answer, "yes")) {
        shell_eprintf(sh, "kept\n");
        shell_job_failed(sh);
        return;
    }
    char was[24];
    timeconv_format(timesync_floor(), was, sizeof(was));
    if (!timesync_floor_reset()) {
        shell_eprintf(sh, "not reset: writing to flash failed\n");
        shell_job_failed(sh);
        return;
    }
    shell_log_change(sh, "config: the last verified time (%.10s UTC) forgotten", was);
    shell_eprintf(sh, "forgotten; 'timectl sync' gets the time\n");
}

// `timectl floor [reset]`: the newest time a sync with certificate dates checked has verified
// (docs/design/time-trust.md §3.3), and root's way to forget one that is wrong.
static void cmd_time_floor(shell_t *sh, const char *value) {
    while (*value == ' ')
        value++;
    if (*value && strcmp(value, "reset")) {
        shell_eprintf(sh, "usage: timectl floor [reset]\n");
        shell_job_misused(sh);
        return;
    }
    if (*value && !shell_require_root(sh))
        return;
    char at[24], build[24];
    timeconv_format(timesync_floor(), at, sizeof(at));
    timeconv_format(timesync_build_time(), build, sizeof(build));
    bool none = timesync_floor() <= timesync_build_time();
    if (!*value) {
        shell_printf(sh, "floor:  %.10s UTC (%s); no sync sets the clock more than a day before\n",
                     at, none ? "this firmware's build" : "the last verified time");
        return;
    }
    if (none) {
        shell_eprintf(sh, "nothing to reset: no time later than this firmware's build (%.10s UTC) "
                          "was verified\n", build);
        return;
    }
    static const shell_answer_fn asking[] = {on_floor_reset};
    if (shell_question_taken(sh, "timectl floor reset", SHELL_QUESTIONS(asking)))
        return;
    shell_eprintf(sh, "This forgets the last verified time, %.10s UTC. The next sync may then set "
                      "any\ntime from this firmware's build (%.10s UTC) on.\n", at, build);
    shell_eprintf(sh, "Only for a date that is wrong. The clock itself stays as it is.\n");
    shell_ask(sh, "Forget it ('yes' to confirm)? ", false, on_floor_reset, NULL);
}

#ifdef SOS_TEST_COMMANDS
// `timectl rtc-set <time>` (test builds, root's): write the RTC alone, for the board run of
// docs/design/time-trust.md §5; the next boot reads it.
static void cmd_time_rtc_set(shell_t *sh, const char *value) {
    while (*value == ' ')
        value++;
    if (!shell_require_root(sh))
        return;
    int64_t t;
    if (!timetrust_parse(value, &t)) {
        shell_eprintf(sh, "usage: timectl rtc-set <" TIME_SET_FORMS ">\n");
        shell_job_misused(sh);
        return;
    }
    if (!timesync_rtc_set(t)) {
        shell_eprintf(sh, "the RTC didn't take it (2000 to 2099 only)\n");
        shell_job_failed(sh);
        return;
    }
    char buf[24];
    timeconv_format(t, buf, sizeof(buf));
    shell_eprintf(sh, "rtc:    %s UTC (the clock is unchanged; reboot to read it)\n", buf);
}

// `timectl load [7 | 12.5]` (test builds): the RTC crystal's load capacitance (CAP_SEL), set until
// the next boot puts the build's (SOS_RTC_LOAD_PF) back. Not a setting: the configuration is
// left alone.
static void cmd_time_load(shell_t *sh, const char *value) {
    char load[24];
    while (*value == ' ')
        value++;
    if (*value) {
        if (!shell_require_root(sh))
            return;
        uint8_t want = !strcmp(value, "7") ? RTC_LOAD_7PF
                       : !strcmp(value, "12.5") ? RTC_LOAD_12_5PF : 0;
        if (!want) {
            shell_eprintf(sh, "usage: timectl load [7 | 12.5]\n");
            shell_job_misused(sh);
            return;
        }
        if (!timesync_set_load(want)) {
            shell_eprintf(sh, "the RTC didn't take it\n");
            shell_job_failed(sh);
        }
    }
    if (!rtc_load()) {
        shell_printf(sh, "rtc crystal load: no rtc\n");
        return;
    }
    timeconv_format_load(load, sizeof(load), rtc_load());
    shell_printf(sh, "rtc crystal load: %s", load);
    timeconv_format_load(load, sizeof(load), rtc_load_board());
    shell_printf(sh, " (the build's: %s, set again at boot)\n", load);
}
#endif

// Clock sync is allowed from SSH too: it can't lock anyone out, and the RTC drifts.
void timectl_command(shell_t *sh, char *args) {
    if (!args)
        timesync_status(sh);
    else if (!strcmp(args, "sync")) {
        const char *why = !shell_is_root(sh) ? timesync_request_nts_limited()
                          : timesync_request_nts() ? NULL : "a sync is already running";
        shell_eprintf(sh, "nts: %s\n", why ? why : "sync started; 'timectl' shows the result");
        if (why)
            shell_job_failed(sh);
    } else if (!strcmp(args, "sync sntp")) {
        // Unauthenticated: whoever answers sets the clock, which TLS checks certificate dates
        // against. So only root's, like the configuration.
        if (!shell_require_root(sh))
            return;
        const char *why = timesync_request_sntp();
        if (why) {
            shell_eprintf(sh, "sntp: %s\n", why);
            shell_job_failed(sh);
            return;
        }
        shell_log_change(sh, "config: unauthenticated clock sync (sntp) asked");
        shell_eprintf(sh, "sntp: unauthenticated sync from " SOS_NTP_SERVER
                      " started; 'timectl' shows the result\n");
    } else if (!strncmp(args, "auto", 4) && (args[4] == ' ' || !args[4]))
        cmd_time_auto(sh, args + 4);
    else if (!strncmp(args, "server", 6) && (args[6] == ' ' || !args[6]))
        cmd_time_server(sh, args + 6);
    else if (!strncmp(args, "cal", 3) && (args[3] == ' ' || !args[3]))
        cmd_time_cal(sh, args + 3);
    else if (!strncmp(args, "set", 3) && (args[3] == ' ' || !args[3]))
        cmd_time_set(sh, args + 3);
    else if (!strncmp(args, "floor", 5) && (args[5] == ' ' || !args[5]))
        cmd_time_floor(sh, args + 5);
    else if (!strncmp(args, "zone", 4) && (args[4] == ' ' || !args[4]))
        tzzone_command(sh, args + 4);
#ifdef SOS_TEST_COMMANDS
    else if (!strncmp(args, "load", 4) && (args[4] == ' ' || !args[4]))
        cmd_time_load(sh, args + 4);
    else if (!strncmp(args, "rtc-set", 7) && (args[7] == ' ' || !args[7]))
        cmd_time_rtc_set(sh, args + 7);
#endif
    else {
        shell_eprintf(sh, "usage: timectl [sync [sntp] | set <time> | auto [off | <hours>] | "
                          "server [<name> | default] | cal [off | <ppm>] | floor [reset] | "
#if SOS_HAVE_FILES
                          "zone [<name> | utc | list [<prefix>] | install]]\n");
#else
                          "zone [utc]]\n");
#endif
        shell_job_misused(sh);
    }
}

// `nts` / `nts ke [host]` / `nts query` (root): NTS key exchange and authenticated time queries
// (development: queries report the offset but don't set the clock yet).
void nts_command(shell_t *sh, char *args) {
    if (!args) {
        nts_status(sh);
        return;
    }
    if (!strcmp(args, "query")) {
        // Each one asks the server: root's, as it is for development.
        if (!shell_require_root(sh))
            return;
        const char *err = nts_query_start();
        if (err) {
            shell_eprintf(sh, "nts: %s\n", err);
            shell_job_failed(sh);
        } else
            shell_eprintf(sh, "nts: query started; 'nts' shows the result\n");
        return;
    }
    if (strncmp(args, "ke", 2) || (args[2] != ' ' && args[2])) {
        shell_eprintf(sh, "usage: nts [ke [<host>] | query]\n");
        shell_job_misused(sh);
        return;
    }
    const char *host = args + 2;
    while (*host == ' ')
        host++;
    // Another host makes the device connect out to it: root's. An ordinary user may run the
    // exchange with the build-time default server (SOS_NTS_SERVER).
    if (*host && !shell_require_root(sh))
        return;
    if (*host && config_check_ntp_server(host)) {
        shell_eprintf(sh, "bad host name: %s\n", config_check_ntp_server(host));
        shell_job_failed(sh);
        return;
    }
    if (*host)                              // the board connects out to a host root named
        shell_log_change(sh, "nts: key exchange with %.100s asked", host);
    const char *why = !shell_is_root(sh) ? timesync_nts_ke_limited()
                      : nts_ke_start(*host ? host : NULL)
                          ? NULL : "a key exchange or query is already running";
    shell_eprintf(sh, "nts: %s\n", why ? why : "key exchange started; 'nts' shows the result");
    if (why)
        shell_job_failed(sh);
}

// NTS servers the board knows: the build's default and the one set with `timectl server`.
void time_nts_servers(shell_value_fn fn, void *arg) {
    const char *set = settings()->ntp_server;
    fn(NTS_DEFAULT_SERVER, "default", arg);
    if (set[0] && strcmp(set, NTS_DEFAULT_SERVER))
        fn(set, "set with 'timectl server'", arg);
}

// `nts ke <host>` and `timectl server <name>`: those servers; root's, as another host is.
static void tab_nts_hosts(shell_t *sh, shell_value_fn fn, void *arg) {
    if (shell_is_root(sh))
        time_nts_servers(fn, arg);
}

static void tab_time_server(shell_t *sh, shell_value_fn fn, void *arg) {
    if (!shell_is_root(sh))
        return;
    fn("default", NULL, arg);
    time_nts_servers(fn, arg);
}

static const shell_values_t nts_hosts = SHELL_VALUES_INIT(tab_nts_hosts);
static const shell_values_t time_servers = SHELL_VALUES_INIT(tab_time_server);
static const shell_values_t time_zones = SHELL_VALUES_INIT(tzzone_tab);

// The words Tab offers (shell.h).
#define END {0}
#define W(name) {name, NULL, 0}
const shell_word_t timectl_words[] = {
    {"sync", (const shell_word_t[]){{"sntp", NULL, SHELL_ROOT}, END}, 0},
    {"set", NULL, SHELL_ROOT},
    {"auto", (const shell_word_t[]){{"off", NULL, SHELL_ROOT}, END}, 0},
    {"server", SHELL_VALUES_OF(time_servers), 0},
    {"cal", (const shell_word_t[]){{"off", NULL, SHELL_ROOT}, END}, 0},
    {"floor", (const shell_word_t[]){{"reset", NULL, SHELL_ROOT}, END}, 0},
    {"zone", SHELL_VALUES_OF(time_zones), 0},
#ifdef SOS_TEST_COMMANDS
    {"load", (const shell_word_t[]){W("7"), W("12.5"), END}, SHELL_ROOT | SHELL_HIDDEN},
    {"rtc-set", NULL, SHELL_ROOT | SHELL_HIDDEN},
#endif
    END};
const shell_word_t nts_words[] = {{"ke", SHELL_VALUES_OF(nts_hosts), 0}, {"query", NULL, SHELL_ROOT}, END};
#undef W
#undef END
