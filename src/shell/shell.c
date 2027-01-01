// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "shell/shell.h"
#include "shell/health_job.h"
#include "shell/sudo.h"
#include "core/board.h"
#include "shell/fileform.h"
#include "shell/options.h"
#include "shell/words.h"
#include "shell/console_hold.h"
#include "shell/console_uart.h"
#include "shell/login.h"
#include "shell/clear_cmd.h"
#ifdef SOS_TEST_COMMANDS
#include "shell/core1_cmd.h"
#endif
#include "shell/info_cmds.h"
#include "shell/ps_cmd.h"
#include "shell/pin_cmd.h"
#include "shell/update_cmd.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "hardware/regs/powman.h"
#include "hardware/structs/powman.h"
#include "hardware/structs/sysinfo.h"
#include "pico/cyw43_arch.h"
#include "pico/stdlib.h"
#include "pico/unique_id.h"
#include "lwip/stats.h"

#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssl/wolfcrypt/hash.h>

#include "chat/chat.h"
#include "core/bootkey.h"
#include "core/chipinfo.h"
#include "core/config.h"
#include "core/core1.h"
#include "core/decimal.h"
#include "core/failflash.h"
#include "core/fault.h"
#include "core/flashop.h"
#include "core/glitchdet.h"
#include "core/resetwhy.h"
#include "core/restart.h"
#include "core/clocks.h"
#include "core/health.h"
#include "core/rngkeys.h"
#include "core/load.h"
#include "core/statecheck.h"
#include "core/heap.h"
#include "core/heaptag.h"
#include "core/history.h"
#ifdef SOS_PERMANENT_COMMANDS
#include "core/keymode_board.h"
#include "core/keyops_board.h"
#include "core/secure_board.h"
#include "core/shred_board.h"
#include "shell/shred_cmd.h"
#endif
#include "core/bgcheck_board.h"
#include "core/countcheck.h"
#include "core/countcheck_board.h"
#include "core/fullcheck_board.h"
#include "core/log.h"
#include "core/loopwake.h"
#include "core/dmaguard.h"
#include "core/memguard.h"
#include "core/secrets.h"
#ifdef SOS_TEST_COMMANDS
#if SOS_HAVE_FILES
#include "core/k1time.h"
#endif
#include "core/memhold.h"
#include "core/memlimit.h"
#include "core/polltime.h"
#ifdef SOS_PSRAM_TEST
#include "core/psramtest_board.h"
#endif
#ifdef SOS_SAMPLER
#include "core/pcsample.h"
#endif
#include "core/trng_dump.h"
#endif
#include "core/logger.h"
#include "core/otpread.h"
#include "core/rootflash.h"
#include "core/rootsecret.h"
#include "core/rootsource.h"
#include "core/consoleonly.h"
#include "core/poweroff.h"
#include "core/sensors.h"
#include "core/settings.h"
#include "core/slot.h"
#include "core/stackmon.h"
#ifdef SOS_UPDATE_INSTALL
#include "core/updrun.h"
#endif
#include "core/version.h"
#include "core/wdog.h"
#include "edit/edit.h"
#include "edit/watch.h"
#if SOS_HAVE_FILES
#include "core/logfile.h"
#include "cron/cron.h"
#include "files/cmp.h"
#include "files/du.h"
#include "files/find.h"
#include "files/files.h"
#include "files/ls.h"
#include "files/gzip.h"
#include "files/modes.h"
#include "files/motd.h"
#include "files/rm.h"
#include "files/script_fs.h"
#if SOS_HAVE_NATIVE
#include "native/codecopy.h"
#include "shell/progmem_cmd.h"
#include "make/make_fs.h"
#endif
#include "files/sdcard.h"
#include "fs/ext4_card.h"
#include "fs/ext4_format.h"
#include "fs/fs.h"
#include "files/sign.h"
#include "files/signkey.h"
#include "files/sums.h"
#include "files/verify.h"
#include "files/tail.h"
#include "files/tar.h"
#include "files/unzip.h"
#include "pkg/pkgcmd.h"
#include "man/man.h"
#endif
#include "native/native.h"
#include "python/py_lang.h"
#if SOS_HAVE_LUA
#include "lua/lua_fp.h"
#include "lua/lua_lang.h"
#include "lua/lua_mem.h"
#include "script/script_bridge.h"
#include "script/script_host.h"
#endif
#include "net/fetch.h"
#include "net/http.h"
#include "net/net_check.h"
#include "net/ping.h"
#include "net/wifi.h"
#include "net/wifi_cmd.h"
#include "net/wifistat.h"
#include "ssh/hostkey.h"
#include "ssh/ssh_cmd.h"
#if SOS_HAVE_FILES
#include "ssh/sftpc_cmd.h"
#endif
#include "ssh/sshc_cmd.h"
#include "ssh/sshd.h"
#include "time/nts.h"
#include "time/time_cmd.h"
#include "time/timeconv.h"
#include "time/tzshow.h"
#include "time/timesync.h"
#include "time/tzzone.h"
#include "tls/certstore.h"
#include "tls/tls_cmd.h"
#if SOS_HAVE_HTTPD
#include "httpd/httpd_cmd.h"
#endif
#include "net/fw_cmd.h"
#include "net/route_cmd.h"
#if SOS_HAVE_WIREGUARD
#include "net/wg_cmd.h"
#endif

// --- helpers -------------------------------------------------------------------------------------

// shell_require_root(), shell_change_failed() and the like: shell/rights.c.

// These rewrite what an older image must find as it left it, should this one's trial fail.
bool shell_refused_on_trial(shell_t *sh, const char *what) {
    if (!flashop_holding())
        return false;
    shell_eprintf(sh, "%s: " FLASHOP_HELD_TEXT "\n", what);
    shell_job_failed(sh);
    return true;
}

// --- information ---------------------------------------------------------------------------------

// The release and commit, then which board and chip this is. The serial is the one the board shows over USB
// (and to picotool); the chip revision decides which published attacks apply (issue #64).
static void cmd_version(shell_t *sh) {
    char serial[2 * PICO_UNIQUE_BOARD_ID_SIZE_BYTES + 1], chip[64];
    pico_get_unique_board_id_string(serial, sizeof(serial));
    chipinfo_format(chip, sizeof(chip), rp2350_chip_version(), rp2350_rom_version(),
                    sysinfo_hw->package_sel);
    char name[VERSION_NAME_MAX];
    version_name(name, sizeof name, sos_describe, sos_version);
    shell_printf(sh, "SOS %s\n", name);
    // What this image was built with (docs/design/build-features.md §7): a stripped image never
    // looks like a full one with commands missing.
    shell_printf(sh, "features: %s\n", SOS_FEATURE_LIST);
#if defined(SOS_TEST_COMMANDS) && defined(SOS_FORCE_CONSOLE_ONLY)
    shell_printf(sh, "build: test commands, console-only forced\n");
#elif defined(SOS_TEST_COMMANDS)
    shell_printf(sh, "build: test commands\n");
#elif defined(SOS_FORCE_CONSOLE_ONLY)
    shell_printf(sh, "build: console-only forced\n");
#endif
#ifdef SOS_BURN_IMAGE
    shell_printf(sh, "THIS IS THE BURN IMAGE: it can write OTP (`rootsecret burn`). Not for "
                     "everyday use.\n");
#endif
#ifdef SOS_PERMANENT_COMMANDS
    shell_printf(sh, "THIS IMAGE HAS THE PERMANENT COMMANDS (secure, bootkey add and revoke, shred): what "
                     "they write is for good.\n");
#endif
    shell_printf(sh, "board: serial %s (%s, %s)\n", serial, SOS_BOARD_NAME, SOS_CARRIER_NAME);
    shell_printf(sh, "chip: %s\n", chip);
    otpread_status_t otp;
    otpread_status(&otp);
    shell_printf(sh, "secure boot: %s\n", otp.secure_boot
                     ? "on (only firmware signed with a boot key in OTP starts)"
                     : "off (open board: any firmware starts)");
    shell_printf(sh, "debug port: %s\n", otp.debug_disabled ? "disabled"
                     : otp.secure_debug_disabled ? "Secure debug disabled" : "enabled");
    shell_printf(sh, "root secret: %s\n", rootsource() == ROOTSRC_OTP ? "in OTP"
                     : rootsource() == ROOTSRC_FLASH ? "in flash (open board)" : "none");
    switch (consoleonly_state()) {
    case CONSOLEONLY_NO:
        shell_printf(sh, "console-only setup: no (a settings file written to flash over USB is "
                         "accepted, as `ninja provision` writes it)\n");
        break;
    case CONSOLEONLY_YES:
        shell_printf(sh, "console-only setup: yes%s (settings files written over USB are refused; "
                         "set up on the console only)\n",
                     consoleonly_forced() ? ", forced by this test build, not by the board" : "");
        break;
    case CONSOLEONLY_YES_UNREADABLE:
        shell_printf(sh, "console-only setup: yes, because its marker in OTP can't be read\n");
        break;
    case CONSOLEONLY_YES_DAMAGED:
        shell_printf(sh, "console-only setup: yes, because its marker in OTP is neither blank nor "
                         "whole (rows 0x%06lx 0x%06lx 0x%06lx)\n",
                     (unsigned long)consoleonly_rows()[0], (unsigned long)consoleonly_rows()[1],
                     (unsigned long)consoleonly_rows()[2]);
        break;
    }
    // Secure boot and debug are what the chip latched at reset. Its OTP rows should say the same.
    if (!otp.rows_readable)
        shell_printf(sh, "(the OTP rows behind those flags are unreadable, so they couldn't be "
                         "cross-checked)\n");
    else if (!otp.rows_agree)
        shell_printf(sh, "WARNING: the OTP rows say otherwise (rows 0x%02lx, chip 0x%02lx): "
                         "written since the last reset, or damaged\n",
                     (unsigned long)(otp.rows & 0x7f), (unsigned long)(otp.latched & 0x7f));
}

// --- boot key --------------------------------------------------------------------------------

static void print_hash(shell_t *sh, const uint8_t *hash) {
    char hex[2 * BOOTKEY_HASH_LEN + 1];
    for (unsigned i = 0; i < BOOTKEY_HASH_LEN; i++)
        snprintf(hex + 2 * i, 3, "%02x", hash[i]);
    shell_printf(sh, "%s", hex);
}

// `bootkey`: would this firmware still start with secure boot on? It finds the public key the
// running image is signed with, hashes it as the boot ROM does, and compares that with the boot
// key slots in OTP. Reads only. The runbooks (docs/security/README.md) run it before the bit
// that turns secure boot on is written, because a wrong hash in OTP then means a board that
// runs nothing.
#ifdef SOS_PERMANENT_COMMANDS
// `bootkey add` and `bootkey revoke <slot>`: the board restarts into key mode, which asks for everything
// and does it (core/keymode.h). Here only what is known to be refused there is refused.
static void into_key_mode(shell_t *sh, keymode_req_t req) {
    char what[24];
    if (req.what == KEYMODE_ADD)
        snprintf(what, sizeof(what), "bootkey add");
    else if (req.what == KEYMODE_SECURE)
        snprintf(what, sizeof(what), "secure");
    else
        snprintf(what, sizeof(what), "bootkey revoke %u", req.arg);
    if (!shell_require_console(sh) || shell_refused_on_trial(sh, what))
        return;
    const char *why = keyops_refused(req);
    if (why) {
        shell_eprintf(sh, "%s: %s\n", what, why);
        shell_job_failed(sh);
        return;
    }
    shell_log_change(sh, "%s asked: restarting into key mode", what);
    shell_printf(sh, "The board restarts with nothing but this console. Open the terminal again: it asks "
                     "for the console's\npassword, if there is one, and shows what it will do. Nothing is written before that.\n");
    keymode_request(req);
    shell_eprintf(sh, "%s: only with a terminal on USB\n", what);
    shell_job_failed(sh);
}

static void secure_line(void *arg, const char *step, const char *state) {
    shell_printf(arg, "  %-32s%s\n", step, state);
}

// `secure`: make this an open board no longer, or add what a secured one lacks (core/secureburn.h).
static void run_secure(shell_t *sh, char *args) {
    if (args && !strcmp(args, "plan")) {
        shell_printf(sh, "`secure` on this board, %s:\n", secure_board_on_already()
                         ? "which has secure boot on" : "which is open");
        secure_board_plan(secure_line, sh);
        const char *why = secure_board_refused();
        if (why)
            shell_printf(sh, "It can't be run now: %s.\n", why);
        shell_printf(sh, "Nothing was written.\n");
        return;
    }
    if (args && *args) {
        shell_eprintf(sh, "usage: secure [plan]\n");
        shell_job_misused(sh);
        return;
    }
    into_key_mode(sh, (keymode_req_t){ KEYMODE_SECURE, 0 });
}
#endif

static void cmd_bootkey(shell_t *sh, const char *args) {
#ifdef SOS_PERMANENT_COMMANDS
    if (args && *args) {
        const char *slot = !strncmp(args, "revoke ", 7) ? args + 7 : "";
        if (!strcmp(args, "add")) {
            into_key_mode(sh, (keymode_req_t){ KEYMODE_ADD, 0 });
        } else if (slot[0] >= '0' && slot[0] <= '3' && !slot[1]) {
            into_key_mode(sh, (keymode_req_t){ KEYMODE_REVOKE, (unsigned)(slot[0] - '0') });
        } else {
            shell_eprintf(sh, "usage: bootkey [add | revoke <slot 0 to 3>]\n");
            shell_job_misused(sh);
        }
        return;
    }
#else
    if (args && *args) {
        shell_eprintf(sh, "bootkey: only shows the keys in this build, nothing was changed: 'add' and 'revoke' need one "
                          "with SOS_PERMANENT_COMMANDS\n");
        shell_job_failed(sh);
        return;
    }
#endif
    size_t len;
    const uint8_t *image = slot_running_image(XIP_BASE, &len);
    const uint8_t *pubkey;
    bootkey_image_t kind = bootkey_image_pubkey(image, len, &pubkey);
    uint8_t hash[BOOTKEY_HASH_LEN];
    bool signed_image = kind == BOOTKEY_IMAGE_SIGNED &&
                        wc_Sha256Hash(pubkey, BOOTKEY_PUBKEY_LEN, hash) == 0;
    if (signed_image) {
        shell_printf(sh, "this firmware: signed; its key's hash is ");
        print_hash(sh, hash);
        shell_printf(sh, "\n");
    } else if (kind == BOOTKEY_IMAGE_UNSIGNED) {
        shell_printf(sh, "this firmware: not signed\n");
    } else if (kind == BOOTKEY_IMAGE_SIGNED) {
        shell_printf(sh, "this firmware: signed, but hashing its key failed\n");
    } else {
        shell_printf(sh, "this firmware: its image description wasn't found in flash, so "
                         "nothing can be said about its signature\n");
    }

    bootkey_otp_t otp;
    otpread_status_t st;
    otpread_status(&st);
    shell_printf(sh, "secure boot: %s\n", st.secure_boot ? "on" : "off");
    if (!otpread_bootkeys(&otp)) {
        shell_printf(sh, "boot key slots in OTP: unreadable\n"
                         "NO VERDICT: the boot keys can't be read from here\n");
        return;
    }
    unsigned free_slots = 0;
    for (unsigned s = 0; s < BOOTKEY_SLOTS; s++) {
        bool blank = bootkey_slot_blank(&otp, s);
        bool marked_valid = otp.valid >> s & 1u, marked_invalid = otp.invalid >> s & 1u;
        shell_printf(sh, "boot key slot %u: ", s);
        if (blank && !marked_valid && !marked_invalid) {
            free_slots++;
            shell_printf(sh, "blank\n");
            continue;
        }
        if (blank)
            shell_printf(sh, "(blank)");
        else
            print_hash(sh, otp.slot[s]);
        shell_printf(sh, "  %s%s\n", marked_invalid ? "marked invalid: never accepted"
                                     : marked_valid ? "valid" : "not marked valid",
                     statecheck_dev_key(otp.slot[s]) ? " (a PUBLIC development key: anyone can sign with it)" : "");
    }
    shell_printf(sh, "%u of %u slots blank: each can take one more key, once\n", free_slots, BOOTKEY_SLOTS);

    if (!signed_image) {
        if (kind == BOOTKEY_IMAGE_UNSIGNED)
            shell_printf(sh, "NO MATCH: %s\n", st.secure_boot
                             ? "(unexpected: secure boot is on and this firmware is running)"
                             : "with secure boot on, this firmware would not start");
        else
            shell_printf(sh, "NO VERDICT: this firmware's key couldn't be determined\n");
        return;
    }
    int slot;
    switch (bootkey_compare(&otp, hash, &slot)) {
    case BOOTKEY_MATCH:
        shell_printf(sh, "MATCH: slot %d holds the hash of this firmware's key and is valid. "
                         "This compares keys only:\nthe signature itself isn't checked here "
                         "(`picotool info -a` on the image says `signature: verified`)\n", slot);
        break;
    case BOOTKEY_MATCH_NOT_VALID:
        shell_printf(sh, "NOT YET: slot %d holds this firmware's key but isn't marked valid. "
                         "With secure boot on, this firmware would not start\n", slot);
        break;
    case BOOTKEY_MATCH_INVALIDATED:
        shell_printf(sh, "NO MATCH: slot %d holds this firmware's key but is marked invalid. "
                         "With secure boot on, this firmware would not start\n", slot);
        break;
    default:
        shell_printf(sh, "NO MATCH: no boot key slot holds this firmware's key. With secure boot "
                         "on, this firmware would not start\n");
    }
}

// The clock for `jobs` (shell.h; shell_core.c has a weak default for host tests).
uint64_t shell_now_us(void) {
    return time_us_64();
}

