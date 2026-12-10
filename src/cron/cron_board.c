// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// cron_port.h on the board: the clock and zone, FatFs for the table's files, the cron_off
// setting, POWMAN scratch 5 for the crash marker, and the reset reason.

#include "cron/cron_port.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

#include "chat/chat.h"
#include "core/heaptag.h"
#include "core/resetwhy.h"
#include "core/settings.h"
#include "ff.h"
#include "files/sdcard.h"
#include "hardware/structs/powman.h"
#include "time/timesync.h"
#include "time/tzrule.h"
#include "time/tzshow.h"
#if SOS_HAVE_LUA
#include "lua/lua_host.h"
#endif
#if SOS_HAVE_MAIL
#include "mail/mime_view.h"
#endif

// POWMAN scratch 5: glitchdet.c owns 0-4 (its comment lists who has the others).
#define REG_MARKER (powman_hw->scratch[5])

bool cron_port_clock_checked(void) {
    return timesync_clock_checked();
}

int64_t cron_port_now(void) {
    return (int64_t)time(NULL);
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
    return sdcard_mounted() ? sdcard_generation() : 0;
}

int cron_port_read(const char *path, char *buf, size_t size, const char **why) {
    // DMA target: a FIL (psram.md §3.2)
    FIL *f = heap_alloc_in(HEAP_SHELL, HEAP_INTERNAL, sizeof(FIL));
    if (!f) {
        *why = "not enough memory";
        return -1;
    }
    int n = -1;
    FRESULT fr = f_open(f, path, FA_READ);
    if (fr == FR_NO_FILE || fr == FR_NO_PATH) {
        n = CRON_FILE_NONE;
    } else if (fr != FR_OK) {
        *why = "can't be opened";
    } else {
        UINT got = 0;
        if (f_size(f) > size)
            *why = "too long";
        else if (f_read(f, buf, (UINT)f_size(f), &got) != FR_OK || got != f_size(f))
            *why = "can't be read";
        else
            n = (int)got;
        f_close(f);
    }
    heap_release(HEAP_SHELL, f);
    return n;
}

const char *cron_port_write(const char *path, const char *buf, size_t len) {
    if (!sdcard_mounted())
        return "no card";
    FRESULT fr = f_mkdir("/var");
    if (fr != FR_OK && fr != FR_EXIST)
        return "/var can't be made";
    fr = f_mkdir("/var/conf");
    if (fr != FR_OK && fr != FR_EXIST)
        return "/var/conf can't be made";
    // DMA target: a FIL (psram.md §3.2)
    FIL *f = heap_alloc_in(HEAP_SHELL, HEAP_INTERNAL, sizeof(FIL));
    if (!f)
        return "not enough memory";
    const char *why = NULL;
    UINT put = 0;
    if (f_open(f, path, FA_CREATE_ALWAYS | FA_WRITE) != FR_OK) {
        why = "can't be written";
    } else {
        if (f_write(f, buf, (UINT)len, &put) != FR_OK || put != len)
            why = "the card is full or failed";
        if (f_close(f) != FR_OK && !why)
            why = "the card failed";
    }
    heap_release(HEAP_SHELL, f);
    return why;
}

int cron_port_rename(const char *from, const char *to) {
    FRESULT fr = f_rename(from, to);
    return fr == FR_OK ? 0 : fr == FR_NO_FILE || fr == FR_NO_PATH ? CRON_FILE_NONE : -1;
}

int cron_port_unlink(const char *path) {
    FRESULT fr = f_unlink(path);
    return fr == FR_OK ? 0 : fr == FR_NO_FILE || fr == FR_NO_PATH ? CRON_FILE_NONE : -1;
}

bool cron_port_off(void) {
    return settings()->cron_off != 0;
}

bool cron_port_set_off(bool off) {
    uint8_t was = settings()->cron_off;
    settings()->cron_off = off ? 1 : 0;
    if (settings_save())
        return true;
    settings()->cron_off = was;
    return false;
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
    static char name[48];
    if (sh->io && sh->io->admin)
        return "console";
    const char *who = chat_name(sh);
    snprintf(name, sizeof(name), "ssh %s", who ? who : "session");
    return name;
}

const char *cron_port_lua_start(const char *path, const char *tag, uint32_t *handle) {
#if SOS_HAVE_LUA
    return lua_host_start_bg(path, tag, handle);
#else
    (void)path;
    (void)tag;
    (void)handle;
    return "this build has no Lua";
#endif
}

int cron_port_lua_state(uint32_t handle) {
#if SOS_HAVE_LUA
    switch (lua_host_bg_state(handle)) {
    case LUA_BG_RUNNING:
        return CRON_LUA_RUNNING;
    case LUA_BG_OK:
        return CRON_LUA_OK;
    case LUA_BG_STOPPED:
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
    lua_host_bg_stop(handle);
#else
    (void)handle;
#endif
}

void cron_port_shell_gone(shell_t *sh) {
#if SOS_HAVE_MAIL
    mime_view_forget(sh);
#endif
#if SOS_HAVE_LUA
    lua_host_forget(sh);
#endif
    (void)sh;
}
