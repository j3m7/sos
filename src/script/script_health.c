// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Core 0's answers to LR_INFO: the read-only tables of sos.sensors, sos.mem, sos.version,
// sos.reset_reason, sos.glitch, sos.wifi.status, sos.dmesg and sos.health, written with
// script_info.h. Each reads what the matching shell command (temp and power, mem, version, uptime,
// glitch, net and wifi, dmesg, health) shows, and all of it may be shown over SSH. None of it waits: the sensors' latest readings are used (taken
// every SENSORS_SAMPLE_S by the main loop), not a new reading.
//
// A field the board doesn't know is left out, so the script sees nil: the temp() and volts()
// helpers skip SENSORS_NONE, and script_info_str() writes nothing for a NULL string (wifi_ssid()
// when not connected, fault_last() when there was no fault).

#include "script/script_health.h"
#include "script/script_host.h"
#include "core/board.h"
#include "script/script_health_table.h"
#include "script/script_run.h"

#include <string.h>
#include <sys/time.h>

#include "hardware/structs/sysinfo.h"
#include "pico/cyw43_arch.h"
#include "pico/stdlib.h"
#include "pico/unique_id.h"
#include "lwip/netif.h"
#include "lwip/stats.h"

#include "core/chipinfo.h"
#include "core/config.h"
#include "core/consoleonly.h"
#include "core/countcheck.h"
#include "core/fault.h"
#include "core/glitchdet.h"
#include "core/health.h"
#include "core/heap.h"
#include "core/heaptag.h"
#include "core/log.h"
#include "core/otpread.h"
#include "core/resetwhy.h"
#include "core/rootsource.h"
#include "core/sensors.h"
#include "core/settings.h"
#include "core/stackmon.h"
#include "core/version.h"
#include "core/wdog.h"
#include "chat/chat.h"
#if SOS_HAVE_FILES
#include "files/sdcard.h"
#endif
#include "ssh/sshd.h"
#if SOS_HAVE_FILES
#include "tls/certstore.h"
#endif
#include "tls/tls_roots.h"
#include "core/core1.h"
#include "net/wifi.h"
#include "net/wifistat.h"
#include "time/rtc.h"
#include "time/timesync.h"

static void temp(script_info_t *w, const char *name, int tenths) {
    if (tenths != SENSORS_NONE)
        script_info_num(w, name, tenths / 10.0);
}

static void volts(script_info_t *w, const char *name, int mv) {
    if (mv != SENSORS_NONE)
        script_info_num(w, name, mv / 1000.0);
}

static void sensors_table(script_info_t *w) {
    temp(w, "temp", sensors_last_temp());
    const sensors_stats_t *t = sensors_temp_stats();
    if (t->count) {
        temp(w, "temp_min", t->min);
        temp(w, "temp_max", t->max);
    }
    script_info_bool(w, "temp_calibrated", settings()->temp_offset != 0);
    volts(w, "vsys", sensors_last_vsys());
    const sensors_stats_t *v = sensors_vsys_stats();
    if (v->count) {
        volts(w, "vsys_min", v->min);
        volts(w, "vsys_max", v->max);
    }
    int usb = sensors_usb_power();
    if (usb >= 0)
        script_info_bool(w, "usb", usb > 0);
}