static void cmd_help(shell_t *sh) {
    shell_printf(sh, "help              this list\n");
    shell_printf(sh, "uptime [history]  time since boot, and why it last reset; recorded boots\n");
    shell_printf(sh, "time <line>       run a command line and say how long it took\n");
    shell_printf(sh, "load              how busy the two cores are, and the main loop's pass time\n");
    shell_printf(sh, "<command> &       run a command in the background (its output held)\n");
    shell_printf(sh, "jobs [-o %%<n>]    background jobs [show one's held output now]\n");
    shell_printf(sh, "kill <id>|%%<n>    stop a program or script ('ps'), or a background job\n");
    shell_printf(sh, "fg [%%<n>]         bring a job to the foreground (Ctrl-Z stops one)\n");
    shell_printf(sh, "bg [%%<n>]         let a stopped job run on in the background\n");
#if SOS_HAVE_FILES
    shell_printf(sh, "cron [status]     scheduled tasks, and what runs now (man cron)\n");
#endif
    shell_printf(sh, "temp              chip temperature, lowest and highest since boot\n");
    shell_printf(sh, "temp cal          chip temperature calibration\n");
    shell_printf(sh, "power             supply voltage (VSYS) and USB power\n");
    shell_printf(sh, "clocks            what the chip, its memories, the card and Wi-Fi run at\n");
    shell_printf(sh, "clocks <name> <MHz>|default  set one, saved (man clocks)\n");
    shell_printf(sh, "version           firmware commit, board serial, chip revision, secure boot\n");
    shell_printf(sh, "timectl [sync]    date and time (UTC) / set clock and RTC from NTS\n");
    shell_printf(sh, "timectl auto|server  periodic sync / NTS server settings\n");
    shell_printf(sh, "timectl cal [ppm] RTC calibration: how fast the RTC runs\n");
    shell_printf(sh, "nts [ke]          NTS status / key exchange (development)\n");
    shell_printf(sh, "nts query         authenticated NTS time query; reports the offset (root)\n");
#if SOS_HAVE_FILES
    shell_printf(sh, "tls roots         trusted root certificates (built-in and SD card)\n");
#else
    shell_printf(sh, "tls roots         trusted root certificates (built-in)\n");
#endif
    shell_printf(sh, "free, uname -a    memory and system as on Linux (details: mem, version)\n");
    shell_printf(sh, "date [+<format>]  the date and time (timectl sets them)\n");
    shell_printf(sh, "sleep <seconds>   wait; Ctrl-C ends it\n");
    shell_printf(sh, "mem               heap (by feature) and stack usage\n");
    shell_printf(sh, "net               Wi-Fi and IP status\n");
    shell_printf(sh, "ping [-c <n>] <host>  is the host reachable? n echo requests, default 4 (Ctrl-C stops)\n");
    shell_printf(sh, "ssh               SSH server status\n");
    sshc_help(sh);
#if SOS_HAVE_FILES
    sftpc_help(sh);
#endif
    shell_printf(sh, "who               who is logged in, and who is in the chat\n");
    shell_printf(sh, "wall <message>    send a message to every other shell\n");
    shell_printf(sh, "chat              talk with the others in the chat room (Ctrl-D leaves)\n");
    shell_printf(sh, "logger [-p <level>] <message>  add a line to the log\n");
    shell_printf(sh, "log               log levels\n");
    shell_printf(sh, "config            show the configuration\n");
    shell_printf(sh, "glitch            glitch detector setting, state and resets\n");
    shell_printf(sh, "health            self-checks: the latest result of each\n");
    shell_printf(sh, "rootsecret        the root secret that stored keys are derived from\n");
    shell_printf(sh, "bootkey           would this firmware start with secure boot on? (its key vs OTP)\n");
#ifdef SOS_PERMANENT_COMMANDS
    if (shell_is_console(sh))
        shell_printf(sh, "bootkey add|revoke <slot>  trust another boot key, or no longer one: for good\n"
                         "secure [plan]     make this a secured board, for good (plan: what it would do)\n");
#endif
#if SOS_HAVE_SLOTS
    shell_printf(sh, "update            the two firmware slots, and what is in them\n");
#endif
    shell_printf(sh, "user [list]       the users and their uids\n");
    shell_printf(sh, "group [list]      the groups and their members\n");
    shell_printf(sh, "id [<user>]       uid, gid and groups of you, or of a user\n");
    shell_printf(sh, "whoami, groups    your name; your groups, or a user's\n");
    shell_printf(sh, "key [list]        trusted SSH public keys, and whom each is for\n");
    console_help(sh);
    shell_printf(sh, "wifi              Wi-Fi networks and state\n");
    shell_printf(sh, "wifi scan         the access points around: channel, signal, address, network\n");
    shell_printf(sh, "wifi stats [chip] signal, noise, packet and pool counters [and the chip's]\n");
#if SOS_HAVE_FILES
    shell_printf(sh, "sd [info]         SD card status ('clocks sd': its clock)\n");
    files_help(sh);
    gzip_help(sh);
#if !SOS_HAVE_PROGRAMS_ONLY
    tar_help(sh);
    unzip_help(sh);
#endif
    pkg_help(sh);
#endif
#if SOS_HAVE_HTTPD
    httpd_help(sh);
#endif
    fw_help(sh);
    route_help(sh);
#if SOS_HAVE_WIREGUARD
    wg_help(sh);
#endif
#if SOS_HAVE_FILES
#if !SOS_HAVE_PROGRAMS_ONLY
    shell_printf(sh, "edit <file>       full-screen text editor (Ctrl-S saves, Ctrl-Q quits)\n");
#endif
    shell_printf(sh, "more <file>       read a file a screen at a time (q quits, h lists the keys)\n");
#endif
    shell_printf(sh, "<command> | more  read any command's output the same way (help | more)\n");
#if !SOS_HAVE_PROGRAMS_ONLY
    shell_printf(sh, "watch [-n <s>] <line>  run a line every 2 s (or <s>), full screen (q quits)\n");
#endif
    shell_printf(sh, "<command> | grep [-vinq] <text>  only the lines with the text\n");
    shell_printf(sh, "<command> | head|tail [-n <n>]  the first / last n lines (10); | wc counts\n");
#if SOS_HAVE_FILES
    shell_printf(sh, "grep|head|tail|wc ... <file>...  the same over files (tail reads only ends)\n");
    shell_printf(sh, "tail -f [-n <n>] <file>  the last lines, then what is added (Ctrl-C stops)\n");
    shell_printf(sh, "<command> | tee [-a] <file>  also write the output to a file (-a appends)\n");
#endif
    shell_printf(sh, "                  stages chain: help | grep file | tail 5 | more\n");
#if SOS_HAVE_FILES
    shell_printf(sh, "* and ? in a path   the names that match: cat /sys/log/*.log (man intro)\n");
#if SOS_HAVE_PROGRAMS_ONLY
    shell_printf(sh, "man install       fetch the manual's pages ('man', a program, shows them)\n");
#else
    shell_printf(sh, "man [<topic>]     the manual: list pages or read one (man install fetches them)\n");
#endif
#endif
#if SOS_HAVE_LUA && SOS_HAVE_FILES
    shell_printf(sh, "lua <file> [<arg>...] | lua -e <code>  run a Lua script (on core 1; Ctrl-C stops)\n");
#elif SOS_HAVE_LUA
    shell_printf(sh, "lua -e <code>     run Lua code (on core 1; Ctrl-C stops)\n");
#endif
#if SOS_HAVE_LUA
    shell_printf(sh, "lua               interactive Lua prompt (Ctrl-D or exit leaves)\n");
#endif
#if SOS_HAVE_NATIVE
    shell_printf(sh, "native [-m <size>] <file> [<arg>...]  run a compiled program (on core 1)\n");
    shell_printf(sh, "make [-n] [-B] [-f <file>] [<target>...]  run a Makefile's commands where files are out of date\n");
    shell_printf(sh, "secret add <name> <host>:<port>... | list | remove <name>  passwords that programs log in with\n");
#endif
#if SOS_HAVE_PYTHON
    shell_printf(sh, "python <file> [<arg>...] | python -e <code>  run a Python script (on core 1)\n");
    shell_printf(sh, "python            interactive Python prompt (Ctrl-D or exit leaves)\n");
#endif
#if SOS_HAVE_LUA && SOS_HAVE_FILES
    shell_printf(sh, "lua -b <file> [<arg>...]  run a script in the background (output to the log)\n");
#endif
    shell_printf(sh, "ps                what runs on core 1, and whose it is\n");
#if !SOS_HAVE_PROGRAMS_ONLY
    shell_printf(sh, "http get|head <url>, http post <url> <text>  HTTPS request (testing)\n");
#endif
#if SOS_HAVE_FILES
    shell_printf(sh, "fetch [-f] <url> [<file>]  download to a file (Ctrl-C stops); - for a pipe\n");
#else
    shell_printf(sh, "fetch <url> -     download into a pipe (Ctrl-C stops)\n");
#endif
    if (shell_is_root(sh)) {
        if (shell_is_console(sh)) {         // what stays on the console, even for a root shell
            shell_printf(sh, "setup             guided configuration\n");
            shell_printf(sh, "passwd            set or change the console password\n");
        }
        shell_printf(sh, "dmesg [-f <fac>]  system log, or one facility's (kern auth daemon user); -T: dates\n");
        shell_printf(sh, "dmesg -w [-f <fac>]  the last 10 lines, then new ones as they come\n");
        shell_printf(sh, "glitch watch|on <0-3>, glitch off|default  glitch detector: log triggers / reset on them (default: on 3)\n");
#if SOS_HAVE_FILES
        shell_printf(sh, "log console|history|file <level>  set log levels (until reboot)\n");
        shell_printf(sh, "log rotate [every <N>d|at <HH:MM>]  rotate the log files now / when\n");
#else
        shell_printf(sh, "log console|history <level>  set log levels (until reboot)\n");
#endif
        shell_printf(sh, "timectl sync sntp one unauthenticated SNTP sync (" SOS_NTP_SERVER ")\n");
        shell_printf(sh, "nts ke <host>     key exchange with another server (development)\n");
        shell_printf(sh, "wifi set|connect  change the first network / reconnect\n");
        shell_printf(sh, "wifi add|remove <n>|prefer <n>  more networks: the first in reach is used\n");
        shell_printf(sh, "wifi power on|off Wi-Fi power saving (default off)\n");
        shell_printf(sh, "wifi retries <n>|default  tries of a frame by the Wi-Fi chip (default 15)\n");
        shell_printf(sh, "wifi mac [<address>|default]  the MAC address: show, or use another (after reboot)\n");
        shell_printf(sh, "wifi country <XX>|worldwide  radio rules to follow, e.g. US (after reboot)\n");
        shell_printf(sh, "wifi keepalive on|off  testing: stop announcing the address (until reboot)\n");
        shell_printf(sh, "wifi iovar <name> [<value>]  debugging: read or set a Wi-Fi chip variable\n");
        shell_printf(sh, "user add|del <name>  add a user (uids from 1000) / remove it and its keys\n");
        shell_printf(sh, "group add|del <name>  add a group / remove it (its files keep the gid)\n");
        shell_printf(sh, "group join|leave <group> <user>...  add users to a group / take them out\n");
        shell_printf(sh, "key add <users> [line]  trust a public key for users (root,alice)\n");
        shell_printf(sh, "key del <n> [user]  stop trusting key n, or only for one user (+sudo: its mark)\n");
        shell_printf(sh, "hostname <name>   set the hostname\n");
        shell_printf(sh, "timectl auto <h>|off sync the clock from NTS every h hours (default off)\n");
        shell_printf(sh, "timectl server <name>|default  set the NTS server\n");
#if SOS_HAVE_FILES
        shell_printf(sh, "tls roots approve|forget  trust /certs/roots.pem for TLS / stop\n");
        shell_printf(sh, "tls roots add <host>  find, check and trust a server's root\n");
#endif
        shell_printf(sh, "pin [<n> [in [up|down|none] | out 0|1 | toggle | watch]]  read and set GPIO pins\n");
        if (shell_is_console(sh))
            shell_printf(sh, "config reset      erase the configuration\n");
        shell_printf(sh, "crash fault|stack|panic|hang  testing: stop the firmware that way\n");
#if SOS_HAVE_FILES
        shell_printf(sh, "sd format [plain] [erase] [inodes <KB>]  format the SD card as ext4:\n");
        shell_printf(sh, "                  encrypted unless plain, showing the card's key once,\n");
        shell_printf(sh, "                  to store offline; erase: old data goes first;\n");
        shell_printf(sh, "                  one inode (file) per <KB> of card\n");
        shell_printf(sh, "                  (%u to %u, default %lu)\n", EXT4_INODE_RATIO_MIN_KB,
                     EXT4_INODE_RATIO_MAX_KB,
                     (unsigned long)(ext4_format_default.bytes_per_inode >> 10));
        shell_printf(sh, "sd unmount        unmount the card, to remove it\n");
        shell_printf(sh, "sd mount          mount it again after sd unmount\n");
        shell_printf(sh, "sd check [force]  check the unmounted card's file system (mounted: its state)\n");
        shell_printf(sh, "sd group mode|size|age|blocks <value>  how writes share a commit "
                         "(sd group: shows)\n");
        shell_printf(sh, "sd test [KB [keep]]  write/read benchmark (everything else waits)\n");
#endif
        shell_printf(sh, "health run [<name>]|full  run the self-checks now (full: the slow ones too)\n");
#ifdef SOS_TEST_COMMANDS
        shell_printf(sh, "load polls [reset]  measurement tool (test builds): the main loop's "
                         "time per section\n");
        shell_printf(sh, "health trng-dump [<n>]  measurement tool (test builds): raw TRNG samples, "
                         "never used for a key\n");
#ifdef SOS_PSRAM_TEST
        shell_printf(sh, "psram [test m1|m2|m3|m4|all | load stream|chase|off]  PSRAM measurements "
                         "(test builds)\n");
#endif
#ifdef SOS_SAMPLER
        shell_printf(sh, "sample [<us> [<count>]|dump|off]  measurement tool (test builds): where both "
                         "cores are, by a timer\n");
#endif
#endif
    }
    shell_printf(sh, "clear             clear the screen and its scrollback (Ctrl-L: the screen)\n");
    shell_printf(sh, "logout            end this session (also Ctrl-D)\n");
#if SOS_HAVE_FILES
    shell_printf(sh, "sync              write what the card still holds back\n");
#endif
    shell_printf(sh, "poweroff          unmount the card: safe to cut power (--halt, console: "
                     "and stop) (root)\n");
    shell_printf(sh, "reboot            restart the device (root)\n");
#if SOS_HAVE_FILES
    shell_apps_help(sh);                // the scripts in the caller's bin and /var/bin it may run
#endif
}

// `load: core 0 12 % 9 % 7 %, core 1 0 % 0 % 3 % (1, 5, 15 min)`: uptime's second line.
static void load_line(shell_t *sh) {
    const load_t *l = &sos_load;
    shell_printf(sh, "load: core 0 %u %% %u %% %u %%, core 1 %u %% %u %% %u %% (1, 5, 15 min)\n",
                 load_percent(l->core0[0]), load_percent(l->core0[1]), load_percent(l->core0[2]),
                 load_percent(l->core1[0]), load_percent(l->core1[1]), load_percent(l->core1[2]));
}

// `load`: the two cores' busy fractions and the passes' work time (core/load.h).
static void cmd_load(shell_t *sh) {
    const load_t *l = &sos_load;
    shell_printf(sh, "core 0:  %3u %% %3u %% %3u %%   (1, 5, 15 min)\n", load_percent(l->core0[0]),
                 load_percent(l->core0[1]), load_percent(l->core0[2]));
    const char *task = core1_running() ? core1_task_name() : NULL;
    shell_printf(sh, "core 1:  %3u %% %3u %% %3u %%   (%s%s)\n", load_percent(l->core1[0]),
                 load_percent(l->core1[1]), load_percent(l->core1[2]), task ? task : "idle",
                 task ? " running" : "");
    uint32_t last_avg = load_minute_avg_us(&l->last), cur_avg = load_minute_avg_us(&l->cur);
    if (l->last.passes)
        shell_printf(sh, "pass:    %lu.%lu ms avg, %lu ms max, %lu passes (last minute); ",
                     (unsigned long)(last_avg / 1000), (unsigned long)(last_avg / 100 % 10),
                     (unsigned long)(l->last.max_us / 1000), (unsigned long)l->last.passes);
    else
        shell_printf(sh, "pass:    no complete minute yet; ");
    shell_printf(sh, "now %lu.%lu ms avg, %lu ms max\n", (unsigned long)(cur_avg / 1000),
                 (unsigned long)(cur_avg / 100 % 10), (unsigned long)(l->cur.max_us / 1000));
}

#ifdef SOS_TEST_COMMANDS
// `load polls` (test builds): where the main loop's passes spend their work time, section by
// section, since boot or `load polls reset` (core/polltime.h). Times in microseconds; "slow" counts
// a section's runs of 1 ms or more; "longest" is each section's part of the longest pass.
static void cmd_load_polls(shell_t *sh) {
    const polltime_t *p = &sos_polltime;
    uint64_t now = time_us_64();
    if (!p->passes) {
        shell_printf(sh, "no pass counted yet\n");
        return;
    }
    uint64_t avg10 = p->work_us * 10 / p->passes;          // tenths of a microsecond
    shell_printf(sh, "%lu s, %lu passes: work %lu.%lu us avg, %lu us max (%lu s ago)\n",
                 (unsigned long)((now - p->since_us) / 1000000u), (unsigned long)p->passes,
                 (unsigned long)(avg10 / 10), (unsigned long)(avg10 % 10),
                 (unsigned long)p->max_pass_us,
                 (unsigned long)((now - p->worst_at_us) / 1000000u));
    if (p->sleeps) {
        uint64_t s10 = p->sleep_us * 10 / p->sleeps;
        shell_printf(sh, "between passes: %lu.%lu us avg, %lu us max, %lu gaps\n",
                     (unsigned long)(s10 / 10), (unsigned long)(s10 % 10),
                     (unsigned long)p->sleep_max_us, (unsigned long)p->sleeps);
    }
    shell_printf(sh, "card: %lu calls, %lu ms, longest %lu us; in the longest pass %lu calls, "
                     "%lu us, longest %lu us\n",
                 (unsigned long)p->card.calls, (unsigned long)(p->card.total_us / 1000u),
                 (unsigned long)p->card.max_us, (unsigned long)p->worst_card.calls,
                 (unsigned long)p->worst_card.total_us, (unsigned long)p->worst_card.max_us);
    // What ended each sleep (core/loopwake.h): work ready, a wake, a due time, or the cap.
    const loopwake_stats_t *w = loop_stats();
    shell_printf(sh, "sleeps: %lu passes: %lu ready, %lu woken, %lu due, %lu cap; %lu waits; "
                     "longest awake run %lu; core 1 wakes %lu, for files %lu\n",
                 (unsigned long)w->passes, (unsigned long)w->by_due_now,
                 (unsigned long)w->by_wake, (unsigned long)w->by_due, (unsigned long)w->by_cap,
                 (unsigned long)w->waits, (unsigned long)w->awake_run_max,
                 (unsigned long)w->wakes[__builtin_ctz(WAKE_CORE1)], (unsigned long)w->wakes[__builtin_ctz(WAKE_FILE_CALL)]);
    // Passes that took each class's bit: SSH summed over the slots.
    uint32_t ssh_in = 0, ssh_room = 0;
    for (unsigned i = 0; i < WAKE_SSH_SLOTS; i++) {
        ssh_in += w->wakes[__builtin_ctz(WAKE_SSH_IN(i))];
        ssh_room += w->wakes[__builtin_ctz(WAKE_SSH_ROOM(i))];
    }
    shell_printf(sh, "wakes: console %lu, console room %lu, ssh %lu, ssh room %lu, sftp %lu, ssh before login %lu "
                     "(%lu held to the gap), web %lu, net %lu, loop %lu; steps that gave way to typing "
                     "%lu\n",
                 (unsigned long)w->wakes[__builtin_ctz(WAKE_CONSOLE)],
                 (unsigned long)w->wakes[__builtin_ctz(WAKE_CONSOLE_ROOM)], (unsigned long)ssh_in,
                 (unsigned long)ssh_room, (unsigned long)w->wakes[__builtin_ctz(WAKE_SSH_SFTP)],
                 (unsigned long)w->wakes[__builtin_ctz(WAKE_SSH_PRE)],
                 (unsigned long)w->gap_holds, (unsigned long)w->wakes[__builtin_ctz(WAKE_HTTPD)],
                 (unsigned long)w->wakes[__builtin_ctz(WAKE_NET)],
                 (unsigned long)w->wakes[__builtin_ctz(WAKE_LOOP)], (unsigned long)w->gave_way);
    shell_printf(sh, "%-13s %9s %9s %9s %7s %7s %9s\n", "section", "runs", "avg us", "max us",
                 "slow", "share", "longest");
    for (unsigned i = 0; i < p->count; i++) {
        const polltime_section_t *c = &p->sec[i];
        uint64_t a10 = c->runs ? c->total_us * 10 / c->runs : 0;
        uint64_t share = p->work_us ? c->total_us * 1000 / p->work_us : 0;   // tenths of a %
        char avg[16], pct[12];
        snprintf(avg, sizeof(avg), "%lu.%lu", (unsigned long)(a10 / 10),
                 (unsigned long)(a10 % 10));
        snprintf(pct, sizeof(pct), "%lu.%lu%%", (unsigned long)(share / 10),
                 (unsigned long)(share % 10));
        shell_printf(sh, "%-13s %9lu %9s %9lu %7lu %7s %9lu\n", c->name, (unsigned long)c->runs,
                     avg, (unsigned long)c->max_us, (unsigned long)c->slow, pct,
                     (unsigned long)p->worst_us[i]);
    }
    // A program's calls (core 1's), part of the sections above: what one look at one takes.
    bool head = false;
    for (unsigned i = 0; i < p->calls; i++) {
        const polltime_call_t *c = &p->call[i];
        if (!c->looks)
            continue;
        if (!head)
            shell_printf(sh, "%-13s %9s %9s %9s %9s %7s %9s\n", "call", "answered", "looks", "avg us", "max us",
                         "slow", "total ms");
        head = true;
        uint64_t a10 = c->total_us * 10 / c->looks;
        char avg[16];
        snprintf(avg, sizeof(avg), "%lu.%lu", (unsigned long)(a10 / 10), (unsigned long)(a10 % 10));
        shell_printf(sh, "%-13s %9lu %9lu %9s %9lu %7lu %9lu\n", c->name, (unsigned long)c->answered,
                     (unsigned long)c->looks, avg, (unsigned long)c->max_us, (unsigned long)c->slow,
                     (unsigned long)(c->total_us / 1000u));
    }
}
#endif

static void cmd_uptime(shell_t *sh) {
    uint64_t s = to_us_since_boot(get_absolute_time()) / 1000000;
    // The reason (core/resetwhy.h); a fault's record gets a line of its own (it's long).
    bool fault = resetwhy() == RESETWHY_FAULT || resetwhy() == RESETWHY_STACK_SMASH;
    shell_printf(sh, "up %llud %02llu:%02llu:%02llu (last reset: %s)\n",
                 s / 86400, (s / 3600) % 24, (s / 60) % 60, s % 60,
                 fault ? resetwhy_name(resetwhy()) : resetwhy_text());
    load_line(sh);
    if (fault)
        shell_printf(sh, "last reset: %s\n", resetwhy_text());
    // Each flash write stops everything else for as long as it takes (core/flashop.h).
    flashop_stats_t f = flashop_stats();
    if (f.count)
        shell_printf(sh, "flash writes: %lu, interrupts off %lu.%lu ms for the last, %lu.%lu ms "
                         "for the longest\n",
                     (unsigned long)f.count, (unsigned long)(f.last_us / 1000),
                     (unsigned long)(f.last_us / 100 % 10), (unsigned long)(f.max_us / 1000),
                     (unsigned long)(f.max_us / 100 % 10));
}

// "since boot: lowest ... (... ago), highest ... (... ago), read every 10 s", from a reading's
// stats and its text function (core/sensors.h).
static void print_since_boot(shell_t *sh, const sensors_stats_t *st,
                             void (*format)(char *, size_t, int)) {
    if (!st->count)
        return;
    char lo[SENSORS_TEXT_MAX], hi[SENSORS_TEXT_MAX], lo_age[24], hi_age[24];
    format(lo, sizeof(lo), st->min);
    format(hi, sizeof(hi), st->max);
    sensors_format_age(lo_age, sizeof(lo_age), st->last_s - st->min_s);
    sensors_format_age(hi_age, sizeof(hi_age), st->last_s - st->max_s);
    shell_printf(sh, "since boot: lowest %s (%s ago), highest %s (%s ago), read every %u s\n",
                 lo, lo_age, hi, hi_age, SENSORS_SAMPLE_S);
}

// A temperature difference with its sign: "+1.8 C", "-0.4 C", "0.0 C".
static void format_temp_delta(char *out, size_t size, int tenths) {
    char t[SENSORS_TEXT_MAX];
    sensors_format_temp(t, sizeof(t), tenths);
    snprintf(out, size, "%s%s", tenths > 0 ? "+" : "", t);
}

// `temp cal [off | <degrees>]`: the chip temperature's calibration (a setting, so root's
// to change). <degrees> is what a reference thermometer beside the board reads now; the
// difference from the sensor's own reading is stored and added to every reading after.
static void cmd_temp_cal(shell_t *sh, const char *value) {
    char d[SENSORS_TEXT_MAX + 1], r[SENSORS_TEXT_MAX], ref_t[SENSORS_TEXT_MAX];
    int old = settings()->temp_offset;
    while (*value == ' ')
        value++;
    if (!*value) {
        format_temp_delta(d, sizeof(d), old);
        if (old)
            shell_printf(sh, "chip temperature calibration: %s added to the sensor's reading\n", d);
        else
            shell_printf(sh, "chip temperature calibration: none (uncalibrated)\n");
        return;
    }
    if (!shell_require_root(sh))
        return;
    int ref = 0, raw = 0, offset = 0;
    if (strcmp(value, "off")) {
        if (!sensors_parse_temp(value, &ref)) {
            shell_eprintf(sh, "not changed: give 'off', or what a thermometer beside the board "
                              "reads now, in degrees C\n(e.g. 23.5)\n");
            shell_job_failed(sh);
            return;
        }
        raw = sensors_read_temp_uncalibrated();
        offset = ref - raw;
        sensors_format_temp(r, sizeof(r), raw);
        sensors_format_temp(ref_t, sizeof(ref_t), ref);
        if (offset < -CONFIG_TEMP_OFFSET_MAX || offset > CONFIG_TEMP_OFFSET_MAX) {
            shell_eprintf(sh, "not changed: the sensor reads %s, and %s is more than %d degrees "
                              "from it.\nCheck the reference, and that the board has cooled to "
                              "room temperature.\n", r, ref_t, CONFIG_TEMP_OFFSET_MAX / 10);
            shell_job_failed(sh);
            return;
        }
    }
    if (shell_change_failed(sh, settings_set(temp_offset, (int16_t)offset)))
        return;
    sensors_temp_offset_changed(old);
    format_temp_delta(d, sizeof(d), offset);
    if (!offset && !strcmp(value, "off")) {
        shell_log_change(sh, "config: chip temperature calibration off");
        shell_printf(sh, "chip temperature calibration: none (uncalibrated)\n");
        return;
    }
    shell_log_change(sh, "config: chip temperature calibration %s (sensor %s, "
                                           "reference %s)", d, r, ref_t);
    shell_printf(sh, "the sensor reads %s and the reference %s: %s is now added to every "
                     "reading\n", r, ref_t, d);
}

