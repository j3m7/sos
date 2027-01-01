// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// cron_port.h on the board: the clock and zone, the cron_off setting, POWMAN scratch 5 for the
// crash marker, and the reset reason. The table's files are cron_file.c's.

#include "cron/cron_port.h"

#include <stdio.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>

#include "chat/chat.h"
#include "core/config.h"
#include "core/core1.h"
#include "core/resetwhy.h"
#include "core/settings.h"
#include "files/files.h"
#include "files/sdcard.h"
#include "fs/fs.h"
#include "hardware/structs/powman.h"
#include "pico/time.h"
#include "time/timesync.h"
#include "time/tzrule.h"
#include "time/tzshow.h"
#include "native/native.h"
#if SOS_HAVE_LUA
#include "lua/lua_lang.h"
#include "script/script_host.h"
#endif

// POWMAN scratch 5: glitchdet.c owns 0-4 (its comment lists who has the others).
#define REG_MARKER (powman_hw->scratch[5])

bool cron_port_clock_checked(void) {
    return timesync_clock_checked();
}

int64_t cron_port_now(void) {
    return (int64_t)time(NULL);
}

uint64_t cron_port_next_minute_us(void) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    uint64_t into = (uint64_t)(tv.tv_sec % 60) * 1000000u + (uint64_t)tv.tv_usec;
    return time_us_64() + 60000000u - into;
}

int32_t cron_port_offset(int64_t t) {
    return tzrule_at(tzshow_rule(), t).offset;
}

void cron_port_show(int64_t t, char *buf, unsigned len) {
    tzshow_format(tzshow_rule(), t, TZSHOW_DATE_TIME, buf, len);
}

uint32_t cron_port_zone(void) {
    (void)tzshow_rule();                // parsed again only when the saved text changed
    return tzshow_parses();
}

uint32_t cron_port_card(void) {
    return fs_card_id();                // 0 while none is mounted, as the port asks
}

cron_mount_t cron_port_mount(void) {
    if (sdcard_mount_retry())
        return CRON_MOUNTED;
    bool none = sdcard_kept_unmounted() || (sdcard_last_mount_no_card() && !sdcard_last_mount_slow());
    return none ? CRON_MOUNT_NONE : CRON_MOUNT_FAILED;
}

bool cron_port_card_adopted(void) {
    return !fs_card_not_adopted();
}

bool cron_port_off(void) {
    return settings()->cron_off != 0;
}

const char *cron_port_set_off(bool off) {
    return settings_set(cron_off, off ? 1 : 0);
}

uint32_t cron_port_marker(void) {
    return REG_MARKER;
}

void cron_port_set_marker(uint32_t v) {
    REG_MARKER = v;
}

const char *cron_port_crash(void) {
    resetwhy_t why = resetwhy();
    if (why == RESETWHY_WATCHDOG || why == RESETWHY_FAULT || why == RESETWHY_STACK_SMASH)
        return resetwhy_name(why);
    return NULL;
}

const char *cron_port_session(const shell_t *sh) {
    static char name[CHAT_WHO_MAX + 8];
    if (sh->io && sh->io->console)
        return "console";
    char who[CHAT_WHO_MAX];
    chat_who(sh, who, sizeof(who));
    snprintf(name, sizeof(name), "ssh %s", who[0] ? who : "session");
    return name;
}

bool cron_port_user(uint16_t uid, char *name, size_t size) {
    if (uid == CONFIG_UID_ROOT) {
        snprintf(name, size, "root");
        return true;
    }
    const char *n = uid == SHELL_UID_NOBODY ? NULL : config_user_name(settings(), uid);
    if (!n)
        return false;
    snprintf(name, size, "%s", n);
    return true;
}

bool cron_port_installed(const fs_cred_t *who, uint16_t uid, const char *name) {
    char user[SHELL_USER_MAX + 1];
    return cron_port_user(uid, user, sizeof(user)) && files_byname_installed(who, uid, user, name);
}

int cron_port_uid(const char *name) {
    return config_user_find(settings(), name);
}

const fs_cred_t *cron_port_cred(uint16_t uid) {
    return files_cred_own(uid);
}

void cron_port_home(uint16_t uid, const char *name, char *out, size_t cap) {
    files_home_dir(uid, name, out, cap);
}

const char *cron_port_untrusted(uint16_t uid, const char *path, char *at, size_t at_size) {
    const fs_cred_t *who = files_cred_own(uid);
    return who ? files_untrusted_why(who, uid, path, at, at_size) : NULL;
}

const char *cron_port_boot_refused(char *todo, size_t size) {
#if SOS_HAVE_LUA
    _Static_assert(CRON_BOOT_TODO == SCRIPT_BOOT_TODO, "what cron.c gives is what the service fills");
    return script_host_boot_refused(todo, size);
#else
    fs_stat_t st;
    if (fs_card_not_adopted() || fs_stat(&FS_ROOT, CARD_AUTORUN, &st) != FS_OK)
        return NULL;
    snprintf(todo, size, "install an image with Lua");
    return "needs Lua, and " NO_LUA;
#endif
}

void cron_port_boot_note(void) {
#if !SOS_HAVE_LUA
    static bool said;
    char todo[CRON_BOOT_TODO];
    const char *why = said ? NULL : cron_port_boot_refused(todo, sizeof(todo));
    if (why) {
        said = true;
        log_msg(SOS_LOG_DAEMON | SOS_LOG_NOTICE, "cron: %s not started: it %s", CARD_AUTORUN, why);
    }
#endif
}

bool cron_port_has_lua(void) { return SOS_HAVE_LUA; }

const char *cron_port_lua_start(const char *path, const char *tag, const script_opts_t *opts,
                                uint16_t uid, const char *name, uint32_t *handle) {
#if SOS_HAVE_LUA
    const script_by_t by = {.kind = shell_user_is_root(uid) ? SCRIPT_BY_ROOTS_SCHEDULE : SCRIPT_BY_USERS_ENTRY, .uid = uid, .name = name};
    return script_host_start_bg(&lua_lang, path, tag, opts, &by, handle);
#else
    (void)path;
    (void)tag;
    (void)opts;
    (void)uid;
    (void)name;
    (void)handle;
    return NO_LUA;
#endif
}

int cron_port_lua_state(uint32_t handle) {
#if SOS_HAVE_LUA
    switch (script_host_bg_state(handle)) {
    case SCRIPT_BG_RUNNING:
        return CRON_LUA_RUNNING;
    case SCRIPT_BG_OK:
        return CRON_LUA_OK;
    case SCRIPT_BG_STOPPED:
        return CRON_LUA_STOPPED;
    default:
        return CRON_LUA_FAILED;
    }
#else
    (void)handle;
    return CRON_LUA_FAILED;
#endif
}

void cron_port_lua_stop(uint32_t handle) {
#if SOS_HAVE_LUA
    script_host_bg_stop(handle);
#else
    (void)handle;
#endif
}

cron_core1_t cron_port_core1(void) {
#if SOS_HAVE_NATIVE
    if (native_stopping())
        return CRON_CORE1_ENDING;
    if (core1_kind() && !native_has_room())
        return CRON_CORE1_TAKEN;
#endif
    return CRON_CORE1_FREE;
}

void cron_port_shell_gone(shell_t *sh) {
#if SOS_HAVE_LUA
    script_host_forget(sh);
#endif
#if SOS_HAVE_NATIVE
    native_forget(sh);
#endif
    (void)sh;
}