// The script's own allocation is added by core 1, which keeps it.
static void mem_table(script_info_t *w, const struct script_run *asks) {
    heap_info_t h = heap_info();
    // As `mem`'s first two lines: the top (mallinfo's arena, holes included; not a high-water
    // mark) and the largest single block free (#687).
    script_info_open(w, "heap");
    script_info_int(w, "used", (int64_t)h.used);
    script_info_int(w, "top", (int64_t)h.arena);
    script_info_int(w, "total", (int64_t)h.total);
    script_info_int(w, "largest", (int64_t)heap_largest_free());
    script_info_close(w);
    script_info_open(w, "tags");
    for (int t = 0; t < HEAP_TAGS; t++) {
        if (!heap_tag_built((heap_tag_t)t))
            continue;
        script_info_open(w, heap_tag_name((heap_tag_t)t));
        script_info_int(w, "used", (int64_t)heap_tag_used((heap_tag_t)t));
        script_info_int(w, "peak", (int64_t)heap_tag_peak((heap_tag_t)t));
        // The part in the PSRAM pool (psram.md §4.4): 0 on a board without one.
        script_info_int(w, "psram", (int64_t)heap_tag_used_in((heap_tag_t)t, HEAP_POOL_PSRAM));
        script_info_close(w);
    }
    script_info_close(w);
    if (heap_pool_ready(HEAP_POOL_PSRAM)) {
        heap_pool_info_t p = heap_pool_info(HEAP_POOL_PSRAM);
        script_info_open(w, "psram");
        script_info_int(w, "used", (int64_t)p.used);
        script_info_int(w, "total", (int64_t)p.total);
        script_info_int(w, "largest", (int64_t)p.largest);
        script_info_int(w, "fallbacks", (int64_t)heap_bulk_fallbacks());
        script_info_close(w);
    }
    if (board_radio_ok()) {             // no lwIP without the Wi-Fi chip (#546)
        cyw43_arch_lwip_begin();
        struct stats_mem net = lwip_stats.mem;
        unsigned pool_err = lwip_stats.memp[MEMP_PBUF_POOL]->err;
        unsigned seg_err = lwip_stats.memp[MEMP_TCP_SEG]->err;
        cyw43_arch_lwip_end();
        script_info_open(w, "lwip");
        script_info_int(w, "used", (int64_t)net.used);
        script_info_int(w, "peak", (int64_t)net.max);
        script_info_int(w, "total", (int64_t)net.avail);
        // What the `net-pools` check judges, since boot (lwIP's counters, which wrap at 65536).
        script_info_open(w, "failures");
        script_info_int(w, "packets", pool_err);
        script_info_int(w, "segments", seg_err);
        script_info_int(w, "heap", net.err);
        script_info_close(w);
        script_info_close(w);
    }
    script_info_open(w, "stack");
    script_info_int(w, "peak", (int64_t)stackmon_peak());
    script_info_int(w, "size", (int64_t)stackmon_size());
    script_info_close(w);
    script_info_open(w, "core1_stack");
    core1_stack_use_t c1 = core1_stack_use();
    size_t c1_size, c1_peak = core1_stack_peak(&c1, &c1_size);
#if SOS_HAVE_LUA || SOS_HAVE_PYTHON
    size_t own_size, own_peak = script_run_stack_peak(asks, &own_size);
    if (own_peak)                       // Plus 2 W: its own
        c1_peak = own_peak, c1_size = own_size;
#endif
    script_info_int(w, "peak", (int64_t)c1_peak);
    script_info_int(w, "size", (int64_t)c1_size);
    script_info_close(w);
}

static void version_table(script_info_t *w) {
    char serial[2 * PICO_UNIQUE_BOARD_ID_SIZE_BYTES + 1], chip[64];
    pico_get_unique_board_id_string(serial, sizeof(serial));
    chipinfo_format(chip, sizeof(chip), rp2350_chip_version(), rp2350_rom_version(),
                    sysinfo_hw->package_sel);
    script_info_str(w, "firmware", sos_version);
    // The release (issue #658): describe whole, then its tag and the commits past it; no tag
    // before the first release.
    script_info_str(w, "describe", sos_describe);
    char tag[48];
    unsigned since;
    if (version_tag(sos_describe, tag, sizeof tag, &since)) {
        script_info_str(w, "tag", tag);
        script_info_int(w, "since_tag", since);
    }
    script_info_str(w, "serial", serial);
    script_info_str(w, "chip", chip);
    script_info_int(w, "chip_revision", rp2350_chip_version());
    script_info_int(w, "rom_version", rp2350_rom_version());
    otpread_status_t otp;
    otpread_status(&otp);
    script_info_bool(w, "secure_boot", otp.secure_boot);
    script_info_str(w, "debug", otp.debug_disabled ? "disabled"
                 : otp.secure_debug_disabled ? "secure disabled" : "enabled");
    script_info_str(w, "root_secret", rootsource() == ROOTSRC_OTP ? "otp"
                 : rootsource() == ROOTSRC_FLASH ? "flash" : "none");
    script_info_bool(w, "console_only", consoleonly_state() != CONSOLEONLY_NO);
}

// The same order as `uptime`: a fault record says the most.
static void reset_table(script_info_t *w) {
    const char *fault = fault_last();
    script_info_str(w, "cause", fault ? "fault" : glitchdet_caused_reset() ? "glitch"
                 : wdog_caused_reset() ? "watchdog" : "other");
    script_info_str(w, "detail", fault);
    script_info_str(w, "reason", resetwhy_name(resetwhy()));   // core/resetwhy.h: every reason
}