// `temp`: the chip's temperature now, and the lowest and highest since boot (core/sensors.h).
static void cmd_temp(shell_t *sh, char *args) {
    if (args) {
        if (!strncmp(args, "cal", 3) && (args[3] == ' ' || !args[3]))
            cmd_temp_cal(sh, args + 3);
        else {
            shell_eprintf(sh, "usage: temp [cal [off | <degrees>]]\n");
            shell_job_misused(sh);
        }
        return;
    }
    char t[SENSORS_TEXT_MAX], d[SENSORS_TEXT_MAX + 1];
    sensors_format_temp(t, sizeof(t), sensors_read_temp());
    shell_printf(sh, "chip temperature: %s\n", t);
    print_since_boot(sh, sensors_temp_stats(), sensors_format_temp);
    shell_printf(sh, "This is the chip's temperature, not the room's (warmer than the air, more "
                     "under Wi-Fi load).\n");
    int offset = settings()->temp_offset;
    format_temp_delta(d, sizeof(d), offset);
    if (offset)
        shell_printf(sh, "Calibrated (`temp cal`): %s added to the sensor's reading.\n", d);
    else
        shell_printf(sh, "Uncalibrated: a few degrees off, good for change over time on this "
                         "board (`temp cal`).\n");
}

// `power`: the supply voltage (VSYS) now, the lowest and highest since boot, and USB power.
static void cmd_power(shell_t *sh) {
    int mv = sensors_read_vsys();
    if (mv == SENSORS_NONE) {
        shell_printf(sh, board_radio_ok() ? "this board has no supply voltage reading\n"
                         : "no supply voltage reading: the Wi-Fi chip didn't start at boot, and "
                           "it switches the reading in\n");
        return;
    }
    char v[SENSORS_TEXT_MAX];
    sensors_format_mv(v, sizeof(v), mv);
    int usb = sensors_usb_power();
    shell_printf(sh, "supply (VSYS): %s, %s\n", v,
                 usb > 0 ? "USB power present" : usb == 0 ? "no USB power" : "USB power unknown");
    print_since_boot(sh, sensors_vsys_stats(), sensors_format_mv);
    // One line a call: shell_printf() formats at most 255 bytes (#650).
    shell_printf(sh, "VSYS is the board's input: USB power through a diode (about 0.35 V below it), "
                     "or what feeds\n");
    shell_printf(sh, "the VSYS pin. Within a few percent; a reading taken during a Wi-Fi "
                     "transmission shows\n");
    shell_printf(sh, "its dip (about 0.13 V on USB), so the lowest can be a brief one.\n");
}

static void cmd_mem(shell_t *sh) {
    heap_info_t h = heap_info();
    // "top": how far up the heap reaches now (mallinfo's arena), holes included; it falls again
    // when the top is freed, so it isn't a high-water mark (#687).
    shell_printf(sh, "heap:  %u in use, %u top, %u total\n",
                 (unsigned)h.used, (unsigned)h.arena, (unsigned)h.total);
    // Free memory can lie in holes below the top: one request gets at most the largest block.
    shell_printf(sh, "       largest free block %u (%u above the top)\n",
                 (unsigned)heap_largest_free(), (unsigned)(h.total > h.arena ? h.total - h.arena : 0));
    // The PSRAM pool (docs/design/psram.md §4.4), on a board with one: its figures, and the large
    // ("bulk") requests it couldn't meet, which went to SRAM.
    bool ps = heap_pool_ready(HEAP_POOL_PSRAM);
    if (ps) {
        heap_pool_info_t p = heap_pool_info(HEAP_POOL_PSRAM);
        shell_printf(sh, "psram: %u in use, %u total, largest request it surely meets %u; %u bulk "
                     "requests went to SRAM\n", (unsigned)p.used, (unsigned)p.total,
                     (unsigned)p.largest, (unsigned)heap_bulk_fallbacks());
        shell_printf(sh, "  %-8s %7s %8s\n", "", "sram", "psram");
    }
    // What each feature holds. "other" is the rest of what's in use: the SDK, the SD card and
    // Wi-Fi drivers, and malloc's own bookkeeping per block (the tags count usable bytes only).
    size_t tagged = 0;
    for (int t = 0; t < HEAP_TAGS; t++) {
        size_t sram = heap_tag_used_in((heap_tag_t)t, HEAP_POOL_SRAM);
        tagged += sram;                                                 // "other" is SRAM's
        if (!heap_tag_built((heap_tag_t)t))
            continue;
        const char *name = heap_tag_name((heap_tag_t)t);
        unsigned peak = (unsigned)heap_tag_peak((heap_tag_t)t);
        if (ps)
            shell_printf(sh, "  %-8s %7u %8u, %u peak\n", name, (unsigned)sram,
                         (unsigned)heap_tag_used_in((heap_tag_t)t, HEAP_POOL_PSRAM), peak);
        else
            shell_printf(sh, "  %-8s %7u, %u peak\n", name,
                         (unsigned)heap_tag_used((heap_tag_t)t), peak);
    }
    shell_printf(sh, "  %-8s %7u\n", "other", (unsigned)(h.used > tagged ? h.used - tagged : 0));
    if (!board_radio_ok()) {
        shell_printf(sh, "lwip:  not started (the Wi-Fi chip didn't start)\n");
    } else {
        cyw43_arch_lwip_begin();
        struct stats_mem net = lwip_stats.mem;
        cyw43_arch_lwip_end();
        // lwIP's heap only (MEM_SIZE); its packet and connection pools are in `wifi stats`.
        shell_printf(sh, "lwip:  %u in use, %u peak, %u total (lwIP's own heap, not part of the "
                         "above; its pools: wifi stats)\n",
                     (unsigned)net.used, (unsigned)net.max, (unsigned)net.avail);
    }
    shell_printf(sh, "stack: %u peak of %u bytes\n",
                 (unsigned)stackmon_peak(), (unsigned)stackmon_size());
#ifdef SOS_STACK_TRACE
    stack_trace_info_t st = stack_trace_info(STACK_TRACE_ANY);
    if (st.depth)
        shell_printf(sh, "trace: %u deepest instrumented, %u calls (mem stack trace)\n",
                     (unsigned)st.depth, (unsigned)st.frames);
#endif
    core1_stack_use_t c1 = core1_stack_use();
    if (c1.peak) {
        shell_printf(sh, "core1: %u peak of %u bytes of core 1 stack", (unsigned)c1.peak, (unsigned)c1.size);
        if (c1.place_size)
            shell_printf(sh, ", %u of %u in a program's place", (unsigned)c1.place_peak, (unsigned)c1.place_size);
        shell_printf(sh, " (last task: %s%s)\n", c1.kind, core1_up() ? "" : ", parked: the stack is given back");
    }
#if SOS_HAVE_LUA || SOS_HAVE_PYTHON
    size_t own_size, own = script_host_stack_peak(&own_size);
    if (own)
        shell_printf(sh, "script: %u peak of %u bytes of the last script's own stack\n", (unsigned)own, (unsigned)own_size);
#endif
#ifdef SOS_TEST_COMMANDS
#if SOS_HAVE_LUA && LUA_ARENA
    if (script_host_float_peak())
        shell_printf(sh, "float: %u peak of the %u bytes float conversions have on core 1\n",
                     (unsigned)script_host_float_peak(), (unsigned)lua_fp_size());
#endif
    if (memhold_count_in(HEAP_POOL_SRAM))
        shell_printf(sh, "held:  %u in %d blocks by 'mem hold' (counted in other above)\n",
                     (unsigned)memhold_bytes_in(HEAP_POOL_SRAM), memhold_count_in(HEAP_POOL_SRAM));
    if (memhold_count_in(HEAP_POOL_PSRAM))
        shell_printf(sh, "held:  %u of PSRAM in %d blocks by 'mem hold psram' (in health's psram "
                     "column)\n", (unsigned)memhold_bytes_in(HEAP_POOL_PSRAM),
                     memhold_count_in(HEAP_POOL_PSRAM));
    // Limits changed by `mem limit`, so a measurement's output records what it ran under.
    for (unsigned i = 0; i < MEMLIMIT_COUNT; i++)
        if (memlimit_changed((memlimit_t)i)) {
            const memlimit_info_t *in = memlimit_info((memlimit_t)i);
            shell_printf(sh, "limit: %s %u %s (test; default %u)\n", in->name,
                         (unsigned)memlimit_get((memlimit_t)i), in->unit,
                         (unsigned)memlimit_default_for((memlimit_t)i, heap_pool_ready(HEAP_POOL_PSRAM)));
        }
#endif
}

#ifdef SOS_TEST_COMMANDS
// `mem hold ...` and `mem release`, test builds only (core/memhold.h, issue #188): take heap
// memory and keep it, to make the out-of-memory paths happen.
// No C library float parsing: newlib's is core 1's (Lua), core/decimal.h (#512).
static bool kb_upto(const char *s, uint32_t max_kb, size_t *bytes) {
    uint32_t milli;
    if (!decimal_milli(s, max_kb * 1000, &milli))   // 0 to max_kb KB, up to 3 decimals
        return false;
    *bytes = (size_t)((uint64_t)milli * 1024 / 1000);
    return true;
}

static bool kb_arg(const char *s, size_t *bytes) {
    return kb_upto(s, 1024, bytes);
}

static void mem_held_summary(shell_t *sh) {
    shell_printf(sh, "held %u bytes in %d blocks; %u bytes of the heap unallocated, "
                     "largest block that fits: %u\n",
                 (unsigned)memhold_bytes_in(HEAP_POOL_SRAM), memhold_count_in(HEAP_POOL_SRAM),
                 (unsigned)heap_free(), (unsigned)memhold_largest());
}

static void mem_psram_summary(shell_t *sh) {
    heap_pool_info_t p = heap_pool_info(HEAP_POOL_PSRAM);
    shell_printf(sh, "held %u bytes of PSRAM in %d blocks; the pool has %u free, largest request "
                     "it surely meets: %u\n", (unsigned)memhold_bytes_in(HEAP_POOL_PSRAM),
                 memhold_count_in(HEAP_POOL_PSRAM), (unsigned)p.free, (unsigned)p.largest);
}

// `mem limit [<name> <value> | <name> default | reset]` (docs/design/psram.md §7): in RAM only,
// back to the defaults at the next boot.
static void cmd_mem_limit(shell_t *sh, const char *name, const char *value, const char *extra) {
    const bool psram = heap_pool_ready(HEAP_POOL_PSRAM);
    if (!name) {
        shell_printf(sh, "  %-12s %8s %8s  %s\n", "limit", "now", "default", "range");
        for (unsigned i = 0; i < MEMLIMIT_COUNT; i++) {
            const memlimit_info_t *in = memlimit_info((memlimit_t)i);
            shell_printf(sh, "  %-12s %8u %8u  %u to %u %s%s\n", in->name,
                         (unsigned)memlimit_for((memlimit_t)i, psram),
                         (unsigned)memlimit_default_for((memlimit_t)i, psram),
                         (unsigned)in->min, (unsigned)in->max, in->unit,
                         memlimit_changed((memlimit_t)i) ? " (changed)" : "");
        }
        shell_printf(sh, "In RAM only: a reboot restores the defaults. A script, tar, gzip or "
                         "the editor takes its limit when it starts.\n");
        return;
    }
    if (!strcmp(name, "reset") && !value) {
        memlimit_reset();
        shell_printf(sh, "mem limit: all back to the defaults\n");
        return;
    }
    uint32_t v = 0;
    const memlimit_info_t *in = NULL;
    for (unsigned i = 0; i < MEMLIMIT_COUNT && !in; i++)
        if (!strcmp(memlimit_info((memlimit_t)i)->name, name))
            in = memlimit_info((memlimit_t)i);
    memlimit_parse_t parsed = MEMLIMIT_PARSED;
    if (in && value && !strcmp(value, "default"))
        v = in->def;
    else
        parsed = memlimit_parse(value, &v);
    memlimit_t id = MEMLIMIT_COUNT;
    const char *why = NULL;                             // NULL: the usage
    bool ok = false;
    if (in && !extra && parsed == MEMLIMIT_TOO_LARGE)
        why = "out of range";
    else if (in && !extra && parsed == MEMLIMIT_PARSED)
        ok = memlimit_set(name, v, &id, &why);          // or why: its range or its steps
    if (!ok) {
        if (why)
            shell_eprintf(sh, "mem limit %s: %s (%u to %u %s)\n", name, why, (unsigned)in->min,
                          (unsigned)in->max, in->unit);
        else
            shell_eprintf(sh, "usage: mem limit [<name> <value>[K|M] | <name> default | reset]; "
                              "the names: lua lua-psram tar gzip-window gzip-mem ext4-cache "
                              "ext4-budget edit\n");
        shell_job_misused(sh);
        return;
    }
    shell_printf(sh, "%s: %u %s (default %u), from the next start\n", name,
                 (unsigned)memlimit_for(id, psram), in->unit, (unsigned)memlimit_default_for(id, psram));
}

#ifdef SOS_STACK_TRACE
static void mem_stack_trace_one(shell_t *sh, stack_trace_kind_t kind) {
    const char *name = kind == STACK_TRACE_ANY ? "any" : "thread";
    stack_trace_info_t st = stack_trace_info(kind);
    if (!st.depth) {
        shell_printf(sh, "stack trace, %s: nothing since the last reset\n", name);
        return;
    }
    shell_printf(sh, "stack trace, %s: %u bytes deepest instrumented (paint peak %u); %u calls, "
                     "outermost first%s\n", name, (unsigned)st.depth, (unsigned)stackmon_peak(),
                 (unsigned)st.frames, st.truncated ? ", the innermost missing" : "");
    shell_printf(sh, "  depth function   called from\n");
    stack_trace_frame_t f;
    for (size_t i = 0; stack_trace_frame(kind, i, &f); i++)
        shell_printf(sh, "  %5u 0x%08x 0x%08x\n", (unsigned)f.depth, (unsigned)f.fn,
                     (unsigned)f.site);
}

// `mem stack trace` (core/stackmon.h): the chain at the deepest entry, then at the deepest one
// with no interrupt active. Frozen while printed: these calls are shallower than the peak as a
// rule, but an interrupt landing on them could still be a deepest point, and change it midway.
static void mem_stack_trace(shell_t *sh) {
    stack_trace_freeze(true);
    mem_stack_trace_one(sh, STACK_TRACE_ANY);
    stack_trace_info_t any = stack_trace_info(STACK_TRACE_ANY);
    stack_trace_info_t thread = stack_trace_info(STACK_TRACE_THREAD);
    if (any.depth && any.same && thread.depth == any.depth)
        shell_printf(sh, "stack trace, thread: the same (no interrupt was active at the deepest "
                         "point)\n");
    else
        mem_stack_trace_one(sh, STACK_TRACE_THREAD);
    stack_trace_freeze(false);
    shell_printf(sh, "names: tools/stack-attrib.py <the image's sos.elf> < this output\n");
}
#endif

static void cmd_mem_test(shell_t *sh, char *args) {
    if (!shell_require_root(sh))
        return;
    char *w1 = strtok(args, " "), *w2 = strtok(NULL, " "), *w3 = strtok(NULL, " ");
    char *w4 = strtok(NULL, " ");
    size_t n;
    if (!strcmp(w1, "limit")) {
        cmd_mem_limit(sh, w2, w3, w4);
        return;
    }
    if (!strcmp(w1, "release") && !w2) {
        size_t freed = memhold_release();
        shell_printf(sh, "released %u bytes; %u unallocated, largest block that fits: %u\n",
                     (unsigned)freed, (unsigned)heap_free(), (unsigned)memhold_largest());
        return;
    }
    if (!strcmp(w1, "release") && w2 && !strcmp(w2, "first") && !w4) {
        bool digits = !w3 || (strlen(w3) <= 4 && strspn(w3, "0123456789") == strlen(w3));
        int secs = digits && w3 ? atoi(w3) : 0;
        if (!digits || secs > 3600) {
            shell_eprintf(sh, "mem release first: 0 to 3600 seconds\n");
            shell_job_misused(sh);
            return;
        }
        heap_pool_t pool = memhold_first_pool();     // before it goes
        size_t first = memhold_release_first((unsigned)secs * 1000);
        if (!first)
            shell_printf(sh, "nothing held\n");
        else if (secs)
            shell_printf(sh, "the first block held (%u bytes) is freed in %d s\n", (unsigned)first,
                         secs);
        else if (pool == HEAP_POOL_PSRAM)
            mem_psram_summary(sh);
        else
            mem_held_summary(sh);
        return;
    }
    if (!strcmp(w1, "stack") && w2 && !strcmp(w2, "reset") && !w3) {   // #918
        size_t before = stackmon_repaint();
        shell_printf(sh, "stack: peak was %u of %u bytes; counting again from %u\n",
                     (unsigned)before, (unsigned)stackmon_size(), (unsigned)stackmon_peak());
        return;
    }
#ifdef SOS_STACK_TRACE
    if (!strcmp(w1, "stack") && w2 && !strcmp(w2, "trace") && !w3) {
        mem_stack_trace(sh);
        return;
    }
#endif
    if (!strcmp(w1, "largest") && !w2) {      // heap_largest_free() against a search (#687)
        size_t lists = 0;
        unsigned lo = ~0u, hi = 0, sum = 0;
        for (int i = 0; i < 100; i++) {     // its cost: interrupts land in some calls
            uint64_t t0 = time_us_64();
            lists = heap_largest_free();
            unsigned us = (unsigned)(time_us_64() - t0);
            lo = us < lo ? us : lo;
            hi = us > hi ? us : hi;
            sum += us;
        }
        size_t tried = memhold_largest();
        shell_printf(sh, "largest block: %u from the lists (%u us at least, %u on average, %u at "
                     "most of 100 calls); %u by trying malloc%s\n", (unsigned)lists, lo, sum / 100,
                     hi, (unsigned)tried, lists > tried ? ": MORE THAN MALLOC GIVES" : "");
        return;
    }
    // The PSRAM pool (docs/design/psram.md §9): up to 8 MB, the Plus 2 W's.
    if (!strcmp(w1, "hold") && w2 && !strcmp(w2, "psram")) {
        if (!heap_pool_ready(HEAP_POOL_PSRAM)) {
            shell_eprintf(sh, "mem hold psram: this board has no PSRAM pool\n");
            shell_job_failed(sh);
            return;
        }
        if (w3 && !strcmp(w3, "leave") && kb_upto(w4, 8192, &n) && !strtok(NULL, " ")) {
            memhold_leave_psram(n);
            mem_psram_summary(sh);
            return;
        }
        if (kb_upto(w3, 8192, &n) && n > 0 && !w4) {
            if (!memhold_block_psram(n)) {
                shell_eprintf(sh, "mem hold psram: no block of %u bytes to be had\n",
                              (unsigned)n);
                shell_job_failed(sh);
            }
            mem_psram_summary(sh);
            return;
        }
    }
    if (!strcmp(w1, "hold") && w2 && !strcmp(w2, "leave") && kb_arg(w3, &n) && !w4) {
        memhold_leave(n);
        mem_held_summary(sh);
        return;
    }
    if (!strcmp(w1, "hold") && w2 && !strcmp(w2, "holes") && w3 && kb_arg(w4, &n) && n > 0
        && !strtok(NULL, " ")) {
        int want = atoi(w3);
        if (want < 1 || want > 32) {
            shell_eprintf(sh, "mem hold holes: 1 to 32 holes\n");
            shell_job_misused(sh);
            return;
        }
        int made = memhold_holes(want, n);
        shell_printf(sh, "%d holes of %u bytes\n", made, (unsigned)n);
        mem_held_summary(sh);
        return;
    }
    if (!strcmp(w1, "hold") && kb_arg(w2, &n) && n > 0 && !w3) {
        if (!memhold_block(n)) {
            shell_eprintf(sh, "mem hold: no block of %u bytes to be had\n", (unsigned)n);
            shell_job_failed(sh);
        }
        mem_held_summary(sh);
        return;
    }
    shell_eprintf(sh, "usage: mem hold <KB> | mem hold leave <KB> | mem hold holes <count> <KB> "
                      "| mem hold psram <KB> | mem hold psram leave <KB>\n");
    shell_eprintf(sh, "       mem release [first [<seconds>]] | mem largest | mem stack reset\n");
    shell_eprintf(sh, "       mem limit [<name> <value> | <name> default | reset]\n");
#ifdef SOS_STACK_TRACE
    shell_eprintf(sh, "       mem stack trace\n");
#endif
    shell_job_misused(sh);
}
#endif

// --- log -----------------------------------------------------------------------------------------

// `dmesg [-wT] [-f <facility>]`: the RAM history, all of it or one facility's messages. With -w
// (#715, docs/design/jobs.md §4.1) the last DMESG_FOLLOW_LAST of them, then each new one as it
// comes, until Ctrl-C.
#define DMESG_FOLLOW_LAST 10

typedef struct {
    uint32_t cursor;            // the history entry after the last one shown
    int only;                   // the facility, or -1 for all
    bool dates;                 // -T
} dmesg_follow_t;

// A line as it is, "[   12.345] text", or with -T the date for the seconds since the start.
static void dmesg_show(shell_t *sh, const char *line, bool dates) {
    char *end;
    if (dates && line[0] == '[') {
        unsigned long at = strtoul(line + 1, &end, 10);
        const char *text = strchr(end, ']');
        if (*end == '.' && text) {
            char when[TZSHOW_LEN];
            tzshow((int64_t)time(NULL) - (int64_t)(shell_now_us() / 1000000) + (int64_t)at,
                   TZSHOW_DATE_TIME_SEC, when, sizeof(when));
            shell_printf(sh, "[%s%s\n", when, text);
            return;
        }
    }
    shell_printf(sh, "%s\n", line);
}

static bool dmesg_wanted(int only, int priority) {
    return only < 0 || (priority & SOS_LOG_FACILITY_MASK) == only;
}

// One step: what has come since, as much as the terminal takes; nothing waits between entries.
static bool dmesg_follow_step(shell_t *sh, void *arg, bool cancel) {
    dmesg_follow_t *d = arg;
    if (cancel) {
        heap_release(HEAP_SHELL, d);
        return false;
    }
    char line[LOG_LINE_MAX + 1];
    // Held in the background, it keeps up with the log whatever the room: what it keeps is the
    // newest (jobs.md §3.3), not the first few KB and then a pause.
    bool held = shell_output_held(sh);
    for (int i = 0;; i++) {
        if (i == 16) {                  // more may have come: the next pass, at once
            shell_job_ready(sh);
            break;
        }
        if (!held && !shell_job_room(sh, 2 * (LOG_LINE_MAX + 2) + 1))
            break;
        int priority;
        bool lost;
        if (!log_history_follow(&d->cursor, line, sizeof(line), &priority, &lost)) {
            // Every message logged wakes the loop (WAKE_LOOP, log.c).
            shell_job_wait_event(sh, WAKE_LOOP, shell_now_us() + SHELL_WAIT_MAX_US);
            break;
        }
        if (lost)
            shell_printf(sh, "[dmesg: some messages were overwritten before they were shown]\n");
        if (dmesg_wanted(d->only, priority))
            dmesg_show(sh, line, d->dates);
    }
    return true;
}

static void cmd_dmesg(shell_t *sh, int argc, char **argv) {
    if (!shell_is_root(sh)) {               // the log's lines are root's (permissions.md §10)
        shell_refuse_root(sh, "dmesg");
        return;
    }
    int only = -1;
    bool follow = false, dates = false, ok = true;
    options_t o;
    options_begin(&o, argc, argv, "wTf:");
    for (int c; ok && (c = options_next(&o)) != OPTIONS_END;) {
        if (c == 'w') {
            follow = true;
        } else if (c == 'T') {
            dates = true;
        } else if (c == 'f') {
            only = log_facility_parse(o.value);
            ok = only >= 0;
        } else {
            shell_eprintf(sh, "dmesg: %s\n", o.why);
            ok = false;
        }
    }
    if (!ok || o.at < argc) {
        shell_eprintf(sh, "usage: dmesg [-wT] [-f none|kern|auth|daemon|user]\n");
        shell_job_misused(sh);
        return;
    }
    if (dates && !timesync_clock_set()) {
        shell_eprintf(sh, "dmesg: the clock isn't set: seconds since the start\n");
        dates = false;
    }
    char line[LOG_LINE_MAX + 1];
    uint32_t cursor = 0;
    int priority;
    unsigned skip = 0;
    if (follow) {                           // the last few only: count, then skip the rest
        unsigned n = 0;
        while (log_history_next(&cursor, line, sizeof(line), &priority))
            n += dmesg_wanted(only, priority);
        skip = n > DMESG_FOLLOW_LAST ? n - DMESG_FOLLOW_LAST : 0;
        cursor = 0;
    }
    while (log_history_next(&cursor, line, sizeof(line), &priority)) {
        if (!dmesg_wanted(only, priority))
            continue;
        if (skip) {
            skip--;
            continue;
        }
        dmesg_show(sh, line, dates);
    }
    if (!follow)
        return;
    dmesg_follow_t *d = heap_alloc(HEAP_SHELL, sizeof(*d));
    if (!d) {
        shell_eprintf(sh, "dmesg: out of memory\n");
        shell_job_failed(sh);
        return;
    }
    *d = (dmesg_follow_t){cursor, only, dates};
    shell_run_job(sh, dmesg_follow_step, d);
}

// `logger [-p <level>] <message>`: a line in the log from any shell, like Unix logger. Always the
// user facility, tagged with the shell it came from, so a line can't pass for a system message or
// land in the auth log; rate limited across all shells together (core/logger.h).
static void cmd_logger(shell_t *sh, char *args) {
    int level = SOS_LOG_NOTICE;
    char *msg = args;
    if (msg && !strncmp(msg, "-p", 2) && (msg[2] == ' ' || !msg[2])) {
        char *name = msg + 2;
        while (*name == ' ')
            name++;
        char *after = strchr(name, ' ');
        if (after)
            *after++ = '\0';
        level = log_level_parse(name);
        msg = after;
        while (msg && *msg == ' ')
            msg++;
    }
    if (level < 0 || !msg || !*msg) {
        shell_eprintf(sh, "usage: logger [-p err|warning|notice|info|debug] <message>\n");
        shell_job_misused(sh);
        return;
    }
    // "console", or "ssh <name>" (the session's user and slot, as messages show it).
    char who[CHAT_WHO_MAX];
    chat_who(sh, who, sizeof(who));
    if (!logger_line(level, sh->io->name, who[0] ? who : NULL, msg)) {
        shell_eprintf(sh, "logger: more than %d messages a second; not logged\n", LOGGER_PER_SEC);
        shell_job_failed(sh);
    }
}

#if SOS_HAVE_FILES
static void utc_text(char *buf, size_t len, int64_t unix_s) {
    time_t t = (time_t)unix_s;
    struct tm tm;
    gmtime_r(&t, &tm);
    // Fields bounded to their digits, so the compiler sees the text fits; same result.
    snprintf(buf, len, "%04u-%02u-%02u %02u:%02u UTC", (unsigned)(tm.tm_year + 1900) % 10000u,
             (unsigned)(tm.tm_mon + 1) % 100u, (unsigned)tm.tm_mday % 100u,
             (unsigned)tm.tm_hour % 100u, (unsigned)tm.tm_min % 100u);
}

static void show_rotation(shell_t *sh, const logfile_status_t *st) {
    shell_printf(sh, "rotate:  every %u day%s at %02u:%02u UTC (each file to <name>.1)\n",
                 st->rotate_days, st->rotate_days == 1 ? "" : "s", st->rotate_minute / 60,
                 st->rotate_minute % 60);
    shell_printf(sh, "         and a file at %u MB, clock or not\n", LOGFILE_SIZE_MAX >> 20);
    if (st->rotated_known) {
        char last[32], next[32];
        utc_text(last, sizeof(last), st->rotated);
        utc_text(next, sizeof(next), st->next_rotation);
        shell_printf(sh, "         last %s, next %s\n", last, next);
    } else {
        shell_printf(sh, "         not counting yet (needs the card mounted and the clock set)\n");
    }
}

// `log rotate [every <days>d | at <HH:MM>]`: rotate the log files now, or set when they rotate
// (saved in the configuration). Root's: a rotation deletes the oldest files.
static void cmd_log_rotate(shell_t *sh, char *what, char *value) {
    if (!shell_require_root(sh))
        return;
    if (!what) {
        shell_log_change(sh, "log: rotation asked (each file in %s becomes <name>.1)", LOGFILE_DIR);
        const char *err = logfile_rotate();
        if (err) {
            shell_eprintf(sh, "not rotated: %s\n", err);
            shell_job_failed(sh);
        } else
            shell_printf(sh, "rotated: each file in %s is now <name>.1\n", LOGFILE_DIR);
        return;
    }
    char *end = NULL;
    if (!strcmp(what, "every") && value) {
        unsigned long days = strtoul(value, &end, 10);
        if (end == value || (*end && strcmp(end, "d")) || days < 1 ||
            days > CONFIG_LOG_ROTATE_DAYS_MAX) {
            shell_eprintf(sh, "not changed: give days from 1 to %u, e.g. 'log rotate every 7d'\n",
                          CONFIG_LOG_ROTATE_DAYS_MAX);
            shell_job_failed(sh);
            return;
        }
        if (shell_change_failed(sh, settings_set(log_rotate_days, (uint16_t)days)))
            return;
        shell_log_change(sh, "config: log rotation every %lu day%s", days,
                         days == 1 ? "" : "s");
    } else if (!strcmp(what, "at") && value) {
        unsigned long h = strtoul(value, &end, 10), m = 0;
        bool ok = end != value && *end == ':' && end - value <= 2;
        if (ok) {
            char *mm = end + 1;
            m = strtoul(mm, &end, 10);
            ok = end - mm == 2 && !*end && h < 24 && m < 60;
        }
        if (!ok) {
            shell_eprintf(sh, "not changed: give a UTC time of day as HH:MM, e.g. 'log rotate at "
                              "03:30'\n");
            shell_job_failed(sh);
            return;
        }
        if (shell_change_failed(sh, settings_set(log_rotate_minute, (uint16_t)(h * 60 + m))))
            return;
        shell_log_change(sh, "config: log rotation at %02lu:%02lu UTC", h, m);
    } else {
        shell_eprintf(sh, "usage: log rotate [every <days>d | at <HH:MM>]\n");
        shell_job_misused(sh);
        return;
    }
    logfile_apply_settings();
    logfile_status_t st;
    logfile_status(&st);
    show_rotation(sh, &st);
}
#endif

#if SOS_HAVE_FILES
#define LOG_USAGE "usage: log [console|history|file err|warning|notice|info|debug | " \
                  "rotate [every <days>d | at <HH:MM>]]\n"
#else
#define LOG_USAGE "usage: log [console|history err|warning|notice|info|debug]\n"
#endif

static void cmd_log(shell_t *sh, char *args) {
    char *what = args ? strtok(args, " ") : NULL;
    char *level = what ? strtok(NULL, " ") : NULL;
#if SOS_HAVE_FILES
    if (what && !strcmp(what, "rotate")) {
        cmd_log_rotate(sh, level, level ? strtok(NULL, " ") : NULL);
        return;
    }
#endif
    if (!what) {
        shell_printf(sh, "console: %s (printed on the serial console)\n",
                     log_level_name(log_console_level()));
        shell_printf(sh, "history: %s (kept for dmesg)\n", log_level_name(log_history_level()));
#if SOS_HAVE_FILES
        shell_printf(sh, "file:    %s (written to %s on the SD card)\n",
                     log_level_name(logfile_level()), LOGFILE_DIR);
        shell_printf(sh, "levels:  err warning notice info debug\n");
        logfile_status_t st;
        logfile_status(&st);
        if (st.state == LOGFILE_STOPPED && st.temporary)
            shell_printf(sh, "files:   paused: writing %s failed (%s); trying again every %u s\n",
                         st.error_path, st.error, LOGFILE_RETRY_TEMP_MS / 1000);
        else if (st.state == LOGFILE_STOPPED)
            shell_printf(sh, "files:   stopped: writing %s failed (%s); %s\n",
                         st.error_path, st.error,
                         st.card_mounted ? "to start them, unmount the card and mount it again "
                                           "(`sd unmount`, then `sd mount`)"
                         : sdcard_detect_gpio() >= 0 ? "they start again when a card is put in "
                                                       "(card detect)"
                                                     : "they start again when the card answers "
                                                       "(tried every minute, or at any file "
                                                       "command)");
        else
            shell_printf(sh, "files:   %s\n", st.state == LOGFILE_WRITING ? "writing"
                                               : st.state == LOGFILE_NO_CARD ? "no card mounted; "
                                                 "messages wait in the history"
                                               : "not started");
        shell_printf(sh, "written: %lu lines, %lu bytes this boot; %u bytes waiting\n",
                     (unsigned long)st.lines, (unsigned long)st.bytes, (unsigned)st.buffered);
        if (st.lost)
            shell_printf(sh, "lost:    %lu messages dropped from the history before they were "
                             "written\n", (unsigned long)st.lost);
        show_rotation(sh, &st);
#else
        shell_printf(sh, "levels:  err warning notice info debug\n");
#endif
        return;
    }
    int l = level ? log_level_parse(level) : -1;
    if (l < 0 || (strcmp(what, "console") && strcmp(what, "history") &&
                  (!SOS_HAVE_FILES || strcmp(what, "file")))) {
        shell_eprintf(sh, LOG_USAGE);
        shell_job_failed(sh);
        return;
    }
    // The log is the record of logins and configuration changes: a session can read it
    // (dmesg) but not turn it down.
    if (!shell_require_root(sh))
        return;
    // Logged before it applies: `log history err` would otherwise drop its own record.
    shell_log_change(sh, "config: log %s level %s (until reboot)", what, level);
    if (!strcmp(what, "console"))
        log_set_console_level(l);
    else if (!strcmp(what, "history"))
        log_set_history_level(l);
#if SOS_HAVE_FILES
    else
        logfile_set_level(l);
#endif
    shell_printf(sh, "%s level: %s (until reboot)\n", what, level);
}

// --- hostname, user, config ----------------------------------------------------------------------

static void on_reset_confirm(shell_t *sh, char *answer, void *arg) {
    (void)arg;
    if (!answer || strcmp(answer, "yes")) {
        shell_eprintf(sh, "not reset\n");
        shell_job_failed(sh);
        return;
    }
    int old_temp_offset = settings()->temp_offset;
    // The users go and their uids start over: a script of theirs is stopped and their credential
    // records become "nobody"'s first (docs/design/permissions.md §8), so nothing keeps running as
    // a uid that a new user will be given.
    unsigned scripts = user_reset_all();
    if (scripts)
        shell_printf(sh, "stopping a user's script\n");
    bool erased = settings_reset();
    // The live configuration is gone either way, the owner secret with it: an encrypted card
    // doesn't stay open under it, and the SSH host key was that owner's (the hooks the files and
    // SSH subsystems added, core/settings.h).
    settings_owner_gone();
    if (erased) {
        shell_printf(sh, "configuration erased: no Wi-Fi network and no trusted keys; run "
                         "'setup'\n");
        shell_printf(sh, "restart the board before adding users: their uids start over, and a "
                         "user who had one may not\nuse it again in this run\n");
    } else {
        shell_eprintf(sh, "error: erasing the saved configuration failed (see dmesg). It's "
                          "cleared in memory, but\nthe saved one is still in flash and comes "
                          "back at the next boot.\n");
        shell_job_failed(sh);
    }
    fw_forget();
    route_forget();
    wifi_apply_power();
    timesync_apply_cal();               // the RTC goes back to uncalibrated now, not at the next boot
    sensors_temp_offset_changed(old_temp_offset);   // and the chip temperature
    wifi_reconnect();
}

// --- glitch detector -----------------------------------------------------------------------------

static void glitch_status(shell_t *sh) {
    unsigned setting = config_glitch_mode(settings()->glitch_detector);
    bool is_default = settings()->glitch_detector == CONFIG_GLITCH_DETECTOR_DEFAULT;
    int armed = glitchdet_armed_sensitivity();
    if (setting == 0)
        shell_printf(sh, "glitch detector: off\n");
    else if (setting >= 5) {
        shell_printf(sh, "glitch detector: watching at sensitivity %u (0 lowest, 3 highest), not "
                         "armed: a trigger is logged, the board isn't reset\n", (setting - 1) & 3u);
        if (glitchdet_watch_triggers()) {
            char both[SENSORS_BOTH_MAX];
            sensors_format_both(both, sizeof(both), glitchdet_watch_first_temp(),
                                glitchdet_watch_first_vsys());
            shell_printf(sh, "TRIGGERED since boot: detectors 0x%x, first after %lu s up (%s). "
                             "Armed, it would have reset the board\n",
                         (unsigned)glitchdet_watch_triggers(),
                         (unsigned long)glitchdet_watch_first_s(), both);
        } else
            shell_printf(sh, "no trigger since boot\n");
    } else
        shell_printf(sh, "glitch detector: set to sensitivity %u (0 lowest, 3 highest)%s, %s\n",
                     setting - 1, is_default ? ", the default" : "",
                     armed >= 0 ? "armed" : glitchdet_guard_tripped()
                         ? "NOT armed at this boot: it reset the board several times in a row "
                           "right after starting"
                         : "not armed");
    shell_printf(sh, "set up by software after boot: it shows whether the detector resets a "
                     "healthy board; it is not protection\n");
    shell_printf(sh, "detector resets since power-on: %lu\n", (unsigned long)glitchdet_resets());
    if (glitchdet_caused_reset()) {
        shell_printf(sh, "the last reset was the detector's: detectors 0x%x fired, after %lu s up\n",
                     (unsigned)glitchdet_last_triggers(),
                     (unsigned long)glitchdet_last_uptime_s());
        char both[SENSORS_BOTH_MAX];
        sensors_format_both(both, sizeof(both), glitchdet_last_temp(), glitchdet_last_vsys());
        if (glitchdet_last_temp() != SENSORS_NONE || glitchdet_last_vsys() != SENSORS_NONE)
            shell_printf(sh, "before that reset: %s (last readings, taken every %u s)\n", both,
                         SENSORS_SAMPLE_S);
        else
            shell_printf(sh, "no chip temperature or supply reading was kept from before that "
                             "reset\n");
    }
}

static const char *glitch_off(sos_config_t *cfg, void *arg) {
    (void)arg;
    cfg->glitch_detector = CONFIG_GLITCH_DETECTOR_OFF;
    return NULL;
}

// `glitch`: the detector's setting, state and resets. Root's: `glitch on <0-3>` arms it now
// and at every boot; `glitch off` disarms it; `glitch default` goes back to the default (armed at
// the highest sensitivity); `glitch trig` makes a detector fire, to see a detector reset reported.
static void cmd_glitch(shell_t *sh, char *args) {
    char *sub = args ? strtok(args, " ") : NULL;
    char *arg = sub ? strtok(NULL, " ") : NULL;
    if (!sub) {
        glitch_status(sh);
        return;
    }
    if (!shell_require_root(sh))
        return;
    if (!strcmp(sub, "off") && !arg) {
        // Even if it can't be saved: it may be what resets the board.
        bool held;
        const char *why = settings_take_away(glitch_off, NULL, &held);
        glitchdet_apply(0);
        if (!shell_taken_away(sh, why, held))
            return;
        shell_log_change(sh, "config: glitch detector off");
        shell_printf(sh, "glitch detector off%s\n", held ? "" : ", now and at boot");
    } else if (!strcmp(sub, "default") && !arg) {
        if (shell_change_failed(sh, settings_set(glitch_detector, CONFIG_GLITCH_DETECTOR_DEFAULT)))
            return;
        shell_log_change(sh, "config: glitch detector back to the default");
        if (glitchdet_apply(CONFIG_GLITCH_DEFAULT_MODE))
            shell_printf(sh, "glitch detector back to the default: armed at sensitivity %u, now "
                             "and at boot\n", (unsigned)CONFIG_GLITCH_DEFAULT_MODE - 1);
        else {
            shell_eprintf(sh, "saved, but arming it didn't take (see dmesg)\n");
            shell_job_failed(sh);
        }
    } else if (!strcmp(sub, "on") && arg && arg[0] >= '0' && arg[0] <= '3' && !arg[1]) {
        unsigned setting = (unsigned)(arg[0] - '0') + 1;
        // Saved first: if arming resets the board at once, the guard at boot deals with it.
        if (shell_change_failed(sh, settings_set(glitch_detector, (uint8_t)setting)))
            return;
        shell_log_change(sh,
                         "config: glitch detector on, sensitivity %c", arg[0]);
        if (glitchdet_apply(setting))
            shell_printf(sh, "glitch detector armed at sensitivity %c, now and at boot.\n"
                             "If it resets the board, `glitch off` turns it off; after %u resets "
                             "in a row right\nafter starting, a boot leaves it unarmed so that "
                             "you can.\n", arg[0], GLITCHDET_GUARD_RESETS);
        else {
            shell_eprintf(sh, "saved, but arming it didn't take (see dmesg)\n");
            shell_job_failed(sh);
        }
    } else if (!strcmp(sub, "watch") && arg && arg[0] >= '0' && arg[0] <= '3' && !arg[1]) {
        unsigned setting = (unsigned)(arg[0] - '0') + 5;
        if (shell_change_failed(sh, settings_set(glitch_detector, (uint8_t)setting)))
            return;
        shell_log_change(sh,
                         "config: glitch detector watching, sensitivity %c", arg[0]);
        if (glitchdet_apply(setting))
            shell_printf(sh, "watching at sensitivity %c, now and at boot: a trigger is logged "
                             "and shown by `glitch`; the board isn't reset\n", arg[0]);
        else {
            shell_eprintf(sh, "saved, but setting the sensitivity didn't take (see dmesg)\n");
            shell_job_failed(sh);
        }
    } else if (!strcmp(sub, "trig") && !arg) {
        if (glitchdet_armed_sensitivity() < 0 && glitchdet_watching_sensitivity() < 0) {
            shell_eprintf(sh, "the detector is off, so nothing would be seen\n");
            shell_job_failed(sh);
            return;
        }
        if (glitchdet_armed_sensitivity() >= 0) {
            shell_eprintf(sh, "simulating a detector trigger: the board resets now\n");
            sleep_ms(50);
        } else {
            shell_eprintf(sh, "simulating a detector trigger: it should be logged within a "
                              "second\n");
        }
        glitchdet_simulate();
    } else {
        shell_eprintf(sh, "usage: glitch [watch <0-3> | on <0-3> | off | default | trig]\n");
        shell_job_misused(sh);
    }
}

// --- root secret ---------------------------------------------------------------------------------

static void on_rootsecret_forget(shell_t *sh, char *answer, void *arg) {
    (void)arg;
    if (!answer || strcmp(answer, "yes")) {
        shell_eprintf(sh, "the record is kept\n");
        shell_job_failed(sh);
        return;
    }
    if (rootflash_forget()) {
        shell_printf(sh, "the record is cleared; `reboot` makes a new root secret\n");
    } else {
        shell_eprintf(sh, "clearing the record failed (see dmesg)\n");
        shell_job_failed(sh);
    }
}