static void glitch_table(script_info_t *w) {
    unsigned setting = config_glitch_mode(settings()->glitch_detector);
    script_info_str(w, "mode", setting == 0 ? "off" : setting >= 5 ? "watch" : "on");
    if (setting)
        script_info_int(w, "sensitivity", (setting - 1) & 3u);
    script_info_bool(w, "armed", glitchdet_armed_sensitivity() >= 0);
    script_info_bool(w, "guard_tripped", glitchdet_guard_tripped());
    script_info_int(w, "resets", glitchdet_resets());
    script_info_bool(w, "caused_reset", glitchdet_caused_reset());
    if (glitchdet_caused_reset()) {
        script_info_open(w, "last");
        script_info_int(w, "detectors", glitchdet_last_triggers());
        script_info_int(w, "uptime", glitchdet_last_uptime_s());
        temp(w, "temp", glitchdet_last_temp());
        volts(w, "vsys", glitchdet_last_vsys());
        script_info_close(w);
    }
    if (setting >= 5 && glitchdet_watch_triggers()) {
        script_info_open(w, "watched");
        script_info_int(w, "detectors", glitchdet_watch_triggers());
        script_info_int(w, "uptime", glitchdet_watch_first_s());
        temp(w, "temp", glitchdet_watch_first_temp());
        volts(w, "vsys", glitchdet_watch_first_vsys());
        script_info_close(w);
    }
}

static void wifi_table(script_info_t *w) {
    script_info_str(w, "state", wifi_state());
    script_info_bool(w, "up", wifi_up());
    script_info_str(w, "ssid", wifi_ssid());
    uint8_t mac[CONFIG_MAC_LEN], own[CONFIG_MAC_LEN];
    char text[WIFI_MAC_TEXT];
    if (wifi_mac(mac, own))
        script_info_str(w, "mac", wifi_mac_text(mac, text));
    wifi_radio_t r;
    if (wifi_radio(&r)) {
        char bssid[18];
        snprintf(bssid, sizeof(bssid), "%02x:%02x:%02x:%02x:%02x:%02x", r.bssid[0], r.bssid[1],
                 r.bssid[2], r.bssid[3], r.bssid[4], r.bssid[5]);
        script_info_int(w, "rssi", r.rssi);
        script_info_int(w, "channel", r.channel);
        script_info_str(w, "bssid", bssid);
        if (r.noise)
            script_info_int(w, "noise", r.noise);
        if (r.rate)
            script_info_num(w, "rate_mbps", r.rate / 2.0);
        if (r.txpower && r.txpower != 127)
            script_info_num(w, "txpower_dbm", r.txpower / 4.0);
    }
    if (wifi_up()) {
        char ip[16], gw[16];
        cyw43_arch_lwip_begin();
        struct netif *n = &cyw43_state.netif[CYW43_ITF_STA];
        ip4addr_ntoa_r(netif_ip4_addr(n), ip, sizeof(ip));
        ip4addr_ntoa_r(netif_ip4_gw(n), gw, sizeof(gw));
        cyw43_arch_lwip_end();
        script_info_str(w, "ip", ip);
        script_info_str(w, "gateway", gw);
    }
    unsigned arp_in, arp_out;
    wifi_arp_counts(&arp_in, &arp_out);
    script_info_int(w, "arp_received", arp_in);
    script_info_int(w, "arp_sent", arp_out);
    // What the `wifi` check judges, since boot (docs/design/health.md §9.9).
    wifi_counts_t wc;
    wifi_counts(&wc);
    char fw[16];
    if (countcheck_fw_version(wc.ver, fw, sizeof(fw)))
        script_info_str(w, "firmware", fw);
    script_info_int(w, "drops", wc.drops);
    wifistat_t ws;
    wifistat_get(&ws);
    script_info_open(w, "errors");
    script_info_int(w, "timeout", ws.timeout);
    script_info_int(w, "io", ws.io);
    script_info_int(w, "bus", ws.bus);
    script_info_int(w, "tx", ws.tx);
    script_info_int(w, "other", ws.other);
    script_info_close(w);
}