#ifdef SOS_BURN_IMAGE
// --- `rootsecret burn` (the burn image only) ---------------------------------------------------------
//
// Writes this board's root secret into OTP, for good (core/rootburn.h). On the console only,
// and only after: the board's serial typed in, a word typed in, and the BOOTSEL button held.
// `rootsecret burn plan` says what it would do and writes nothing.

#include "core/rootburn_board.h"

#define BURN_WAIT_MS 30000u             // how long it waits for the button
#define BURN_HOLD_MS 1000u              // how long the button must be held before it starts

static bool burn_rehearse;
static bool burn_stopped;               // a run ended in a way that must be looked into first
static uint64_t burn_deadline_ms, burn_held_since_ms;

static void burn_report(shell_t *sh, const rootburn_report_t *rep) {
    shell_printf(sh, "\n%s.\n", rootburn_result_text(rep->result));
    if (rep->nothing_landed)
        shell_printf(sh, "Nothing landed in OTP: page %u still reads blank and was left "
                         "unlocked.\n", rep->page);
    else if (rep->wrote)
        shell_printf(sh, "OTP page %u: %s\n", rep->page,
                     rep->page_locked ? "locked against the bootloader" : "NOT LOCKED");
    if (rep->result == ROOTBURN_WRITE && rep->row)
        shell_printf(sh, "It stopped at row 0x%03x.\n", rep->row);
    log_msg(SOS_LOG_KERN | (rootburn_must_stop(rep->result) ? SOS_LOG_ERR : SOS_LOG_NOTICE),
            "rootsecret burn: %s (OTP page %u, row 0x%03x, wrote %s, page %s%s)",
            rootburn_result_text(rep->result), rep->page, rep->row, rep->wrote ? "yes" : "no",
            rep->page_locked ? "locked" : "not locked",
            rep->nothing_landed ? ", nothing landed" : "");
    if (rootburn_must_stop(rep->result)) {
        burn_stopped = true;
        for (const char *const *line = rootburn_stop_lines; *line; line++)
            shell_write(sh, *line, strlen(*line));  // one line a write: never cut (#650)
    } else if (rep->result == ROOTBURN_OK) {
        shell_printf(sh, "Now flash the everyday firmware; `rootsecret` there must report the "
                         "secret in OTP page %u.\n", rep->page);
    } else if (rep->result == ROOTBURN_REHEARSED) {
        shell_printf(sh, "That is how a rehearsal should end. Run `rootsecret burn` now, in "
                         "this sitting, to write the\nreal secret into the next page.\n");
    }
}

static bool burn_job(shell_t *sh, void *arg, bool cancel) {
    (void)arg;
    uint64_t now = time_us_64() / 1000;     // 64-bit: no wrap at 49.7 days (#544)
    if (cancel) {
        shell_eprintf(sh, "\ncancelled: nothing was written\n");
        shell_job_failed(sh);
        return false;
    }
    if (!rootburn_button()) {
        burn_held_since_ms = 0;
        if (now >= burn_deadline_ms) {
            shell_eprintf(sh, "\nthe button wasn't held in time: nothing was written\n");
            shell_job_failed(sh);
            return false;
        }
        return true;
    }
    if (!burn_held_since_ms)
        burn_held_since_ms = now;
    if (now - burn_held_since_ms < BURN_HOLD_MS)
        return true;
    // Nothing may reset the board in the middle. The watchdog is fed between writes
    // (rootburn_board.c). The glitch detector, armed by software, is switched off for the
    // length of the burn: whether programming OTP disturbs the supply enough to trip it isn't
    // known, and a detector reset would spend the page. It protects nothing (core/glitchdet.h).
    shell_printf(sh, "\nwriting OTP: keep the button held and don't unplug the board...\n"
                     "(the glitch detector is off until this is done)\n");
    glitchdet_apply(0);
    rootburn_report_t rep;
    uint64_t started_us = time_us_64();
    rootburn_board_run(burn_rehearse, &rep);
    uint32_t took_ms = (uint32_t)((time_us_64() - started_us) / 1000);
    glitchdet_apply(config_glitch_mode(settings()->glitch_detector));
    burn_report(sh, &rep);
    if (rep.result != ROOTBURN_OK && rep.result != ROOTBURN_REHEARSED && rep.result != ROOTBURN_RELOCKED)
        shell_job_failed(sh);
    // How long OTP programming takes on this chip isn't known until it has been done once:
    // worth writing down (dev-1's was not: docs/otp/dev-1/RECORD.md, #100).
    shell_printf(sh, "It took %lu ms.\n", (unsigned long)took_ms);
    log_msg(SOS_LOG_KERN | SOS_LOG_NOTICE, "rootsecret burn: took %lu ms", (unsigned long)took_ms);
    shell_printf(sh, "You can let go of the button.\n");
    return false;
}

static void on_burn_word(shell_t *sh, char *answer, void *arg) {
    (void)arg;
    if (!answer || strcmp(answer, burn_rehearse ? "REHEARSE" : "BURN")) {
        shell_eprintf(sh, "not confirmed: nothing was written\n");
        shell_job_failed(sh);
        return;
    }
    burn_deadline_ms = time_us_64() / 1000 + BURN_WAIT_MS;
    burn_held_since_ms = 0;
    shell_printf(sh, "Hold the BOOTSEL button now, and keep it held until told to let go "
                     "(%u s to start; Ctrl-C cancels).\n", BURN_WAIT_MS / 1000u);
    shell_printf(sh, "If the board restarts while the button is held it comes up in the USB "
                     "bootloader, not broken:\n");
    shell_printf(sh, "`picotool reboot` brings it back.\n");
    shell_run_job(sh, burn_job, NULL);
}

static void on_burn_serial(shell_t *sh, char *answer, void *arg) {
    (void)arg;
    char serial[2 * PICO_UNIQUE_BOARD_ID_SIZE_BYTES + 1];
    pico_get_unique_board_id_string(serial, sizeof(serial));
    if (!answer || strcasecmp(answer, serial)) {
        shell_eprintf(sh, "that isn't this board's serial: nothing was written\n");
        shell_job_failed(sh);
        return;
    }
    shell_ask(sh, burn_rehearse ? "Type REHEARSE to spend one OTP page on purpose: "
                                : "Type BURN to write to this board's OTP: ",
              false, on_burn_word, NULL);
}

static void cmd_rootsecret_burn(shell_t *sh, const char *what) {
    while (*what == ' ')
        what++;
    bool plan = !strcmp(what, "plan");
    if (*what && !plan && strcmp(what, "rehearse")) {
        shell_eprintf(sh, "usage: rootsecret burn [plan | rehearse]\n");
        shell_job_misused(sh);
        return;
    }
    rootburn_report_t rep;
    unsigned to_lock;
    rootburn_plan(&rep, &to_lock);
    if (rep.result == ROOTBURN_OK) {
        shell_printf(sh, "It would use OTP page %u (rows 0x%03x to 0x%03x)", rep.page,
                     rep.page * 64, rep.page * 64 + 63);
        if (to_lock)
            shell_printf(sh, ", after locking %u earlier, spent page%s", to_lock,
                         to_lock == 1 ? "" : "s");
        shell_printf(sh, ".\n");
    } else if (rep.result == ROOTBURN_RELOCKED) {
        shell_printf(sh, "This board has its root secret in OTP page %u. It would write no "
                         "secret; it would lock %u page%s\nthat the bootloader can still "
                         "write.\n", rep.page, to_lock, to_lock == 1 ? "" : "s");
    } else {
        if (plan) {
            shell_printf(sh, "%s.\n", rootburn_result_text(rep.result));
        } else {
            shell_eprintf(sh, "%s.\n", rootburn_result_text(rep.result));
            shell_job_failed(sh);
        }
        return;
    }
    if (plan) {
        shell_printf(sh, "BOOTSEL button: %s. Nothing was written.%s\n",
                     rootburn_button() ? "held" : "not held",
                     burn_stopped ? " (This image refuses further runs until a restart: an "
                                    "earlier run failed.)" : "");
        return;
    }
    if (!shell_require_console(sh) || shell_refused_on_trial(sh, "rootsecret burn"))
        return;
    if (burn_stopped) {
        shell_eprintf(sh, "An earlier run on this board ended in an error. Nothing more is "
                          "written until that is understood\nand the board has been "
                          "restarted (`dmesg` has what happened).\n");
        shell_job_failed(sh);
        return;
    }
    burn_rehearse = !strcmp(what, "rehearse");
    if (burn_rehearse && rep.result == ROOTBURN_RELOCKED) {
        shell_eprintf(sh, "This board already has its secret: there is nothing to rehearse.\n");
        shell_job_failed(sh);
        return;
    }
    shell_printf(sh, "\nTHIS WRITES ONE-TIME-PROGRAMMABLE MEMORY. IT CANNOT BE UNDONE.\n");
    if (rep.result == ROOTBURN_RELOCKED)
        shell_printf(sh, "It locks the pages named above, for good. No secret is written.\n");
    else if (burn_rehearse)
        shell_printf(sh, "Rehearsal: it writes 32 random bytes into that page and stops before "
                         "they become a root\nsecret. The page is then spent for good, and "
                         "locked. This board has %u such pages.\n", (unsigned)ROOTOTP_PAGES);
    else {
        shell_printf(sh, "It writes a new root secret into that page and locks it. Everything "
                         "this board has\n");
        shell_printf(sh, "sealed so far (configuration, host key, cards) is under its old root "
                         "secret and will\n");
        shell_printf(sh, "not open afterwards. The secret is made on the board and never "
                         "shown.\n");
    }
    shell_ask(sh, "Type this board's serial number to go on: ", false, on_burn_serial, NULL);
}
#endif // SOS_BURN_IMAGE

// `rootsecret`: the state of the secret every stored key is derived from (core/keyprov.h);
// `rootsecret forget` (console): clear a record that can't be used, the explicit way out. A
// usable secret can't be cleared here: that would silently lock everything sealed with it.
static void cmd_rootsecret(shell_t *sh, const char *args) {
    int state = rootflash_state();
#ifdef SOS_BURN_IMAGE
    if (args && !strncmp(args, "burn", 4) && (args[4] == '\0' || args[4] == ' ')) {
        cmd_rootsecret_burn(sh, args + 4);
        return;
    }
#endif
    if (rootsource() != ROOTSRC_FLASH) {
        // In OTP, or none at all: there is no flash record in play, and nothing to forget.
        shell_printf(sh, "root secret: %s\n", rootsource_describe());
        if (rootsource() == ROOTSRC_OTP)
            shell_printf(sh, "its OTP page is %s\n", rootsource_otp_soft_locked()
                             ? "locked until the next reset"
                             : "still readable by the firmware (boot hasn't finished)");
        if (args && *args) {
            shell_eprintf(sh, "(`rootsecret forget` is for a flash record; this board doesn't "
                              "use one)\n");
            shell_job_failed(sh);
        }
        return;
    }
    if (!args || !*args) {
        if (!rootflash_usable())
            shell_printf(sh, "root secret: none (the firmware image overlaps its flash sector)\n");
        else if (state == ROOTSECRET_OK)
            shell_printf(sh, "root secret: present, in flash (open board: it isn't protected "
                             "from someone who has the board)%s\n",
                         rootflash_degraded() ? "\none of its two copies is damaged; the other "
                                                "is in use" : "");
        else if (state == ROOTSECRET_NONE)
            shell_printf(sh, "root secret: none (making it at boot failed, see dmesg; `reboot` "
                             "tries again)\n");
        else
            shell_printf(sh, "root secret: present but unusable (damaged, or written by newer "
                             "firmware). It's kept as it is:\nnewer firmware may read it. "
                             "`rootsecret forget` clears it; what was stored under it is then "
                             "lost.\n");
        return;
    }
    if (strcmp(args, "forget")) {
        shell_eprintf(sh, "usage: rootsecret [forget]\n");
        shell_job_misused(sh);
        return;
    }
    if (!shell_is_console(sh)) {
        shell_refuse_console(sh, "rootsecret forget");
        return;
    }
    if (consoleonly()) {
        shell_eprintf(sh, "this is a console-only board: its root secret record isn't cleared "
                          "from here\n");
        shell_job_failed(sh);
        return;
    }
    if (shell_refused_on_trial(sh, "rootsecret forget"))
        return;
    if (state != ROOTSECRET_INVALID || !rootflash_usable()) {
        shell_eprintf(sh, state == ROOTSECRET_OK ? "the root secret is usable; it isn't cleared\n"
                                                 : "there's no record to clear\n");
        shell_job_failed(sh);
        return;
    }
    shell_printf(sh, "This erases the root secret's whole flash sector. Whatever was stored under "
                     "this root\nsecret can't be read again, by any firmware.\n");
    shell_ask(sh, "Clear the unusable record? Type 'yes': ", false, on_rootsecret_forget, NULL);
}

static void cmd_config(shell_t *sh, char *args) {
    if (args && !strcmp(args, "reset")) {
        if (shell_require_console(sh) && !shell_refused_on_trial(sh, "config reset")) {
#if SOS_HAVE_FILES
            shell_printf(sh, "This also destroys the owner secret that unlocks this board's "
                             "encrypted SD cards.\n");
            shell_printf(sh, "Cards it encrypted can then only be read on a PC, with the key "
                             "shown when each was\n");
            shell_printf(sh, "formatted. Setting the board up again does not bring them back.\n");
#endif
            shell_ask(sh, "Erase Wi-Fi settings, trusted keys and the owner secret? Type 'yes': ",
                      false, on_reset_confirm, NULL);
        }
        return;
    }
    if (args && *args) {
        shell_eprintf(sh, "usage: config [reset]\n");
        shell_job_misused(sh);
        return;
    }
    const sos_config_t *c = settings();
    shell_printf(sh, "hostname:      %s\n", c->hostname);
    shell_printf(sh, "console:       %s\n", settings_console_has_password()
                                              ? "password set" : "no password (`passwd` sets one)");
    wifi_show(sh);
    shell_printf(sh, "users:         root");
    for (unsigned i = 0; i < c->user_count; i++)
        shell_printf(sh, ", %s", c->users[i].name);
    shell_printf(sh, " ('user' lists them)\n");
    shell_printf(sh, "keys:          %u trusted ('key list')\n", c->key_count);
    shell_printf(sh, "nts:           %s%s, ", c->ntp_server[0] ? c->ntp_server : SOS_NTS_SERVER,
                 c->ntp_server[0] ? "" : " (build default)");
    if (c->ntp_sync_hours)
        shell_printf(sh, "sync every %u h\n", (unsigned)c->ntp_sync_hours);
    else
        shell_printf(sh, "periodic sync off\n");
    // Static network settings (#610), as `net dns` / `net ip` set them.
    if (c->dns_servers[0][0] | c->dns_servers[0][1] | c->dns_servers[0][2] | c->dns_servers[0][3]) {
        shell_printf(sh, "dns:           %u.%u.%u.%u", c->dns_servers[0][0], c->dns_servers[0][1],
                     c->dns_servers[0][2], c->dns_servers[0][3]);
        if (c->dns_servers[1][0])
            shell_printf(sh, ", %u.%u.%u.%u", c->dns_servers[1][0], c->dns_servers[1][1],
                         c->dns_servers[1][2], c->dns_servers[1][3]);
        shell_printf(sh, " (static)\n");
    } else {
        shell_printf(sh, "dns:           auto (DHCP)\n");
    }
    if (c->ip_prefix)
        shell_printf(sh, "ip:            %u.%u.%u.%u/%u, gateway %u.%u.%u.%u (static)\n",
                     c->ip_addr[0], c->ip_addr[1], c->ip_addr[2], c->ip_addr[3], c->ip_prefix,
                     c->ip_gateway[0], c->ip_gateway[1], c->ip_gateway[2], c->ip_gateway[3]);
    else
        shell_printf(sh, "ip:            auto (DHCP)\n");
    char cal[40];
    timesync_cal_str(cal, sizeof(cal));
    shell_printf(sh, "rtc cal:       %s\n", cal);
    shell_printf(sh, "time zone:     %s\n", c->tz_name[0] ? c->tz_name : "UTC (none set)");
    char tcal[SENSORS_TEXT_MAX + 1];
    format_temp_delta(tcal, sizeof(tcal), c->temp_offset);
    shell_printf(sh, "temp cal:      %s\n", c->temp_offset ? tcal : "off");
#ifdef SOS_CODE_IN_FLASH
    shell_printf(sh, "code in flash: %s ('progmem flash')\n", codecopy_off() ? "off" : "on");
#endif
#if SOS_HAVE_FILES // the log files and the card detect pin are the card's
    unsigned days = c->log_rotate_days ? c->log_rotate_days : CONFIG_LOG_ROTATE_DAYS_DEFAULT;
    shell_printf(sh, "log rotation:  every %u day%s at %02u:%02u UTC%s\n", days,
                 days == 1 ? "" : "s", c->log_rotate_minute / 60u, c->log_rotate_minute % 60u,
                 c->log_rotate_days || c->log_rotate_minute ? "" : " (default)");
    if (c->sd_card_detect)
        shell_printf(sh, "card detect:   GPIO%u\n", c->sd_card_detect - 1u);
    else
        shell_printf(sh, "card detect:   off\n");
    shell_printf(sh, "sd clock:      %u.%u MHz%s\n", c->sd_clock ? c->sd_clock / 10u : 25u,
                 c->sd_clock % 10u, c->sd_clock ? "" : " (default)");
    // Write grouping (`sd group`): the four settings, or the board's defaults.
    fs_ext4_group_t wg = ext4_card_group(c);
    bool wg_set = c->ext4_group_mode || c->ext4_group_kb || c->ext4_group_ms ||
                  c->ext4_group_blocks;
    shell_printf(sh, "write groups:  mode %s, %lu KB, %lu ms, %lu blocks%s\n",
                 wg.mode == FS_EXT4_GROUP_OFF ? "off"
                 : wg.mode == FS_EXT4_GROUP_CLOSE ? "close" : "sync",
                 (unsigned long)wg.kb, (unsigned long)wg.ms, (unsigned long)wg.blocks,
                 wg_set ? "" : " (default)");
#endif
    if (!settings_persistent())
        shell_printf(sh, "warning:       flash storage unavailable; changes aren't saved\n");
}

// --- the console's lock (shell/login.h) ------------------------------------------------------------

static void cmd_setup(shell_t *sh);
static void ask_new_password(shell_t *sh, void (*then)(shell_t *sh));

// 64-bit: to_ms_since_boot() is 32 bits and wraps after 49.7 days, which would strand a delay
// that ends past the wrap (#544).
static uint64_t console_now_ms(void) { return time_us_64() / 1000; }
static int console_check_step(void) {
    int r = settings_console_check_step();
    return r == 0 ? LOGIN_MORE : r == 1 ? LOGIN_RIGHT : LOGIN_WRONG;
}

// With no usable root secret nothing sealed can be read, the password included. The console
// must not be open because of that: it stays locked, with only the commands that deal with it.
static const char *console_no_keys(void) {
    if (rootsource_ok())
        return settings_console_password_unknown()
                   ? "the saved settings couldn't be opened, the console password among them.\n"
                     "`health` shows the checks' results, `reboot` tries again."
                   : NULL;
    // A fresh open board whose root secret a failed health check refused (core/health.h): the
    // root-secret advice would send whoever is here the wrong way. Once the check passes, a
    // reboot makes the secret as usual. Only that refusal: a host key refused on a board whose
    // OTP secret is unusable is no reason to blame the check for the secret.
    const char *held = rootsource() == ROOTSRC_FLASH ? rootflash_refused_by() : NULL;
    if (held) {
        static char why[160];
        snprintf(why, sizeof(why), "key making refused: health check %s failed.\n"
                 "`health` shows the checks' results, `reboot` restarts.", held);
        return why;
    }
    // Only a flash record can be cleared and made again from here. A secret that should be in
    // OTP and isn't usable is not something a command puts right.
    return rootsource() == ROOTSRC_FLASH
               ? "this board's root secret can't be used, so nothing it stores can be read.\n"
                 "`rootsecret` says more, `rootsecret forget` starts over (what was stored is "
                 "lost), `reboot` restarts."
               : "this board has no root secret it can use, so nothing it stores can be read.\n"
                 "`rootsecret` says why, `reboot` restarts.";
}

static bool console_rescue_allowed(const char *cmd) {
    return !strcmp(cmd, "rootsecret") || !strcmp(cmd, "rootsecret forget") ||
           !strcmp(cmd, "reboot") || !strcmp(cmd, "health");    // results only: never run|full
}

static void console_opened(shell_t *sh) {
    log_msg(SOS_LOG_AUTH | SOS_LOG_NOTICE, "console: logged in");
    shell_greet(sh);
#if SOS_HAVE_FILES
    motd_show(sh);
#endif
}

// No console password is set: a new board, a configuration from before console passwords, or
// one provisioned without a password. Whoever is at the console sets it now.
static void console_first_use(shell_t *sh) {
    shell_greet(sh);
    if (!settings()->wifi[0].ssid[0] && !settings()->key_count) {
        cmd_setup(sh);                  // a board that was never set up: the whole of setup
        return;
    }
    const char *no = settings_may_save();
    if (no) {
        shell_eprintf(sh, "This board has no console password, and none can be set now: %s\n", no);
        return;
    }
    shell_printf(sh, "This board has no console password yet. It's asked for before the console "
                     "takes any\ncommand. Ctrl-C leaves the console without one.\n");
    ask_new_password(sh, NULL);
}

// Not printed on the console while it's locked (the log is held); `dmesg` in an SSH session and
// the console after the next login show it.
static void console_failed(unsigned failures) {
    log_msg(SOS_LOG_AUTH | SOS_LOG_WARNING,
            "console: wrong password (%u since the last right one)", failures);
}

static void console_auto_locked(const char *why) {
    log_msg(SOS_LOG_AUTH | SOS_LOG_NOTICE, "console: locked (%s)", why);
}

static void clear_counts(void) {
    failflash_clear();
#ifdef SOS_PERMANENT_COMMANDS
    shred_board_ssh_clear();            // who has the console's password lets SSH try again
#endif
}

static const login_hooks_t console_login = {
    console_now_ms, settings_console_has_password, settings_console_check_begin,
    console_check_step, settings_console_check_abort, console_no_keys, console_rescue_allowed,
    console_opened, console_first_use, console_failed, console_auto_locked,
    failflash_count, failflash_attempt, clear_counts,    // the count is kept across reboots
    console_hold, console_resume,       // a command goes on behind the lock (#701)
};

static void check_tables(void);

void shell_console_start(shell_t *console) {
    check_tables();
    if (!console_no_keys() && !settings_console_has_password())
        log_msg(SOS_LOG_AUTH | SOS_LOG_WARNING,
                "console: no console password is set: the console is open to "
                "anyone at the port (`passwd` sets one)");
    // Wrong answers from before this boot still count: say so, since the first question waits.
    unsigned kept = failflash_count();
    if (kept && settings_console_has_password())
        log_msg(SOS_LOG_AUTH | SOS_LOG_WARNING,
                "console: %u wrong password%s since the last right one, "
                "counted across reboots; the first password question waits for it",
                kept, kept == 1 ? "" : "s");
    login_start(console, &console_login);
}

// --- setup: guided configuration (console only) --------------------------------------------------

static struct {
    char ssid[CONFIG_SSID_MAX + 1];
    char password[CONFIG_PASSWORD_MAX + 1];
    bool wifi_changed;
} setup_state;

// Setup ends without saving (Ctrl-C at one of its questions): what it collected so far, the Wi-Fi
// password among it, doesn't stay in RAM (#537).
static void setup_cancelled(shell_t *sh) {
    volatile unsigned char *v = (volatile unsigned char *)&setup_state;
    for (size_t i = 0; i < sizeof(setup_state); i++)
        v[i] = 0;
    shell_eprintf(sh, "setup cancelled; nothing changed\n");
    shell_job_failed(sh);
}

static const char *setup_change(sos_config_t *cfg, void *arg) {
    (void)arg;
    return setup_state.wifi_changed ? config_wifi_set_first(cfg, setup_state.ssid,
                                                            setup_state.password) : NULL;
}

static void setup_finish(shell_t *sh) {
    const sos_config_t *c = settings();
    bool wifi_changed = setup_state.wifi_changed;
    settings_setup_begin();
    const char *why = settings_change(setup_change, NULL);  // a first save also if nothing was typed
    settings_setup_end();
    memset(&setup_state, 0, sizeof(setup_state));
    if (shell_change_failed(sh, why))
        return;
    shell_log_change(sh, "config: setup completed");
    shell_printf(sh, "\nsaved:\n");
    cmd_config(sh, NULL);
    if (!c->key_count)
        shell_printf(sh, "\nno trusted keys yet: add one with 'key add root <line>' to allow SSH "
                         "logins\n");
    if (wifi_changed)
        wifi_reconnect();           // a new network: don't drop a working link otherwise
}

static void on_setup_key(shell_t *sh, char *answer, void *arg) {
    (void)arg;
    if (!answer) {
        setup_cancelled(sh);
        return;
    }
    settings_setup_begin();
    bool added = !*answer || key_add_line(sh, answer, "root");
    settings_setup_end();
    if (!added) {
        shell_ask(sh, "Public key to trust (empty to skip): ", false, on_setup_key, NULL);
        return;                                 // try again
    }
    setup_finish(sh);
}

// Setup's last question: a public key for root's SSH logins. Other users, and keys for them, are
// added afterwards ('user add', 'key add').
static void ask_setup_key(shell_t *sh) {
    shell_printf(sh, "\nTrusted keys: %u. Paste a public key to trust for root (one line from\n"
                     "~/.ssh/id_ed25519.pub on your computer), or press Enter to skip.\n",
                 settings()->key_count);
    shell_ask(sh, "Public key: ", false, on_setup_key, NULL);
}

static void on_setup_password(shell_t *sh, char *answer, void *arg) {
    (void)arg;
    if (!answer) {
        setup_cancelled(sh);
        return;
    }
    const char *err = config_check_password(answer);
    if (err) {
        memset(answer, 0, strlen(answer));      // refused, but typed as a secret all the same
        shell_eprintf(sh, "%s\n", err);
        shell_ask(sh, "Wi-Fi password (empty for an open network): ", true, on_setup_password, NULL);
        return;
    }
    strcpy(setup_state.password, answer);
    memset(answer, 0, strlen(answer));
    setup_state.wifi_changed = true;
    ask_setup_key(sh);
}

static void on_setup_ssid(shell_t *sh, char *answer, void *arg) {
    (void)arg;
    wifi_names_stop();
    if (!answer) {
        setup_cancelled(sh);
        return;
    }
    if (!*answer && settings()->wifi[0].ssid[0]) {      // keep the current network
        ask_setup_key(sh);
        return;
    }
    const char *err = config_check_ssid(answer);
    if (err) {
        shell_eprintf(sh, "%s\n", err);
        wifi_ask_ssid(sh, "Wi-Fi network (SSID): ", on_setup_ssid, NULL);
        return;
    }
    strcpy(setup_state.ssid, answer);
    shell_ask(sh, "Wi-Fi password (empty for an open network): ", true, on_setup_password, NULL);
}

// --- the console password ------------------------------------------------------------------------

// Asking for a new password, twice, then what follows (NULL: nothing).
static char new_password[CONFIG_CONSOLE_PW_MAX + 1];
static void (*after_password)(shell_t *sh);

static void wipe_text(char *s, size_t size) {
    volatile char *v = s;
    while (size--)
        *v++ = 0;
}

static void on_new_password(shell_t *sh, char *answer, void *arg);

static void ask_new_password(shell_t *sh, void (*then)(shell_t *sh)) {
    after_password = then;
    shell_ask(sh, "New console password (8 to 64 characters): ", true, on_new_password, NULL);
}

static void setup_network(shell_t *sh);

static void on_new_password_again(shell_t *sh, char *answer, void *arg) {
    (void)arg;
    void (*then)(shell_t *sh) = after_password;
    if (!answer) {
        wipe_text(new_password, sizeof(new_password));
        shell_eprintf(sh, "cancelled; the console password is unchanged\n");
        shell_job_failed(sh);
        return;
    }
    bool same = !strcmp(answer, new_password);
    wipe_text(answer, strlen(answer));
    if (!same) {
        wipe_text(new_password, sizeof(new_password));
        shell_eprintf(sh, "they differ; try again\n");
        ask_new_password(sh, then);
        return;
    }
    if (then == setup_network)
        settings_setup_begin();
    const char *err = settings_console_set_password(new_password);
    settings_setup_end();
    wipe_text(new_password, sizeof(new_password));
    if (err) {
        shell_eprintf(sh, "not set: %s\n", err);
        shell_job_failed(sh);
        return;
    }
    shell_log_change(sh, "config: console password set");
    // Whoever set it had the console open. Wrong answers counted against an earlier password
    // (or with none set) must not delay the first login with this one: the count kept in flash
    // and the one login.c took from it at boot both start again.
    login_password_set();
    shell_printf(sh, "console password set; the console asks for it from now on (`logout` locks "
                     "it)\n");
    if (then)
        then(sh);
}

static void on_new_password(shell_t *sh, char *answer, void *arg) {
    (void)arg;
    if (!answer) {
        shell_eprintf(sh, "cancelled; the console password is unchanged\n");
        shell_job_failed(sh);
        return;
    }
    const char *err = config_check_console_password(answer);
    if (err) {
        wipe_text(answer, strlen(answer));
        shell_eprintf(sh, "%s\n", err);
        ask_new_password(sh, after_password);
        return;
    }
    strcpy(new_password, answer);
    wipe_text(answer, strlen(answer));
    shell_ask(sh, "Again: ", true, on_new_password_again, NULL);
}

static void current_password_right(shell_t *sh) {
    ask_new_password(sh, NULL);
}

// The current password, before changing it: an unlocked console left alone shouldn't be enough to
// change the password. Checked as a login answer (login_check_password()): counted, in slices
// (#544); within the delay after a wrong one, refused at once (#667).
static void on_current_password(shell_t *sh, char *answer, void *arg) {
    (void)arg;
    if (!answer)
        return;
    login_check_password(sh, answer, current_password_right);
}

static void cmd_passwd(shell_t *sh) {
    if (!shell_is_console(sh)) {
        shell_refuse_console(sh, "passwd");
        return;
    }
    if (settings_console_has_password())
        shell_ask(sh, "Current console password: ", true, on_current_password, NULL);
    else
        ask_new_password(sh, NULL);
}

static void cmd_setup(shell_t *sh) {
    // Asked here, not by a flag: a board's first use comes here without the shell.
    if (!shell_require_console(sh))
        return;
    // What setup saves may replace damaged settings: so asked here, and around each of its saves.
    const char *no = settings_setup_begin();
    settings_setup_end();
    if (shell_change_failed(sh, no))
        return;
    shell_printf(sh, "SOS setup. Press Enter to keep the value in brackets, Ctrl-C to cancel.\n");
    // The console password comes first: a board isn't left set up with an open console.
    if (!settings_console_has_password()) {
        shell_printf(sh, "This board has no console password yet. It's asked for before the "
                         "console takes any\ncommand. If it's forgotten, the only way back in is "
                         "to erase the configuration over USB.\n");
        ask_new_password(sh, setup_network);
        return;
    }
    setup_network(sh);
}

// Setup's network questions (SSID, then its password), then on to the keys.
static void setup_network(shell_t *sh) {
    memset(&setup_state, 0, sizeof(setup_state));
    static char prompt[CONFIG_SSID_MAX + 40];
    if (settings()->wifi[0].ssid[0])
        snprintf(prompt, sizeof(prompt), "Wi-Fi network (SSID) [%s]: ", settings()->wifi[0].ssid);
    else
        snprintf(prompt, sizeof(prompt), "Wi-Fi network (SSID): ");
    wifi_ask_ssid(sh, prompt, on_setup_ssid, NULL);
}

// --- dispatch ------------------------------------------------------------------------------------

#if SOS_HAVE_FILES
// The pipeline stages (shell/pipe.h) aren't commands: typed first on a line, they say so.
static void run_stage(shell_t *sh, const char *name, const char *form) {
    shell_eprintf(sh, "%s: only after a pipe (<command> | %s)\n", name, form);
    shell_job_failed(sh);
}
static void run_tee(shell_t *sh, char *args) { (void)args; run_stage(sh, "tee", "tee [-a] <path>"); }
#endif
// head, grep and wc with a file are `cat <file> | ...` (shell/fileform.h, #715): reaching these
// means there was none, or (with files) a line without room for the three words the rewrite adds.
// With no card there are no files: only the pipe form.
static void run_filter(shell_t *sh, int argc, char **argv, const char *form) {
#if SOS_HAVE_FILES
    if (fileform_files(argc, argv) > 0)
        shell_eprintf(sh, "%s: too many words in the line to read files\n", argv[0]);
    else
        shell_eprintf(sh, "usage: %s <file>..., or <command> | %s\n", form, form);
#else
    if (fileform_files(argc, argv) > 0)
        shell_eprintf(sh, "%s: no card on this board: <command> | %s\n", argv[0], form);
    else
        shell_eprintf(sh, "usage: <command> | %s\n", form);
#endif
    shell_job_misused(sh);
}
// The filter's options first: an unknown one is said, as the filter would.
static void run_counter(shell_t *sh, int argc, char **argv, const char *known, const char *form) {
    options_t o;
    options_begin(&o, argc, argv, known);
    for (int c; (c = options_next(&o)) != OPTIONS_END;)
        if (c == OPTIONS_BAD) {
            shell_eprintf(sh, "%s: %s\n", argv[0], o.why);
            break;
        }
    run_filter(sh, argc, argv, form);
}
static void run_grep(shell_t *sh, int argc, char **argv) {
    run_counter(sh, argc, argv, GREP_OPTIONS, "grep [-vinq] <text>");
}
static void run_head(shell_t *sh, int argc, char **argv) {
    run_counter(sh, argc, argv, HEAD_OPTIONS, "head [-n <lines> | -c <bytes>]");
}
static void run_wc(shell_t *sh, int argc, char **argv) {
    run_counter(sh, argc, argv, WC_OPTIONS, "wc [-lwc]");
}

// Commands that take no arguments, and others whose handler has another signature.
static void run_help(shell_t *sh, char *args) { (void)args; cmd_help(sh); }
// "12 s", "14 min", "3 h", or "?" for unknown.
static void format_up(char *buf, size_t len, uint32_t s) {
    if (s == HISTORY_NONE)
        snprintf(buf, len, "?");
    else if (s < 120)
        snprintf(buf, len, "%lu s", (unsigned long)s);
    else if (s < 7200)
        snprintf(buf, len, "%lu min", (unsigned long)(s / 60));
    else
        snprintf(buf, len, "%lu h", (unsigned long)(s / 3600));
}

// `uptime history`: the history sector (core/history.h), newest first: each boot with its reason
// and how long the board had been up before it, each time sync that set the RTC, `timectl set`, and
// the NTS floor (time/timetrust.h).
static void cmd_uptime_history(shell_t *sh) {
    const uint8_t *sector = history_sector();
    history_scan_t s;
    history_scan(sector, &s);
    if (s.state != HISTORY_OURS) {
        shell_printf(sh, "%s\n", s.state == HISTORY_ABSENT ? "no history: the image overlaps its sector"
                                 : s.state == HISTORY_NEWER ? "the history sector has a newer format"
                                                            : "nothing recorded yet");
        return;
    }
    shell_printf(sh, " boot  %-*s  reason            up before\n", TZSHOW_DATE_TIME_SEC_WIDTH,
                 "when");
    for (unsigned i = s.next; i-- > 0;) {
        history_rec_t r;
        if (!history_slot(sector, i, &r)) {
            shell_printf(sh, "    -  (damaged record)\n");
            continue;
        }
        char when[TZSHOW_LEN], up[16], cal[40];
        if (r.wall != HISTORY_NONE)     // in the saved zone, named (#672)
            tzshow(r.wall, TZSHOW_DATE_TIME_SEC | TZSHOW_PAD, when, sizeof(when));
        else
            snprintf(when, sizeof(when), "%-*s", TZSHOW_DATE_TIME_SEC_WIDTH, "(clock not set)");
        if (r.kind == HISTORY_KIND_RTC && r.uptime_s == HISTORY_RTC_BY_HAND) {
            shell_printf(sh, "    -  %s  rtc set by hand\n", when);
        } else if (r.kind == HISTORY_KIND_RTC) {
            timeconv_format_setup(cal, sizeof(cal), r.cal_steps, r.rtc_load);
            shell_printf(sh, "    -  %s  rtc set (%s)%s\n", when, cal,
                         r.confirmed ? "" : ", not taken");
        } else if (r.kind == HISTORY_KIND_NTS) {
            shell_printf(sh, "    -  %s  %s\n", when,
                         r.uptime_s == HISTORY_NTS_RESET ? "nts floor reset"
                                                         : "nts verified (floor)");
        } else if (r.kind == HISTORY_KIND_BOOT) {
            format_up(up, sizeof(up), r.uptime_s);
            shell_printf(sh, "%5u  %s  %-16s  %s\n", r.boot_no, when,
                         resetwhy_name((resetwhy_t)r.reason), up);
        } else {
            shell_printf(sh, "    -  (test record)\n");
        }
    }
    shell_printf(sh, "%u of %u records used%s\n", s.next, (unsigned)HISTORY_SLOTS,
                 s.damaged || s.stray ? "; some damaged (see health)" : "");
}

// `time <command line>` (#1001) is the shell's: shell_core.c drops the word and times the line.
// This runs only for `time` alone, or a quoted 'time' (not the prefix).
static void run_time(shell_t *sh, char *args) {
    (void)args;
    shell_eprintf(sh, "usage: time <command line>\n");
    shell_job_misused(sh);
}

static void run_uptime(shell_t *sh, char *args) {
    if (args && !strcmp(args, "history"))
        cmd_uptime_history(sh);
    else if (args) {
        shell_eprintf(sh, "usage: uptime [history]\n");
        shell_job_misused(sh);
    } else
        cmd_uptime(sh);
}
static void run_power(shell_t *sh, char *args) { (void)args; cmd_power(sh); }
static void run_load(shell_t *sh, char *args) {
#ifdef SOS_TEST_COMMANDS
    char *save = NULL;
    char *w1 = args ? strtok_r(args, " ", &save) : NULL;
    char *w2 = w1 ? strtok_r(NULL, " ", &save) : NULL;
    char *w3 = w2 ? strtok_r(NULL, " ", &save) : NULL;
    if (w1 && strcmp(w1, "polls") == 0 && !w3 && (!w2 || strcmp(w2, "reset") == 0) &&
        !shell_is_root(sh)) {
        // A reset would cut a measurement short, and each print is a long pass of its own.
        shell_refuse_root(sh, "load polls");
        return;
    }
    if (w1 && strcmp(w1, "polls") == 0 && !w3) {
        if (!w2) {
            cmd_load_polls(sh);
            return;
        }
        if (strcmp(w2, "reset") == 0) {
            polltime_reset(&sos_polltime, time_us_64());
            loop_stats_reset();
            shell_printf(sh, "load polls: counting from now\n");
            return;
        }
    }
    if (w1) {
        shell_eprintf(sh, "usage: load [polls [reset]]\n");
        shell_job_misused(sh);
        return;
    }
#endif
    if (args && *args) {
        shell_eprintf(sh, "usage: load\n");
        shell_job_misused(sh);
        return;
    }
    cmd_load(sh);
}
static void run_version(shell_t *sh, char *args) { (void)args; cmd_version(sh); }
static void run_mem(shell_t *sh, char *args) {
    if (!args) {
        cmd_mem(sh);
        return;
    }
#ifdef SOS_TEST_COMMANDS
    cmd_mem_test(sh, args);
#else
    shell_eprintf(sh, "usage: mem\n");
    shell_job_misused(sh);
#endif
}
static void run_bootkey(shell_t *sh, char *args) { cmd_bootkey(sh, args); }
static void run_rootsecret(shell_t *sh, char *args) { cmd_rootsecret(sh, args); }
static void run_passwd(shell_t *sh, char *args) { (void)args; cmd_passwd(sh); }
static void run_setup(shell_t *sh, char *args) { (void)args; cmd_setup(sh); }
static void run_exit(shell_t *sh, char *args) { (void)args; shell_logout(sh); }
// logout: this session; logout <n>: another one, root's to end.
static void run_logout(shell_t *sh, char *args) {
    if (args && *args)
        sshd_logout(sh, args);
    else
        shell_logout(sh);
}

// For lines such as `rm x || true`. They take any words, as elsewhere.
static void cmd_true(shell_t *sh, int argc, char **argv) {
    (void)sh, (void)argc, (void)argv;
}

static void cmd_false(shell_t *sh, int argc, char **argv) {
    (void)argc, (void)argv;
    shell_job_failed_whole(sh);
}

static void run_hostname(shell_t *sh, char *args) {
    if (!args || !*args) {
        shell_printf(sh, "hostname: %s\n", settings()->hostname);
        return;
    }
    if (!shell_require_root(sh))
        return;
    const char *err = config_check_hostname(args);
    char name[sizeof(settings()->hostname)] = {0};
    snprintf(name, sizeof(name), "%s", args);
    if (shell_change_failed(sh, err ? err : settings_set_array(hostname, name)))
        return;
    shell_log_change(sh, "config: hostname set to '%s'", name);
    shell_eprintf(sh, "sent from the next Wi-Fi connect ('wifi connect')\n");
}

#ifdef SOS_TEST_COMMANDS
// `crash brownout` (test builds only, docs/design/health.md §9.5): a real brownout reset, by
// raising the brownout detector's threshold to 1.204 V, above the core supply's 1.1 V. The reset
// puts the register back to its default (0.946 V), so the next boot is ordinary, and the boot
// says `last reset: brownout`. Like a power dip it clears the POWMAN and watchdog scratch
// registers. Refused while anything writes the card or flash: open files, a card job or a
// format, a Lua script (it writes through core 0). Flash writes are synchronous on core 0
// (flashop.h), so none is in progress while a command runs; the log files are flushed first, as
// `reboot` does.
static void crash_brownout(shell_t *sh) {
#if SOS_HAVE_FILES
    sdcard_health_t sd;
    sdcard_health_state(&sd);
#endif
    const char *busy =
#if SOS_HAVE_FILES
                       files_busy() ? "files are open (SFTP, cp, tee or a > redirection)"
                     : sd.busy ? sd.busy :
#endif
#if SOS_HAVE_LUA
                       script_host_running() ? "a script is running" :
#endif
                       NULL;
    if (busy) {
        shell_eprintf(sh, "crash brownout: refused: %s\n", busy);
        shell_job_failed(sh);
        return;
    }
    log_msg(SOS_LOG_KERN | SOS_LOG_NOTICE, "crash brownout (test): the detector's threshold raised "
            "above the core supply");
#if SOS_HAVE_FILES
    logfile_flush();
    (void)fs_sync_for_reset();          // over ext4 the lines wait in the open group until this
#endif
    // Holds the main loop on purpose, as wdog_reboot() does: the lines above reach the console
    // before the reset.
    sleep_ms(100);
    uint32_t was = powman_hw->bod;
    powman_hw->bod = POWMAN_PASSWORD_BITS | (0x11u << POWMAN_BOD_VSEL_LSB) | POWMAN_BOD_EN_BITS;
    busy_wait_ms(100);                  // the detector acts within about 40 us
    powman_hw->bod = POWMAN_PASSWORD_BITS | (was & 0xffffu);
    shell_eprintf(sh, "crash brownout: the detector didn't reset the chip (BOD 0x%08lx put back)\n",
                  (unsigned long)was);
    shell_job_failed(sh);
}
#endif

#ifdef SOS_TEST_COMMANDS
// `crash canary` (test builds only, #295): overrun a buffer in a protected function, so its stack
// canary's check fails (core/stackguard.h). The board resets at once and the next boot says
// "last reset: stack smashing detected on core 0, at 0x...". The log line is flushed first, as
// for `crash brownout`.
static void crash_canary(shell_t *sh) {
    shell_eprintf(sh, "crash canary: overrunning a stack buffer; the board resets\n");
    log_msg(SOS_LOG_KERN | SOS_LOG_NOTICE, "crash canary (test): overrunning a stack buffer");
#if SOS_HAVE_FILES
    logfile_flush();
    (void)fs_sync_for_reset();
#endif
    sleep_ms(100);
    fault_test_canary();
    shell_eprintf(sh, "crash canary: the overrun returned: this image has no stack canaries\n");
    shell_job_failed(sh);
}
#endif