// What `timectl` shows. The RTC is read (an I2C transfer of a few bytes).
static void clock_table(script_info_t *w) {
    timesync_info_t i;
    timesync_info(&i);
    script_info_bool(w, "set", i.source != NULL);
    script_info_str(w, "source", i.source);
    if (i.source) {
        struct timeval tv;
        gettimeofday(&tv, NULL);
        script_info_int(w, "time", tv.tv_sec);
    }
    script_info_str(w, "server", i.server);
    script_info_bool(w, "server_default", i.server_default);
    script_info_int(w, "auto_hours", i.auto_hours);
    if (i.syncing) {
        script_info_str(w, "syncing", i.syncing);
        script_info_bool(w, "syncing_sntp", i.syncing_sntp);
    }
    if (i.synced_ago_s != TIMESYNC_NEVER) {
        script_info_open(w, "last_sync");
        script_info_int(w, "ago", i.synced_ago_s);
        if (!i.step_set)
            script_info_int(w, "step_ms", i.step_ms);
        if (i.source && !strcmp(i.source, "nts"))
            script_info_int(w, "delay_ms", i.delay_ms);
        script_info_close(w);
    }
    if (i.failed_ago_s != TIMESYNC_NEVER) {
        script_info_open(w, "last_failure");
        script_info_int(w, "ago", i.failed_ago_s);
        script_info_str(w, "why", i.failed_why);
        if (i.retry_in_s)
            script_info_int(w, "retry_in", i.retry_in_s);
        script_info_close(w);
    }
    script_info_open(w, "rtc");
    int64_t t;
    rtc_status_t st = rtc_read(&t);
    script_info_str(w, "status", rtc_status_str(st));
    if (st == RTC_OK) {
        script_info_int(w, "time", t);
        script_info_bool(w, "battery_low", rtc_battery_low());
    }
    char cal[40];
    timesync_cal_str(cal, sizeof(cal));
    script_info_str(w, "cal", cal);
    if (rtc_load()) {
        char load[24];
        timeconv_format_load(load, sizeof(load), rtc_load());
        script_info_str(w, "load", load);
    }
    script_info_close(w);
}

// What `who` lists: one entry per shell, in slot order.
static void who_table(script_info_t *w) {
    chat_peer_t p[CHAT_MAX_PEERS];
    unsigned n = chat_peers(p, CHAT_MAX_PEERS);
    for (unsigned i = 0; i < n; i++) {
        script_info_open(w, "");
        script_info_int(w, "slot", p[i].slot);
        script_info_str(w, "name", p[i].name);
        script_info_str(w, "from", p[i].from);
        script_info_int(w, "seconds", p[i].since_s);
        script_info_bool(w, "chat", p[i].in_chat);
        script_info_close(w);
    }
}

// What `ssh` shows. The sessions are a list: login, address, state, sftp, seconds.
static void ssh_table(script_info_t *w) {
    sshd_info_t s;
    script_info_bool(w, "running", sshd_info(&s));
    if (!s.fingerprint)
        return;
    script_info_str(w, "key_type", s.key_type);
    script_info_str(w, "fingerprint", s.fingerprint);
    script_info_int(w, "max_sessions", s.max_sessions);
    script_info_int(w, "logins", s.logins);
    script_info_int(w, "refused_busy", s.refused_busy);
    script_info_int(w, "refused_penalty", s.refused_penalty);
    script_info_int(w, "dropped_stale", s.dropped_stale);
    script_info_int(w, "detached", s.detached);
    script_info_open(w, "sessions");
    for (unsigned i = 0; i < s.max_sessions; i++) {
        sshd_session_info_t ss;
        if (!sshd_session(i, &ss))
            continue;
        script_info_open(w, "");
        script_info_int(w, "slot", i + 1);
        script_info_str(w, "login", ss.login);
        script_info_str(w, "address", ss.address);
        script_info_str(w, "state", ss.state);
        script_info_bool(w, "sftp", ss.sftp);
        script_info_int(w, "seconds", ss.seconds);
        script_info_close(w);
    }
    script_info_close(w);
}

// What `tls roots` shows: the card's file, or without a card the built-in roots by
// name. Reading and checking the file takes what `tls roots` takes (up to CERTSTORE_FILE_MAX from the card, hashed).
static void tls_table(script_info_t *w) {
#if TLS_BUILTIN_ROOTS
    script_info_open(w, "builtin");
    for (unsigned i = 0; i < tls_root_count; i++)
        script_info_str(w, "", tls_roots[i].name);
    script_info_close(w);
#endif
#if SOS_HAVE_FILES
    certstore_info_t c;
    certstore_info(&c);
    script_info_open(w, "file");
    script_info_str(w, "path", CERTSTORE_FILE);
    script_info_str(w, "state", c.state);
    script_info_bool(w, "used", c.used);
    if (c.used)
        script_info_int(w, "count", c.count);
    script_info_str(w, "why", c.why);
    script_info_close(w);
#endif
}