#ifdef SOS_TEST_COMMANDS
// The same from core 1, as a task without a box: its fault resets the board, it isn't contained.
static volatile bool core1_done;        // memguard_test()'s answer
static void core1_memguard(void *what) { core1_done = memguard_test(what); }
static const core1_kind_t core1_memguard_kind = {
    .name = "memory test", .entry = core1_memguard, .stack = 1024,
};

static bool memguard_test_on_core1(const char *what) {
    core1_done = false;
    if (core1_start(&core1_memguard_kind, (void *)(uintptr_t)what))
        return false;
    while (core1_running())             // a fault ends this
        tight_loop_contents();
    core1_end();
    return core1_done;
}

// `crash [core1] rcp` (test builds only, #2087): a check of the redundancy coprocessor that fails. The board
// resets at once, and the next boot names what it was and where both cores were.
static void core1_rcp(void *arg) { (void)arg; fault_test_rcp(); }
static const core1_kind_t core1_rcp_kind = { .name = "rcp test", .entry = core1_rcp, .stack = 1024 };

static void crash_rcp(shell_t *sh, bool core1) {
    shell_log_change(sh, "crash: rcp asked on core %d (testing)", core1);
#if SOS_HAVE_FILES
    logfile_flush();
    (void)fs_sync_for_reset();
#endif
    sleep_ms(100);
    if (!core1) {
        fault_test_rcp();
    } else {
        const char *why = core1_start(&core1_rcp_kind, NULL);
        if (why) {
            shell_eprintf(sh, "crash core1 rcp: %s\n", why);
            shell_job_failed(sh);
            return;
        }
        while (core1_running())
            tight_loop_contents();
        core1_end();
    }
    shell_eprintf(sh, "crash rcp: nothing came of it\n");
    shell_job_failed(sh);
}

// `crash flash-off [rcp]` (test builds only): a fault while the flash can't be read, as in the middle of a write
// to it. The record must be there all the same, and the reset at once.
static void flash_off(void *nmi) { fault_test_flash_off(*(const bool *)nmi); }

static void crash_flash_off(shell_t *sh, bool nmi) {
    shell_log_change(sh, "crash: %s asked with the flash off (testing)", nmi ? "rcp" : "a fault");
#if SOS_HAVE_FILES
    logfile_flush();
    (void)fs_sync_for_reset();
#endif
    sleep_ms(100);
    (void)flashop_run(FLASHOP_HISTORY, flash_off, &nmi);
    shell_eprintf(sh, "crash flash-off: core 1 didn't stop for it\n");
    shell_job_failed(sh);
}

// `crash [core1] run-...|write-...` and `crash unguard|handlers|dma` (test builds only, docs/design/core0-mpu.md §9).
// False: not one of them.
static bool crash_memguard(shell_t *sh, const char *what) {
    if (!strcmp(what, "unguard")) {
        shell_log_change(sh, "crash: core 0's memory protection off until the next boot (testing)");
        memguard_test_off();
        return true;
    }
    // What changes handlers after the boot: the SDK's calls, and the console's UART, without its setting.
    if (!strcmp(what, "handlers")) {
        bool ok = memguard_test_handlers();
        if (!console_uart_running()) {
            console_uart_start();
            console_uart_stop();
        }
        shell_printf(sh, "crash handlers: %s\n", ok ? "changed, and ran as they should" : "wrong");
        if (!ok)
            shell_job_failed(sh);
        return true;
    }
    if (!strcmp(what, "dma")) {
        const char *bad = dmaguard_test();
        shell_printf(sh, "crash dma: %s\n", bad ? bad : "stopped where it should be");
        if (bad)
            shell_job_failed(sh);
        return true;
    }
    bool core1 = !strncmp(what, "core1 ", 6);
    if (core1)
        what += 6;
    unsigned i = 0;
    while (memguard_tests[i] && strcmp(what, memguard_tests[i]))
        i++;
    if (!memguard_tests[i])
        return false;
    shell_log_change(sh, "crash: %s asked on core %d (testing)", what, core1);
#if SOS_HAVE_FILES
    logfile_flush();
    (void)fs_sync_for_reset();
#endif
    sleep_ms(100);
    bool done = core1 ? memguard_test_on_core1(what) : memguard_test(what);
    shell_eprintf(sh, done ? "crash %s: nothing stopped it\n" : "crash %s: can't be tried here\n", what);
    shell_job_failed(sh);
    return true;
}
#endif

static void run_crash(shell_t *sh, char *args) {
    // Testing the fault record (core/fault.h): stops the firmware on purpose.
    if (!shell_require_root(sh))
        return;
#ifdef SOS_TEST_COMMANDS
    if (args && !strcmp(args, "brownout")) {
        crash_brownout(sh);
        return;
    }
    if (args && !strcmp(args, "canary")) {
        crash_canary(sh);
        return;
    }
    if (args && (!strcmp(args, "rcp") || !strcmp(args, "core1 rcp"))) {
        crash_rcp(sh, *args == 'c');
        return;
    }
    if (args && (!strcmp(args, "flash-off") || !strcmp(args, "flash-off rcp"))) {
        crash_flash_off(sh, args[9] != '\0');
        return;
    }
#ifdef SOS_PERMANENT_COMMANDS
    if (args && !strcmp(args, "keymode")) {     // a start in key mode that writes nothing
        if (!shell_require_console(sh) || shell_refused_on_trial(sh, "crash keymode"))
            return;
        shell_log_change(sh, "crash: key mode asked (testing)");
        shell_printf(sh, "restarting into key mode: open the terminal again\n");
        keymode_request((keymode_req_t){ KEYMODE_TRY, 0 });
        shell_eprintf(sh, "crash keymode: only with a terminal on USB\n");
        shell_job_failed(sh);
        return;
    }
#endif
    if (args && crash_memguard(sh, args))
        return;
#endif
    if (args) {
        shell_log_change(sh, "crash: %s asked (testing)", args);
        fault_test(args);
    }
    shell_eprintf(sh, "usage: crash fault|stack|panic|hang  (testing: stops the firmware)\n");
    shell_job_misused(sh);
}

// `reboot` and `poweroff` are root's (permissions.md §10). Until each scheduled entry has its own
// owner (step 8) cron's runner may still use them, so that a scheduled restart keeps working.
static bool restart_allowed(shell_t *sh, const char *what) {
#if SOS_HAVE_FILES
    return cron_restart_allowed(sh, what);
#else
    if (shell_is_root(sh))
        return true;
    shell_refuse_root(sh, what);
    return false;
#endif
}

// Nothing to undo for Ctrl-C: the restart comes at the end of this pass.
static bool restart_job(shell_t *sh, void *arg, bool cancel) {
    (void)arg;
    if (cancel || !restart_pending())
        return false;
    shell_job_wait_until(sh, shell_now_us() + POWEROFF_POLL_US);
    return true;
}

void shell_wait_restart(shell_t *sh) {
    shell_run_job(sh, restart_job, NULL);
}

static void run_reboot(shell_t *sh, char *args) {
    (void)args;
    if (!restart_allowed(sh, "reboot"))
        return;
#ifdef SOS_UPDATE_INSTALL
    const char *no = updrun_no_restart();
    if (no) {
        shell_eprintf(sh, "reboot: %s\n", no);
        shell_job_failed(sh);
        return;
    }
#endif
#if SOS_HAVE_FILES
    unsigned up_s;
    if (cron_reboot_refused(sh, &up_s)) {      // a scheduled task, soon after boot (#769)
        shell_eprintf(sh, "reboot: refused: up %u s, a scheduled task may reboot after %u s\n",
                      up_s, (unsigned)CRON_REBOOT_MIN_S);
        log_msg(SOS_LOG_KERN | SOS_LOG_WARNING, "reboot from a scheduled task after %u s up: "
                "refused", up_s);
        shell_job_failed(sh);
        return;
    }
#endif
    shell_eprintf(sh, "rebooting...\n");
    char who[CHAT_WHO_MAX];
    chat_who(sh, who, sizeof(who));
    log_msg(SOS_LOG_KERN | SOS_LOG_NOTICE, "reboot (from %s%s%s)", sh->io->name,
            who[0] && strcmp(who, sh->io->name) ? " " : "",
            who[0] && strcmp(who, sh->io->name) ? who : "");
    restart_request(wdog_reboot);
    shell_wait_restart(sh);
}

#if SOS_HAVE_FILES
// `sync`: what the card's file system holds back goes to the card now (over ext4, the open group
// of writes: docs/design/ext4.md §16, decision 40). Any session; silent when it worked, as
// Unix's.
static void run_sync(shell_t *sh, char *args) {
    if (args) {
        shell_eprintf(sh, "usage: sync\n");
        shell_job_misused(sh);
        return;
    }
    const char *why = sdcard_commit();
    if (why) {
        shell_eprintf(sh, "sync: not written: %s\n", why);
        shell_job_failed(sh);
    }
}
#endif

// `poweroff [--halt]`: gets the board ready to lose power (core/poweroff.h). With --halt (console
// only) the board then stops until a reset or a power cycle (wdog_halt()). The job's argument is its
// number and whether to halt, by value: a stopped one may be taken over by another.
#define POWEROFF_ARG(id, halt) ((void *)(((uintptr_t)(id) << 1) | (halt)))
static bool poweroff_job(shell_t *sh, void *arg, bool cancel) {
    unsigned id = (unsigned)((uintptr_t)arg >> 1);
    bool halt = (uintptr_t)arg & 1;
    char text[POWEROFF_TEXT_MAX];
    if (cancel) {
        shell_eprintf(sh, "poweroff: interrupted; nothing was unmounted\n");
        poweroff_cancel(id);
        return false;
    }
    poweroff_state_t st = poweroff_step(id, shell_now_us(), text, sizeof(text));
    if (st == POWEROFF_WAITING) {
        shell_job_wait_until(sh, shell_now_us() + POWEROFF_POLL_US);
        return true;
    }
    if (text[0])
        shell_eprintf(sh, "poweroff: %s\n", text);
    if (st == POWEROFF_REFUSED) {
        shell_job_failed(sh);
        return false;
    }
    if (!halt) {
        if (st == POWEROFF_READY_LOST)
            shell_job_failed(sh);
        shell_printf(sh, "%s", poweroff_warning()       // `reboot` is refused then
                         ? "the card is unmounted ('sd mount' (root) brings it back)\n"
                         : "the card is unmounted: safe to cut power ('sd mount' (root) or 'reboot' "
                           "brings the card back)\n");
        return false;
    }
    shell_printf(sh, "halted%s\n", poweroff_warning() ? ""
                     : ": safe to cut power (a reset or a power cycle starts the board)");
    log_msg(SOS_LOG_KERN | SOS_LOG_NOTICE, "halted");
    wifi_stop();
    sleep_ms(100);                      // the lines above reach the console, as reboot's do
    wdog_halt();
}

static void run_poweroff(shell_t *sh, char *args) {
    if (!restart_allowed(sh, "poweroff"))
        return;
    bool halt = args && !strcmp(args, "--halt");
    if (args && !halt) {
        shell_eprintf(sh, "usage: poweroff [--halt]\n");
        shell_job_misused(sh);
        return;
    }
    if (halt && !shell_is_console(sh)) {
        shell_eprintf(sh, "poweroff --halt: only on the serial console, as root or not ('poweroff' "
                          "alone works here: it unmounts the card and leaves the board running)\n");
        shell_job_failed(sh);
        return;
    }
    // With new firmware on trial the trial's end would never come. Damaged firmware is on trial for good:
    // warned of, not refused.
    const char *warning = poweroff_warning();
    if (halt && !warning && shell_refused_on_trial(sh, "poweroff --halt"))
        return;
    unsigned id = poweroff_begin(halt, shell_now_us());
    if (!id) {
        shell_eprintf(sh, "poweroff: another one is waiting for open files\n");
        shell_job_failed(sh);
        return;
    }
    char who[CHAT_WHO_MAX];
    chat_who(sh, who, sizeof(who));
    log_msg(SOS_LOG_KERN | SOS_LOG_NOTICE, "poweroff%s (from %s%s%s)", halt ? " --halt" : "",
            sh->io->name, who[0] && strcmp(who, sh->io->name) ? " " : "",
            who[0] && strcmp(who, sh->io->name) ? who : "");
    if (warning)
        shell_eprintf(sh, "poweroff: warning: %s\n", warning);
    char held[POWEROFF_TEXT_MAX];
    if (poweroff_waits_for(held, sizeof(held)))
        shell_eprintf(sh, "poweroff: waiting up to 10 s for %s (Ctrl-C stops)\n", held);
    shell_run_job(sh, poweroff_job, POWEROFF_ARG(id, halt));
}

// --- health: self-checks (core/health.h) ---

#ifdef SOS_TEST_COMMANDS
// `health inject <name> fail|clear` and `health inject gate keys|crypto`, test builds only: set
// a result by hand, to see the refusals of docs/design/health.md §6 on the board.
static void health_inject_cmd(shell_t *sh, const char *what, const char *how) {
    bool ok;
    if (what && how && !strcmp(what, "gate"))
        ok = health_board_inject_gate(how);
    else if (what && how && !strcmp(how, "fail"))
        ok = health_inject(what, HEALTH_FAIL, "set by hand (health inject)");
    else if (what && how && !strcmp(how, "clear"))
        ok = health_inject(what, HEALTH_PASS, "cleared by hand (health inject)");
    else
        ok = false;
    if (!ok) {
        shell_eprintf(sh, "usage: health inject <name> fail|clear | health inject gate keys|crypto\n");
        shell_job_misused(sh);
        return;
    }
    const char *name = strcmp(what, "gate") ? what : !strcmp(how, "keys") ? "inj-keys" : "inj-crypto";
    health_job_row(sh, (unsigned)health_find(name));
}

static void health_print_line(void *arg, const char *line) {
    shell_printf(arg, "%s\n", line);
}

// `health trng-dump`'s job: a read per step, when the terminal has room for its lines (two)
// and the last line. Ctrl-C stops it; trng-dump.py refuses a capture without the done line.
#define TRNG_DUMP_ROOM (2 * (TRNG_DUMP_LINE_MAX + 1) + TRNG_DUMP_TEXT_MAX)

static trng_dump_t trng_dump;

static bool trng_dump_job(shell_t *sh, void *arg, bool cancel) {
    (void)arg;
    if (cancel) {
        trng_dump_end(&trng_dump);
        shell_eprintf(sh, "trng dump: stopped by hand after %u of %u lines\n",
                      (unsigned)trng_dump.done, (unsigned)trng_dump.lines);
        return false;
    }
    if (!shell_job_room(sh, TRNG_DUMP_ROOM))
        return true;
    health_dump_step_t r = health_board_trng_dump_step(&trng_dump, health_print_line, sh);
    if (r == HEALTH_DUMP_STOPPED)
        shell_job_failed(sh);
    if (r != HEALTH_DUMP_MORE)
        trng_dump_end(&trng_dump);
    return r == HEALTH_DUMP_MORE;
}

// state-dump's lines are long (up to 256 bytes): wrapped at the terminal's usual 80 columns.
static void health_print_wrapped(void *arg, const char *line) {
    statecheck_wrap(line, STATECHECK_WRAP_COLS, health_print_line, arg);
}
#endif

static void cmd_health(shell_t *sh, char *args) {
    char row[HEALTH_ROW_MAX];
    if (!args) {
        // The features first: a check that isn't there is a feature this image lacks (decision 10).
        shell_printf(sh, "features: %s\n", SOS_FEATURE_LIST);
        health_format_header(row, sizeof(row));
        shell_printf(sh, "%s\n", row);
        for (unsigned i = 0; i < health_count(); i++)
            health_job_row(sh, i);
        shell_printf(sh, "boot checks: %u ms\n", (unsigned)health_boot_ms());
        // A trng FAIL at boot leaves the master DRBG on pico_rand (#936): said here as well as
        // in the log, so a later PASS isn't read as "seeded from the TRNG" until it reseeds.
        if (rngmaster_source() == RNGMASTER_FALLBACK)
            shell_printf(sh, "random: the master DRBG isn't on a TRNG seed the trng check stands "
                             "behind (%s); no key is made until a TRNG reseed after a trng pass\n",
                         rngmaster_fallback_why() == RNGMASTER_WHY_READ
                             ? "reading the TRNG for its seed failed" : "trng failed");
        else if (rngmaster_lost())
            shell_printf(sh, "random: the master DRBG is lost (wolfCrypt gave it up and making it "
                             "again failed): no random numbers until it is made, tried every "
                             "5 min\n");
        return;
    }
    char *w1 = strtok(args, " "), *w2 = strtok(NULL, " "), *w3 = strtok(NULL, " ");
    char *w4 = strtok(NULL, " ");
    bool run = w1 && !strcmp(w1, "run") && !w3, full = w1 && !strcmp(w1, "full") && !w2;
#ifdef SOS_TEST_COMMANDS
    bool inject = w1 && !strcmp(w1, "inject") && !w4;
    bool times = w1 && !strcmp(w1, "crypto-times") && !w2;
    bool diag = w1 && !strcmp(w1, "trng-diag") && !w2;
    bool reseed = w1 && !strcmp(w1, "reseed") && !w2;
    bool dump = w1 && !strcmp(w1, "trng-dump") && !w3;
    // What the checks of stored state and of the background tier read (docs/design/health.md
    // §9.3, §9.5). It only reads and prints no secret, so any shell may: the console may be
    // locked at its password prompt.
    if (w1 && !strcmp(w1, "state-dump") && !w2) {
        statecheck_board_dump(health_print_wrapped, sh);
        bgcheck_board_dump(health_print_wrapped, sh);
        fullcheck_board_dump(health_print_wrapped, sh);
        countcheck_board_dump(health_print_wrapped, sh);
        return;
    }
    bool walk = w1 && !strcmp(w1, "heap-walk") && !w2;
    bool fill = w1 && !strcmp(w1, "history-fill") && !w2;
    // `health fault wifi timeout|bus <n>` takes a fourth word; the others at most three.
    bool fault_wifi = w1 && !strcmp(w1, "fault") && w2 && !strcmp(w2, "wifi") &&
                      !strtok(NULL, " ");
    bool fault = w1 && !strcmp(w1, "fault") && w2 && (!w4 || fault_wifi);
#else
    bool inject = false, times = false, diag = false, walk = false, fill = false, fault = false;
    bool reseed = false, dump = false;
    (void)w4;
#endif
    if (!run && !full && !inject && !times && !diag && !walk && !fill && !fault && !reseed &&
        !dump) {
#ifdef SOS_TEST_COMMANDS
        shell_eprintf(sh, "usage: health [run [<name>] | full | reseed | trng-dump [<samples>]]\n");
#else
        shell_eprintf(sh, "usage: health [run [<name>] | full]\n");
#endif
        shell_job_misused(sh);
        return;
    }
    // They take the CPU for a while (and later phases' full checks, the card): root's.
    if (!shell_is_root(sh)) {
        shell_refuse_root(sh, "health run");
        return;
    }
#ifdef SOS_TEST_COMMANDS
    if (inject) {
        health_inject_cmd(sh, w2, w3);
        return;
    }
    // §9.7: a fault for the next run of `ram` or `image` only.
    // §9.9: driver errors counted now, as the Wi-Fi driver's hooks count them.
    if (fault) {
        if (fault_wifi && wifi_check_fault(w3, w4))
            shell_printf(sh, "counted as the driver's: health run wifi judges them\n");
        else if (!fault_wifi && !w4 && fullcheck_board_arm_fault(w2, w3))
            shell_printf(sh, "armed for the next run of %s\n", w2);
        else {
            shell_eprintf(sh, "usage: health fault ram once|twice | health fault image | "
                              "health fault wifi timeout|bus <n>\n");
            shell_job_misused(sh);
        }
        return;
    }
    // The master DRBG's hourly reseed, now (§9.11, #936): made due and run as the main loop
    // runs it, timed, for a board run's figures.
    if (reseed) {
        rngmaster_force_due();
        uint64_t t0 = time_us_64();
        rngmaster_poll_t r = rngkeys_poll();
        unsigned us = (unsigned)(time_us_64() - t0);
        shell_printf(sh, "reseed: %s in %u us; the master is on %s\n",
                     r == RNGMASTER_RESEEDED ? "done" : "failed", us,
                     rngmaster_source_name(rngmaster_source()));
        if (r != RNGMASTER_RESEEDED)
            shell_job_failed(sh);
        return;
    }
    // Raw TRNG samples for SP 800-90B's tool on the host (core/trng_dump.h): a measurement tool,
    // never used for a key. A job, a read per step, so the loop and the watchdog keep running.
    if (dump) {
        if (trng_dump_running(&trng_dump)) {    // a job still holds the counters ('jobs')
            shell_eprintf(sh, "trng dump: already running\n");
            shell_job_failed(sh);
            return;
        }
        if (health_job_running()) {
            shell_eprintf(sh, "checks are already running\n");
            shell_job_failed(sh);
            return;
        }
        char *end = NULL;
        unsigned long n = w2 ? strtoul(w2, &end, 10) : TRNG_DUMP_DEFAULT;
        if ((w2 && (!*w2 || *end || n > UINT32_MAX)) || !trng_dump_start(&trng_dump, (uint32_t)n)) {
            shell_eprintf(sh, "usage: health trng-dump [<samples>]  (1 to %u, default %u)\n",
                          TRNG_DUMP_MAX, TRNG_DUMP_DEFAULT);
            shell_job_misused(sh);
            return;
        }
        shell_run_job(sh, trng_dump_job, NULL);
        return;
    }
    // Measurements for a board run (docs/design/health.md §9.2): they hold the loop a moment.
    if (times || diag) {
        if (health_job_running()) {
            shell_eprintf(sh, "checks are already running\n");
            shell_job_failed(sh);
            return;
        }
        if (times)
            health_board_crypto_times(health_print_line, sh);
        else
            health_board_trng_diag(health_print_line, sh);
        return;
    }
    // §9.5: newlib's heap walked by hand (holds the allocator's lock up to 8 ms), and test records
    // that fill the history sector so the next boots exercise its erase.
    if (walk) {
        bgcheck_board_heap_walk(health_print_wrapped, sh);
        return;
    }
    if (fill) {
        unsigned n = history_fill();
        shell_printf(sh, "history: %u test record%s written; the next boot's record erases the "
                     "sector and keeps the newest\n", n, n == 1 ? "" : "s");
        return;
    }
#endif
    health_job_run(sh, full ? HEALTH_JOB_FULL : HEALTH_JOB_RUN, run ? w2 : NULL);
}

// --- values Tab asks for (shell.h: SHELL_VALUES_OF) ---

#if SOS_HAVE_FILES
static const shell_values_t man_topics = SHELL_VALUES_INIT(man_tab_topics);
#endif

// `health run <name>`: the checks' names, with their latest status.
static void tab_health_names(shell_t *sh, shell_value_fn fn, void *arg) {
    if (!shell_is_root(sh))
        return;
    for (unsigned i = 0; i < health_count(); i++) {
        const health_entry_t *e = health_entry(i);
        fn(e->check->name, health_status_name(e->result.status), arg);
    }
}
static const shell_values_t health_names = SHELL_VALUES_INIT(tab_health_names);

// The words Tab offers after each command (shell.h): the subcommands its parser takes.
#define END {0}
#define W(name) {name, NULL, 0}
static const shell_word_t levels[] = {
    W("err"), W("warning"), W("notice"), W("info"), W("debug"), END};
static const shell_word_t facilities[] = {
    W("none"), W("kern"), W("auth"), W("daemon"), W("user"), END};

static const shell_word_t temp_words[] = {
    {"cal", (const shell_word_t[]){{"off", NULL, SHELL_ROOT}, END}, 0},
    END};
static const shell_word_t clocks_words[] = {
#if SOS_BOARD_PLUS2
    {"sys", (const shell_word_t[]){W("150"), W("200"), W("218"), W("default"), END}, SHELL_ROOT},
    {"psram", (const shell_word_t[]){W("default"), END}, SHELL_ROOT},
#endif
    {"wifi", (const shell_word_t[]){W("default"), END}, SHELL_ROOT},
#if SOS_HAVE_FILES
    {"sd", (const shell_word_t[]){W("default"), END}, SHELL_ROOT},
#endif
    {"default", NULL, SHELL_ROOT},
    END};
static const shell_word_t facility_word[] = {{"-f", facilities, 0}, END};
static const shell_word_t dmesg_after_w[] = {{"-f", facilities, 0}, {"-T", facility_word, 0}, END};
static const shell_word_t dmesg_after_T[] = {{"-f", facilities, 0}, {"-w", facility_word, 0}, END};
static const shell_word_t dmesg_words[] = {{"-f", facilities, 0}, {"-T", dmesg_after_T, 0}, {"-w", dmesg_after_w, 0}, END};
static const shell_word_t logger_words[] = {{"-p", levels, 0}, END};
#if SOS_HAVE_FILES
static const shell_word_t rotate_words[] = {W("every"), W("at"), END};
#endif
static const shell_word_t log_words[] = {
    {"console", levels, SHELL_ROOT}, {"history", levels, SHELL_ROOT},
#if SOS_HAVE_FILES
    {"file", levels, SHELL_ROOT}, {"rotate", rotate_words, SHELL_ROOT},
#endif
    END};
#ifdef SOS_CODE_IN_FLASH
static const shell_word_t progmem_flash_words[] = {W("on"), W("off"), END};
static const shell_word_t progmem_words[] = {W("-v"), {"empty", NULL, SHELL_ROOT}, {"flash", progmem_flash_words, SHELL_ROOT}, END};
#define PROGMEM_WORDS progmem_words
#else
#define PROGMEM_WORDS NULL
#endif
#ifdef SOS_PERMANENT_COMMANDS
static const shell_word_t shred_words[] = {W("plan"), W("lock"), W("full"), END};
static const shell_word_t secure_words[] = {W("plan"), END};
static const shell_word_t bootkey_words[] = {
    {"add", NULL, SHELL_CONSOLE},
    {"revoke", (const shell_word_t[]){W("0"), W("1"), W("2"), W("3"), END}, SHELL_CONSOLE}, END};
#define BOOTKEY_WORDS bootkey_words
#else
#define BOOTKEY_WORDS NULL
#endif
static const shell_word_t config_words[] = {{"reset", NULL, SHELL_CONSOLE}, END};
static const shell_word_t sensitivities[] = {W("0"), W("1"), W("2"), W("3"), END};
static const shell_word_t glitch_words[] = {
    {"watch", sensitivities, SHELL_ROOT}, {"on", sensitivities, SHELL_ROOT},
    {"off", NULL, SHELL_ROOT},
    {"default", NULL, SHELL_ROOT}, {"trig", NULL, SHELL_ROOT}, END};
static const shell_word_t rootsecret_words[] = {
    {"forget", NULL, SHELL_CONSOLE},
#ifdef SOS_BURN_IMAGE
    {"burn", (const shell_word_t[]){W("plan"), W("rehearse"), END}, SHELL_CONSOLE},
#endif
    END};
#if SOS_HAVE_FILES
static const shell_word_t sd_group_words[] = {
    {"mode", (const shell_word_t[]){W("off"), W("close"), W("sync"), W("default"), END},
     SHELL_ROOT},
    {"size", (const shell_word_t[]){W("default"), END}, SHELL_ROOT},
    {"age", (const shell_word_t[]){W("default"), END}, SHELL_ROOT},
    {"blocks", (const shell_word_t[]){W("default"), END}, SHELL_ROOT},
    {"default", NULL, SHELL_ROOT},
    END};
static const shell_word_t sd_words[] = {
    W("info"),
    {"test", NULL, SHELL_ROOT},
    {"format", (const shell_word_t[]){
        {"plain", (const shell_word_t[]){
            {"erase", (const shell_word_t[]){W("inodes"), END}, 0}, W("inodes"), END}, 0},
        {"erase", (const shell_word_t[]){W("inodes"), END}, 0}, W("inodes"), END}, SHELL_ROOT},
    {"adopt", NULL, SHELL_ROOT},
    {"mount", NULL, SHELL_ROOT},
    {"unmount", NULL, SHELL_ROOT},
    {"check", (const shell_word_t[]){W("fix"), END}, SHELL_ROOT},
    {"trim", (const shell_word_t[]){W("dry"), END}, SHELL_ROOT},
    {"health", NULL, SHELL_ROOT},
    {"bench", (const shell_word_t[]){
        {"erase", (const shell_word_t[]){W("whole"), END}, 0},
        {"whole", (const shell_word_t[]){W("erase"), END}, 0}, END}, SHELL_ROOT},
    {"group", sd_group_words, 0},
#ifdef SOS_TEST_COMMANDS
    {"fault", (const shell_word_t[]){W("fail"), W("reboot"), W("read"), W("off"), END},
     SHELL_ROOT},
#endif
    END};
#endif
#if SOS_HAVE_LUA
// -p and -m <size> in either order (script_opts.h, #1137): -m offers sizes, never paths (a size not
// listed completes nothing after it), and each option offers the other.
#if SOS_HAVE_FILES
#define LUA_FILE_FLAGS SHELL_PATH
static const shell_word_t lua_pm_words[] = {W("-e"), {"-b", NULL, SHELL_PATH}, END};
#else // no script files: lua_command() refuses <file> and -b
#define LUA_FILE_FLAGS 0
static const shell_word_t lua_pm_words[] = {W("-e"), END};
#endif
#define LUA_SIZES(next)                                                                         \
    (const shell_word_t[]) {                                                                    \
        {"128K", next, LUA_FILE_FLAGS}, {"512K", next, LUA_FILE_FLAGS},                         \
            {"2M", next, LUA_FILE_FLAGS}, {"4M", next, LUA_FILE_FLAGS}, END                     \
    }
static const shell_word_t lua_p_words[] = {
    W("-e"),
#if SOS_HAVE_FILES
    {"-b", NULL, SHELL_PATH},
#endif
    {"-m", LUA_SIZES(lua_pm_words), 0}, END};
static const shell_word_t lua_m_words[] = {
    W("-e"),
#if SOS_HAVE_FILES
    {"-b", NULL, SHELL_PATH},
#endif
    {"-p", lua_pm_words, LUA_FILE_FLAGS}, END};
static const shell_word_t lua_words[] = {W("-e"),
#if SOS_HAVE_FILES
                                         {"-b", NULL, SHELL_PATH},
#endif
                                         {"-p", lua_p_words, LUA_FILE_FLAGS},
                                         {"-m", LUA_SIZES(lua_m_words), 0},
                                         END};
#endif
#if !SOS_HAVE_PROGRAMS_ONLY
static const shell_word_t url_start[] = {{"https://", NULL, SHELL_NOSPACE}, END};
static const shell_word_t http_words[] = {
    {"get", url_start, 0}, {"head", url_start, 0}, {"post", url_start, 0}, END};
#endif
#ifdef SOS_TEST_COMMANDS
static const shell_word_t mem_hold_psram_words[] = {W("leave"), END};
static const shell_word_t mem_hold_words[] = {
    W("leave"), W("holes"), {"psram", mem_hold_psram_words, 0}, END};
static const shell_word_t mem_release_words[] = {W("first"), END};
static const shell_word_t mem_stack_words[] = {W("reset"), W("sync"), END};
static const shell_word_t mem_limit_value_words[] = {W("default"), END};
static const shell_word_t mem_limit_words[] = {
    {"lua", mem_limit_value_words, 0}, {"lua-psram", mem_limit_value_words, 0},
    {"tar", mem_limit_value_words, 0}, {"gzip-window", mem_limit_value_words, 0},
    {"gzip-mem", mem_limit_value_words, 0}, {"ext4-cache", mem_limit_value_words, 0},
    {"ext4-budget", mem_limit_value_words, 0}, {"edit", mem_limit_value_words, 0}, W("reset"),
    END};
static const shell_word_t mem_words[] = {
    {"hold", mem_hold_words, SHELL_ROOT}, {"release", mem_release_words, SHELL_ROOT},
    {"largest", NULL, SHELL_ROOT}, {"stack", mem_stack_words, SHELL_ROOT},
    {"limit", mem_limit_words, SHELL_ROOT}, END};
#endif
static const shell_word_t health_words[] = {
    {"run", SHELL_VALUES_OF(health_names), SHELL_ROOT},
    {"full", NULL, SHELL_ROOT},
#ifdef SOS_TEST_COMMANDS
    {"inject", NULL, SHELL_ROOT | SHELL_HIDDEN},
    {"state-dump", NULL, SHELL_HIDDEN},
    {"heap-walk", NULL, SHELL_ROOT | SHELL_HIDDEN},
    {"history-fill", NULL, SHELL_ROOT | SHELL_HIDDEN},
    {"trng-dump", NULL, SHELL_ROOT | SHELL_HIDDEN},
#endif
    END};
static const shell_word_t crash_words[] = {W("fault"), W("stack"), W("panic"), W("hang"),
#ifdef SOS_TEST_COMMANDS
                                           W("brownout"), W("canary"), W("rcp"), W("flash-off"), W("run-heap"), W("run-stack"),
                                           W("run-static"), W("run-psram"), W("write-vectors"),
                                           W("write-code"), W("write-image"), W("unguard"),
                                           W("handlers"), W("dma"),
#ifdef SOS_PERMANENT_COMMANDS
                                           W("keymode"),
#endif
#endif
                                           END};
static const shell_word_t uptime_words[] = {W("history"), END};
static const shell_word_t poweroff_words[] = {{"--halt", NULL, SHELL_CONSOLE}, END};
#ifdef SOS_TEST_COMMANDS
static const shell_word_t load_polls_words[] = {W("reset"), END};
static const shell_word_t load_words[] = {
    {"polls", load_polls_words, SHELL_ROOT | SHELL_HIDDEN}, END};
#define LOAD_WORDS load_words
#else
#define LOAD_WORDS NULL
#endif

static const shell_cmd_t commands[] = {
    {"help", run_help, NULL, NULL, 0},
    {"?", run_help, NULL, NULL, SHELL_HIDDEN},
    {"uptime", run_uptime, NULL, uptime_words, 0},
    {"load", run_load, NULL, LOAD_WORDS, 0},
    {"jobs", NULL, shell_jobs_command, NULL, SHELL_SCREEN},     // job control: the foreground's
    {"kill", NULL, kill_command, NULL, 0},
    {"fg", NULL, shell_fg_command, NULL, SHELL_SCREEN},
    {"bg", NULL, shell_bg_command, NULL, SHELL_SCREEN},
    {"temp", cmd_temp, NULL, temp_words, 0},
    {"clocks", clocks_command, NULL, clocks_words, 0},
    {"ps", NULL, ps_command, NULL, 0},
#ifdef SOS_TEST_COMMANDS
    {"core1", NULL, core1_command, NULL, SHELL_HIDDEN | SHELL_ROOT},
#endif
    {"power", run_power, NULL, NULL, 0},
    {"version", run_version, NULL, NULL, 0},
    {"timectl", timectl_command, NULL, timectl_words, 0},
    {"time", run_time, NULL, NULL, SHELL_PREFIX},
    {"sudo", NULL, sudo_command, NULL, SHELL_PREFIX | SHELL_SCREEN},    // at the prompt: run_line()
    {"tls", tls_command, NULL, tls_words, 0},
    {"nts", nts_command, NULL, nts_words, 0},
#ifdef SOS_TEST_COMMANDS
    {"mem", run_mem, NULL, mem_words, 0},
#else
    {"mem", run_mem, NULL, NULL, 0},
#endif
    {"net", net_command, NULL, NULL, 0},
    {"ping", ping_command, NULL, SHELL_VALUES_OF(ping_hosts), 0},
    {"attach", NULL, attach_command, SHELL_VALUES_OF(attach_labels), SHELL_SCREEN},
    {"who", chat_cmd_who, NULL, NULL, 0},
    {"wall", chat_cmd_wall, NULL, NULL, 0},
    {"chat", chat_cmd_chat, NULL, NULL, SHELL_SCREEN},          // its room is the screen's
    {"dmesg", NULL, cmd_dmesg, dmesg_words, SHELL_ROOT},
    {"logger", cmd_logger, NULL, logger_words, 0},
    {"log", cmd_log, NULL, log_words, 0},
    {"config", cmd_config, NULL, config_words, 0},
    {"glitch", cmd_glitch, NULL, glitch_words, 0},
    {"health", cmd_health, NULL, health_words, 0},
#ifdef SOS_PSRAM_TEST
    {"psram", psram_command, NULL, NULL, SHELL_ROOT},     // docs/design/psram.md §8
#endif
#ifdef SOS_SAMPLER
    {"sample", sample_command, NULL, NULL, SHELL_ROOT},   // docs/design/code-placement.md §3
#endif
    {"bootkey", run_bootkey, NULL, BOOTKEY_WORDS, 0},
#ifdef SOS_PERMANENT_COMMANDS
    {"secure", run_secure, NULL, secure_words, 0},
    {"shred", shred_command, NULL, shred_words, SHELL_ROOT | SHELL_SCREEN},   // the prompt's only
#endif
#if SOS_HAVE_SLOTS
    {"update", NULL, update_command, NULL, SHELL_ROOT | UPDATE_FLAGS},
#endif
    {"rootsecret", run_rootsecret, NULL, rootsecret_words, 0},
    {"key", key_command, NULL, key_words, 0},
    {"user", user_command, NULL, user_words, 0},
    {"group", group_command, NULL, group_words, 0},
    {"id", id_command, NULL, SHELL_VALUES_OF(user_name_values), 0},
    {"whoami", NULL, whoami_command, NULL, 0},
    {"groups", NULL, groups_command, SHELL_VALUES_OF(user_name_values), 0},
#if SOS_HAVE_FILES
    {"which", NULL, shell_which, NULL, 0},      // what a name runs: a built-in or a script (run-by-name.md §8)
#endif
    {"wifi", wifi_command, NULL, wifi_words, 0},
    {"hostname", run_hostname, NULL, NULL, 0},
#if SOS_HAVE_FILES
    {"sd", sdcard_command, NULL, sd_words, 0},
#endif
#if SOS_HAVE_LUA
    {"lua", NULL, lua_command, lua_words, SHELL_PATH | SHELL_STDIN},
#endif
#if SOS_HAVE_NATIVE
    {"native", NULL, native_command, NULL, SHELL_PATH | SHELL_STDIN},
    {"progmem", NULL, progmem_command, PROGMEM_WORDS, 0},
#endif
#if SOS_HAVE_PYTHON
    {"python", NULL, python_command, NULL, SHELL_PATH | SHELL_STDIN},
#endif
#if SOS_HAVE_FILES
#if !SOS_HAVE_PROGRAMS_ONLY             // byname.h
    {"edit", NULL, edit_command, NULL, SHELL_PATH | SHELL_GLOB | SHELL_SCREEN},
#endif
    {"more", NULL, view_command, NULL, SHELL_PATH | SHELL_GLOB | SHELL_SCREEN},
#if !SOS_HAVE_PROGRAMS_ONLY
    // `less` is `more` (#989): shell_words_alias() makes it "more" before this table is asked;
    // the entry is for Tab. Not in `help` (the user's decision, 2026-12-06).
    {"less", NULL, view_command, NULL, SHELL_PATH | SHELL_GLOB | SHELL_SCREEN},
#endif
#endif
#if !SOS_HAVE_PROGRAMS_ONLY
    {"watch", NULL, watch_command, NULL, SHELL_SCREEN | SHELL_KEEPS},
#endif
#if defined(SOS_TEST_COMMANDS) && SOS_HAVE_FILES
    {"k1time", NULL, k1time_command, NULL, SHELL_ROOT | SHELL_HIDDEN},  // core/k1time.c
#endif
#if SOS_HAVE_FILES
    {"man", man_command, NULL, SHELL_VALUES_OF(man_topics), SHELL_SCREEN},
#endif
#if !SOS_HAVE_PROGRAMS_ONLY
    {"http", http_command, NULL, http_words, 0},
#endif
    {"fetch", NULL, fetch_command, NULL, SHELL_PATH},
    {"passwd", run_passwd, NULL, NULL, SHELL_CONSOLE | SHELL_SAVES},
    {"pin", pin_command, NULL, NULL, SHELL_ROOT},
    {"setup", run_setup, NULL, NULL, SHELL_CONSOLE},
    {"logout", run_logout, NULL, NULL, SHELL_SCREEN},     // ends the session: the foreground's
    {"clear", clear_command, NULL, NULL, 0},
    {"exit", run_exit, NULL, NULL, SHELL_SCREEN},
    {"crash", run_crash, NULL, crash_words, SHELL_ROOT | SHELL_HIDDEN},
    {"grep", NULL, run_grep, NULL, SHELL_PATH | SHELL_GLOB},       // also stages: Tab offers them after "| "
    {"head", NULL, run_head, NULL, SHELL_PATH | SHELL_GLOB},
#if SOS_HAVE_FILES
    {"tee", run_tee, NULL, NULL, SHELL_HIDDEN},
#endif
    {"wc", NULL, run_wc, NULL, SHELL_PATH | SHELL_GLOB},
    {"true", NULL, cmd_true, NULL, 0},
    {"false", NULL, cmd_false, NULL, 0},
#if SOS_HAVE_FILES
    {"sync", run_sync, NULL, NULL, 0},
#endif
    {"poweroff", run_poweroff, NULL, poweroff_words, 0},
    {"reboot", run_reboot, NULL, NULL, 0},
    END};
#undef W
#undef END

static const shell_cmd_t *const command_tables[] = {commands, info_commands, console_commands, fw_commands,
                                                      route_commands,
                                                      sshc_commands,
#if SOS_HAVE_FILES
                                                      sftpc_commands,
                                                      files_commands, ls_commands, rm_commands,
                                                      du_commands, find_commands, cmp_commands, modes_commands, tail_commands,
                                                      sums_commands, verify_commands, signkey_commands, sign_commands,
                                                      script_commands, cron_commands,
                                                      gzip_commands, pkg_commands,
#if !SOS_HAVE_PROGRAMS_ONLY
                                                      tar_commands, unzip_commands,
#endif
#endif
#if SOS_HAVE_HTTPD
                                                      httpd_commands,
#endif
#if SOS_HAVE_WIREGUARD
                                                      wg_commands,
#endif
#if SOS_HAVE_NATIVE
                                                      make_commands,
                                                      secret_commands,
#endif
                                                      NULL};

// Debug builds, once at startup: every command has one handler, and those that take paths take
// words (shell.h). The host tests check files_commands; this checks commands[] too.
static void check_tables(void) {
#ifndef NDEBUG
    const shell_cmd_t *bad = shell_tables_check(command_tables);
    if (bad)
        log_msg(SOS_LOG_KERN | SOS_LOG_ERR, "shell: command `%s` breaks the table rule (one of "
                "run and runv; runv for SHELL_PATH and SHELL_GLOB; SHELL_GLOB_DEST with SHELL_GLOB)",
                bad->name);
#endif
}

const shell_cmd_t *const *shell_all_tables(void) {
    return command_tables;
}

const shell_cmd_t *const *shell_command_tables(const shell_t *sh) {
    if (sh->io->console && login_locked())        // nothing to offer before the password
        return NULL;
    return command_tables;
}

void shell_page(shell_t *sh, const char *name, char *text, size_t len) {
    edit_view_take(sh, name, text, len);
}

bool shell_page_growing(shell_t *sh, const char *name, char *text, size_t len) {
    return edit_view_growing(sh, name, text, len);
}

bool shell_execute(shell_t *sh, int argc, char **argv) {
    // The console's lock was checked on the raw line (run_line(), login_gate()); the rights of
    // the words are checked by shell_dispatch(), which looks the command up in the tables.
    if (byname_passed_on(argc, argv))           // false: then it is looked for as a program
        return false;
    return shell_dispatch(sh, command_tables, argc, argv);   // false: run_line() says so
}