#if SOS_HAVE_FILES
// What `sd info` shows; `sd info` does the same from any shell.
static void sd_table(script_info_t *w) {
    sdcard_info_t i;
    script_info_bool(w, "mounted", sdcard_info(&i));
    // What the `sd-bus` check judges: since the card's last initialisation (§9.9). From RAM.
    sdcard_counters_t c;
    sdcard_counters(&c);
    if (c.ever_ok) {
        const sdcard_ctr_t *e = &c.since_init;
        script_info_open(w, "errors");
        script_info_int(w, "failed_reads", e->failed_reads);
        script_info_int(w, "failed_writes", e->failed_writes);
        script_info_int(w, "crc", e->crc);
        script_info_int(w, "cmd", e->cmd);
        script_info_int(w, "write", e->write);
        script_info_int(w, "timeouts", e->timeout);
        script_info_close(w);
        script_info_int(w, "spi_khz", c.khz);
    }
    if (!i.card)
        return;
    script_info_str(w, "card", i.card);
    script_info_int(w, "card_bytes", (int64_t)i.card_bytes);
    script_info_bool(w, "encrypted", i.encrypted);
    script_info_str(w, "fs", i.fs);
    if (i.free_ok) {
        script_info_int(w, "total", (int64_t)i.total);
        script_info_int(w, "free", (int64_t)i.free);
        script_info_int(w, "cluster", i.cluster);
    }
}
#endif

// Room kept after the entries for the list's end and the three fields after it.
#define DMESG_TAIL 64

// One page of the log after `cursor`: {entries = { {time=, level=, facility=, text=}, ... },
// cursor=, more=, lost=}. As many entries as fit; `more` says there are others after them, which
// the next page (from the returned cursor) gives. `lost`: entries after the given cursor were
// overwritten (the history keeps only LOG_HISTORY_SIZE bytes).
static void dmesg_table(script_info_t *w, uint32_t cursor) {
    bool lost = false, more = false, first = true;
    log_entry_t e;
    script_info_open(w, "entries");
    for (;;) {
        uint32_t at = cursor;
        bool jumped;
        if (!log_history_entry(&cursor, &e, &jumped))
            break;
        if (first)
            lost = jumped;
        first = false;
        script_info_t saved = *w;
        int level = e.priority & SOS_LOG_LEVEL_MASK;
        script_info_open(w, "");
        script_info_num(w, "time", (double)e.uptime_ms / 1000.0);
        script_info_str(w, "level", log_level_name(level < SOS_LOG_ERR ? SOS_LOG_ERR : level));
        const char *facility = log_facility_name(e.priority & SOS_LOG_FACILITY_MASK);
        script_info_str(w, "facility", facility ? facility : "none");
        script_info_str(w, "text", e.text);
        script_info_close(w);
        if (w->failed || w->cap - w->len < DMESG_TAIL) {
            *w = saved;                         // the next page starts with this one
            cursor = at;                        // a position read before: not the first entry,
            more = true;                        // which always fits
            break;
        }
    }
    script_info_close(w);
    script_info_int(w, "cursor", cursor);
    script_info_bool(w, "more", more);
    script_info_bool(w, "lost", lost);
}

size_t script_health_fill(const struct script_run *asks, script_health_table_t which, uint32_t arg, uint8_t *buf, size_t cap) {
    script_info_t w;
    script_info_begin(&w, buf, cap);
    switch (which) {
    case LH_SENSORS: sensors_table(&w); break;
    case LH_MEM:     mem_table(&w, asks); break;
    case LH_VERSION: version_table(&w); break;
    case LH_RESET:   reset_table(&w); break;
    case LH_GLITCH:  glitch_table(&w); break;
    case LH_WIFI:    wifi_table(&w); break;
    case LH_CLOCK:   clock_table(&w); break;
    case LH_WHO:     who_table(&w); break;
    case LH_SSH:     ssh_table(&w); break;
    case LH_TLS:     tls_table(&w); break;
#if SOS_HAVE_FILES
    case LH_SD:      sd_table(&w); break;
#endif
    case LH_DMESG:   dmesg_table(&w, arg); break;
    case LH_HEALTH:  script_health_table(&w, arg); break;    // from check `arg`; no check is run
    default:         return 0;
    }
    return script_info_end(&w);
}
