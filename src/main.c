// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include <stdio.h>
#include <time.h>

#include "hardware/structs/watchdog.h"
#include "hardware/sync.h"
#include "pico/cyw43_arch.h"
#include "pico/stdio/driver.h"
#include "pico/stdlib.h"
#include "tusb.h"

#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssl/wolfcrypt/wc_port.h>
#include <wolfssh/ssh.h>

#include "chat/chat.h"
#include "core/board.h"
#include "core/fault.h"
#include "core/clocks.h"
#include "core/glitchdet.h"
#include "core/heap.h"
#include "core/ledpat.h"
#include "core/history.h"
#include "core/resetwhy.h"
#include "core/restart.h"
#include "core/health.h"
#include "core/keyprov.h"
#include "core/log.h"
#include "core/loophold.h"
#include "core/failflash.h"
#include "core/rngkeys.h"
#include "core/otplock.h"
#include "core/rootsource.h"
#include "core/consoleonly.h"
#include "core/core1.h"
#include "core/core1_tick.h"
#include "core/cryptoheap.h"
#if SOS_BOARD_PLUS2
#include "core/psheap.h"
#include "core/psheap_board.h"
#endif
#include "core/sensors.h"
#include "core/settings.h"
#ifdef SOS_PERMANENT_COMMANDS
#include "core/keymode_board.h"
#include "core/shred_board.h"
#endif
#include "core/stackguard.h"
#include "core/stackmon.h"
#ifdef SOS_UPDATE_INSTALL
#include "core/updrun.h"
#endif
#include "core/wdog.h"
#include "core/load.h"
#include "core/dmaguard.h"
#include "core/memguard.h"
#include "core/loopwake.h"
#include "core/meter.h"
#include "core/pwrbtn.h"
#ifdef SOS_TEST_COMMANDS
#include "core/memhold.h"
#include "core/polltime.h"
#endif
#if SOS_HAVE_FILES
#include "cron/cron.h"
#include "core/logfile.h"
#include "files/card_job.h"
#include "files/cardkey.h"
#include "files/sdcard.h"
#include "fs/fs.h"
#include "fs/fs_ext4.h"
#include "core/mailkey.h"
#endif
#if SOS_HAVE_HTTPD
#include "httpd/httpd.h"
#endif
#include "net/fw_cmd.h"
#include "net/route_cmd.h"
#if SOS_HAVE_WIREGUARD
#include "net/wg.h"
#endif
#include "make/make.h"
#include "native/native.h"
#if SOS_HAVE_LUA
#include "lua/lua_core1.h"
#include "script/script_host.h"
#include "lua/lua_lang.h"
#endif
#include "net/netrand.h"
#include "net/wifi.h"
#include "net/wifi_ap.h"
#include "shell/console_hold.h"
#include "shell/console_uart.h"
#include "shell/login.h"
#include "shell/pin_cmd.h"
#include "shell/shell.h"
#include "ssh/hostkey.h"
#include "ssh/sshc_run.h"
#include "ssh/sshd.h"
#include "time/nts.h"
#include "time/timesync.h"
#include "time/tzshow.h"
#include "tls/tls.h"

// Where the main loop is, kept over a watchdog reset (core/loophold.h). The crash record has scratch
// registers 0-3, the SDK's reboots 4, and 5-7 only for one to an address, which SOS doesn't use.
#define LOOP_WORD watchdog_hw->scratch[7]

// A part of the main loop starts: marked, and in test builds timed too (core/polltime.h, `load polls`).
#ifdef SOS_TEST_COMMANDS
#define POLL_TIME(part) polltime_mark(&sos_polltime, loophold_name(LOOP_##part), time_us_64())
#else
#define POLL_TIME(part) ((void)0)
#endif
#define POLL_MARK(part) \
    do { \
        LOOP_WORD = LOOPHOLD_WORD(LOOP_##part); \
        loophold_mark(&sos_loophold, LOOP_##part, time_us_32()); \
        POLL_TIME(part); \
    } while (0)

// Minutes without a key typed after which an open console locks itself. 0: never. A CMake
// setting (-DSOS_CONSOLE_IDLE_LOCK_MIN=..., or local.cmake).
#ifndef SOS_CONSOLE_IDLE_LOCK_MIN
#define SOS_CONSOLE_IDLE_LOCK_MIN 10
#endif

// How often the USB terminal's line state (DTR) is looked at while the console is logged in: it
// has no interrupt, and a terminal gone for LOGIN_DISCONNECT_MS locks the console.
#define CONSOLE_LINE_POLL_US 100000u

// --- console -------------------------------------------------------------------------------------

// The USB/UART console shell. stdio already translates "\n" to "\r\n".
// The gate. The console is stdio (USB and UART), and so is every printf in the libraries this
// firmware is built from: the Wi-Fi driver, for one, prints its firmware banner and the MAC
// address at boot. A locked console must show none of that (issue #64), and the log's hold
// only covers what goes through the log. So while the console is locked, stdio as a whole is
// closed: the SDK sends output only to the driver selected with stdio_filter_driver(), and this
// one is never registered, so nothing is sent anywhere and nothing is read. The shell's own
// reads and writes below open the gate for just as long as they take.
static stdio_driver_t console_gate;

static void console_gate_set(bool closed) {
    stdio_filter_driver(closed ? &console_gate : NULL);
}

static int console_read(void *ctx, char *buf, int len) {
    (void)ctx;
    int n = 0;
    int c;
    console_gate_set(false);
    while (n < len && (c = getchar_timeout_us(0)) != PICO_ERROR_TIMEOUT)
        buf[n++] = (char)c;
    console_gate_set(login_locked());
    if (n)
        login_activity();               // someone is typing: the idle lock starts over
    return n;
}

static void console_write(void *ctx, const char *buf, int len) {
    (void)ctx;
    console_gate_set(false);
    stdio_put_string(buf, len, false, true);    // not stdout: newlib would keep a 1 KB buffer for it
    console_gate_set(login_locked());
}

static void console_logout(void *ctx);

static const shell_io_t console_io = {
    .name = "console",
    .read = console_read,
    .write = console_write,
    .logout = console_logout,   // locks the console again (shell/login.h)
    .crlf = false,
    .write_space = console_usb_space,
    .room_wake = console_usb_wake,
    .console = true,            // physical access: the channel of a root shell (shell_is_root())
};

static shell_t console_shell;   // io is NULL until shell_bind(): the log won't redraw before that

static void console_logout(void *ctx) {
    (void)ctx;
    login_lock(&console_shell);
}

// --- log hooks -----------------------------------------------------------------------------------

static uint64_t log_now(void) { return time_us_64(); }
static bool log_in_irq(void) { return __get_current_exception() != 0; }
static uint32_t log_lock(void) { return save_and_disable_interrupts(); }
static void log_unlock(uint32_t saved) { restore_interrupts(saved); }
static void log_write(const char *s, size_t n) { console_write(NULL, s, (int)n); }
static void log_hide(void) { shell_hide_input(&console_shell); }
static void log_show(void) { shell_show_input(&console_shell); }
// Nothing is printed while a full-screen program (the editor) has the console, nor while the
// console is locked: log lines can name networks, addresses and users. They wait in the history
// and are printed after a login. The console counts as locked from power-on until the boot code
// knows whether a password is set (shell/login.h), so boot messages wait too.
static bool log_hold(void) { return shell_raw_mode(&console_shell) || login_locked(); }

static const log_hooks_t log_hooks = {
    log_now, log_in_irq, log_lock, log_unlock, log_write, log_hide, log_show, log_hold,
};

// --- chat hooks ----------------------------------------------------------------------------------

static uint64_t chat_now(void) { return time_us_64(); }

// Message times: hours and minutes in the saved zone, marked with its abbreviation ("14:03 CET",
// "14:03 UTC" with none set), or time since boot before the clock is set.
static void chat_stamp(char *buf, size_t len) {
    if (timesync_clock_set()) {
        tzshow((int64_t)time(NULL), TZSHOW_TIME, buf, (unsigned)len);
    } else {
        uint64_t m = time_us_64() / 60000000;
        snprintf(buf, len, "+%lluh%02llum", m / 60, m % 60);
    }
}
_Static_assert(CHAT_STAMP_MAX >= 6 + TZRULE_ABBR_MAX, "a chat stamp holds any zone's time");

_Static_assert(TZSHOW_RULE_MAX >= CONFIG_TZ_RULE_MAX, "tzshow keeps the whole saved rule");

// The saved zone's rule for times shown on screen (time/tzshow.h): "" with none set. A rule
// without a name isn't a zone (`timectl zone utc` clears both), as Lua's sos.zone() reads it.
static const char *saved_tz_rule(void) {
    const sos_config_t *c = settings();
    return c->tz_name[0] ? c->tz_rule : "";
}

static const chat_hooks_t chat_hooks = { chat_now, chat_stamp, 0 };  // 0: CHAT_PER_SEC

// The reasons worth a line of their own (core/resetwhy.h): a power-on, a reboot or the reset pin
// is ordinary, and the glitch detector's reset is reported by glitchdet_start() with what it kept.
static void log_last_reset(void) {
    const char *kept = loophold_kept(LOOP_WORD);
    LOOP_WORD = LOOPHOLD_WORD(LOOP_START);          // until the loop runs
    switch (resetwhy()) {
    case RESETWHY_FAULT:
    case RESETWHY_STACK_SMASH:
        log_msg(SOS_LOG_KERN | SOS_LOG_ERR, "last reset: %s", resetwhy_text());
        break;
    case RESETWHY_WATCHDOG:
        if (kept && kept != loophold_name(LOOP_START))      // else before the loop ran
            log_msg(SOS_LOG_KERN | SOS_LOG_WARNING, "last reset: watchdog timeout; the main loop was "
                    "in %s", kept);
        else
            log_msg(SOS_LOG_KERN | SOS_LOG_WARNING, "last reset: watchdog timeout");
        break;
    case RESETWHY_BROWNOUT:
        log_msg(SOS_LOG_KERN | SOS_LOG_WARNING, "last reset: brownout (core supply under 0.95 V)");
        break;
    case RESETWHY_DEBUGGER:
    case RESETWHY_UNKNOWN:
        log_msg(SOS_LOG_KERN | SOS_LOG_WARNING, "last reset: %s", resetwhy_text());
        break;
    default:
        break;
    }
}

// --- main ----------------------------------------------------------------------------------------

// The USB device configured or unconfigured by a host (TinyUSB's callbacks, from its task; the
// SDK's stdio_usb defines neither). A pulled cable isn't seen by itself (VBUS detection is forced
// on), but the next host's enumeration is: the main loop locks an open console on each change.
static volatile uint32_t usb_link_events;
void tud_mount_cb(void) { console_usb_mounted(); usb_link_events++; loop_wake(WAKE_CONSOLE); }
void tud_umount_cb(void) { usb_link_events++; loop_wake(WAKE_CONSOLE); }

// The main loop's sleep (core/loopwake.h): the SDK's clock, and one wait for an event or until
// the time. The first wait of a sleep adds an alarm, whose interrupt ends with __sev(), so it can
// return early; loop_sleep() checks again. With the alarm pool full it busy-waits, as sleep_ms().
static uint64_t loop_clock(void) {
    return time_us_64();
}

static void loop_wait(uint64_t until_us) {
    (void)best_effort_wfe_or_timeout(from_us_since_boot(until_us));
}

// `load`'s core 1 figure (core/load.h): sampled on a timer of its own while a task runs, every
// CORE1_SAMPLE_US, not once a pass: the loop sleeps far longer than a pass now, and a pass's
// sample would weigh the whole sleep (wake-on-event.md §7, phase 3). Its alarm wakes the loop's
// wait, which finds no wake bits and waits again.
#define CORE1_SAMPLE_US 10000
static repeating_timer_t core1_timer;
static bool core1_timing;
static volatile uint32_t core1_busy_us;     // added by the timer, taken by the pass

static bool core1_sample(repeating_timer_t *t) {
    (void)t;
    if (core1_task.state == CORE1_RUNNING && core1_pulse.waiting == CORE1_WAIT_NONE) {
        core1_busy_us += CORE1_SAMPLE_US;   // nothing interrupts this: the pass's take retries
        meter_core1_sample(CORE1_SAMPLE_US);
        core1_sampled(CORE1_SAMPLE_US);
    }
    return true;
}

// For `time` (core/meter.h): whose allocation is it?
meter_where_t meter_where(void) {
    return __get_current_exception() ? METER_INTERRUPT
           : get_core_num() ? METER_CORE1 : METER_CORE0;
}

#if SOS_HAVE_FILES
// For `time` (core/meter.h). The low halves: single loads, and only differences count.
bool meter_card_sectors(uint32_t *read, uint32_t *written) {
    if (card_job_name())
        return false;
    *read = (uint32_t)sdstat.since_boot.sectors_read;
    *written = (uint32_t)sdstat.since_boot.sectors_written;
    return true;
}
#endif

// Core 1's busy time since the last call; the timer runs while a task may.
static uint32_t core1_take(void) {
    bool running = core1_running();
    if (running && !core1_timing) {
        core1_timing = add_repeating_timer_us(-CORE1_SAMPLE_US, core1_sample, NULL, &core1_timer);
    } else if (!running && core1_timing) {
        cancel_repeating_timer(&core1_timer);
        core1_timing = false;
    }
    return __atomic_exchange_n(&core1_busy_us, 0, __ATOMIC_RELAXED);
}

// Console input arrived (USB: the stdio worker interrupt, while unread input waits; UART: the RX
// interrupt, off until the console reads). Wakes the loop, and ends a batch step in favour of the
// typing (wake-on-event.md §3.3, §3.5).
static void console_input(void *param) {
    (void)param;
    loop_wake(WAKE_CONSOLE);
}

// Console input that the console hasn't read yet, for loop_step_more(): a keystroke that came
// before a batch step began still ends it, until the console's poll reads it. The counts are read
// without the stdio lock: a hint. USB input counts only with a terminal attached (DTR): stdio
// reads it only then, and bytes a host left without DTR would otherwise hold every batch step on
// the board to a round a pass until a terminal came.
static bool console_typing(uint32_t own) {
    (void)own;                          // the console's own input counts too: it may be a Ctrl-C
    if (stdio_usb_connected() && tud_cdc_available())
        return true;
    return console_uart_typed();
}

// The pass just ended took too long. Not inlined: the line isn't on main()'s stack, under everything.
static __attribute__((noinline)) void say_loop_held(void) {
    char line[LOOPHOLD_LINE];
    if (loophold_line(&sos_loophold, (uint32_t)(time_us_64() / 60000000u), line))
        log_msg(SOS_LOG_KERN | SOS_LOG_WARNING, "%s", line);
}

int main(void) {
    stackmon_paint();
    glitchdet_boot();                   // why we last reset, before anything else changes it
#ifdef SOS_PERMANENT_COMMANDS
    keymode_boot();                     // asked for before the restart? For this start only
    shred_board_early();                // a `shred` to finish?
    otplock_boot(keymode_pages() | shred_board_pages());    // OTP read-only, before anything from outside is read
#else
    otplock_boot(0);                    // OTP read-only, before anything from outside is read
#endif
    console_board_init(console_input);  // USB; the UART once its setting can be read
    loop_typing_check(LOOP_TYPING_CONSOLE, console_typing);
    console_gate_set(true);             // the console is locked until shell/login.c says otherwise

    // Give a USB serial console a moment to attach so boot messages aren't lost.
    for (int i = 0; i < 20 && !stdio_usb_connected(); i++)
        sleep_ms(100);
    log_init(&log_hooks);
    log_msg(SOS_LOG_KERN | SOS_LOG_NOTICE, "SOS booting");
    otplock_report();
#ifdef SOS_PERMANENT_COMMANDS
    keymode_report();
#endif

    // Covers the rest of boot too: a hang there resets and retries instead of sitting dead.
    fault_boot();
    memguard_boot();                    // from here on RAM isn't run, nor code written (needs fault_boot())
    dmaguard_boot();                    // nor by the DMA: before the card and Wi-Fi take their channels
    wdog_start();
    resetwhy_boot();                    // why the chip reset: after the fault record and the watchdog
    log_last_reset();
#ifdef SOS_UPDATE_INSTALL
    updrun_boot();                      // on trial? Before anything is written to flash
#endif
#ifdef SOS_PERMANENT_COMMANDS
    if (!keymode_wanted())              // on trial after all: no page stays open
        otplock_boot(shred_board_pages());
#endif
    if (!stackguard_from_trng())        // seeded before main() (core/stackguard.h)
        log_msg(SOS_LOG_KERN | SOS_LOG_WARNING, "stack guard: the TRNG gave no bits at boot; "
                "seeded from the ring oscillator and the timer instead");

    // System clock from the RTC, before anything that might want the time.
    timesync_boot();
#ifdef SOS_PERMANENT_COMMANDS
    if (!shred_board_pending())
#endif
        history_boot();                 // this boot's record, with the time if the RTC had it

#ifdef SOS_PERMANENT_COMMANDS
    if (shred_board_pending())
        shred_board_memory();           // what the run before left in RAM
#endif
    heap_init();                        // free() gives the top back from 8 KB
    cryptoheap_init();                  // wolfSSL heap accounting, before any allocation
#if SOS_BOARD_PLUS2
    if (psheap_board_init())            // the PSRAM pool, before anything asks for it
        log_msg(SOS_LOG_KERN | SOS_LOG_INFO, "PSRAM: a pool of %u KB",
                (unsigned)(psheap_size() / 1024));
    else
        log_msg(SOS_LOG_KERN | SOS_LOG_WARNING, "PSRAM: none found; large blocks use SRAM");
#endif
    tls_init();                         // and TLS connections' peaks from it
    // Nothing works without these: a panic, whose record names why (core/fault.c), rather than
    // returning from main(), which the SDK turns into a breakpoint, a hard fault with no reason
    // and a reboot (#546, audit F208).
    rngmaster_board_init();             // wolfCrypt's seed source, unseeded until health_boot()
    if (wolfCrypt_Init() != 0)
        panic("crypto init failed (wolfCrypt)");
    if (wolfSSH_Init() != WS_SUCCESS)
        panic("crypto init failed (wolfSSH)");
    // Self-checks (core/health.h), before anything below can make a key: a failed check closes
    // the gates that the root secret, the owner secret and the host key ask first. The trng check
    // seeds the master DRBG (core/rngmaster.h), and no random number may be asked for before it:
    // the master refuses such a seed, and this stops the boot on one, so a boot-order mistake
    // shows on the first boot instead of seeding something from nothing.
    health_boot();
    if (rngmaster_source() == RNGMASTER_UNSEEDED)
        panic("crypto init failed (random numbers: no seed)");
    if (rngmaster_early())
        panic("random numbers asked for before their seed (boot order)");
    if (!net_rand_init())               // lwIP's random numbers: before lwip_init() asks for any
        panic("crypto init failed (network random numbers)");

    // The root secret, then configuration and host key: all three may write flash, which is
    // simplest before Wi-Fi. Nothing derives a key from the root secret yet.
    consoleonly_init();                 // before anything loads a record from flash
    rootsource_init();                  // OTP, the flash record, or nothing: starts the key provider
#ifdef SOS_PERMANENT_COMMANDS
    bool held = shred_board_pending();
    if (shred_board_decide())           // before anything reads the settings
        shred_board_finish(&console_io);
    if (held)                           // it wasn't one after all
        history_boot();
#endif
    failflash_init();                   // wrong console passwords so far, before the console starts
    settings_init();
#ifdef SOS_PERMANENT_COMMANDS
    shred_board_report();
    if (keymode_wanted()) {             // instead of all that follows; ends in a restart
        sensors_init();
        glitchdet_start(config_glitch_mode(settings()->glitch_detector));
        keymode_run(&console_io);
    }
#endif
    fw_boot();                          // the filter's saved rules, before there is a network
    route_boot();                       // and the saved routes
    clocks_boot();                      // the system clock it says, before anything else is started
    console_uart_boot();                // the console on the UART's pins too, if it was turned on
    core1_tick_init();                  // core 1's timer alarm, before anything starts a task on it
    core1_boot();                       // and the ring that takes it out of a program
    tzshow_source(saved_tz_rule);       // times on screen in the saved zone (#672)
    sensors_init();                     // a temperature, kept from before the detector is armed
    glitchdet_start(config_glitch_mode(settings()->glitch_detector));   // armed unless set otherwise
    timesync_apply_cal();               // the RTC's calibration is a setting
#if SOS_HAVE_FILES
    sdcard_detect_setup((int)settings()->sd_card_detect - 1);   // #191: -1 when not wired
    fs_init(&fs_ext4_backend);          // the file layer over ext4, before anything uses the card
#endif
    const uint8_t *hostkey;
    uint32_t hostkey_len;
    hostkey_init();
    hostkey_get(&hostkey, &hostkey_len);    // now, before Wi-Fi; none yet on a board not set up
#if SOS_HAVE_FILES
    cardkey_init();                     // the base of the key for encrypted SD cards
    mailkey_init();                     // of the keys for mail passwords and users' SSH keys
#endif

    // The Wi-Fi chip's driver. If it doesn't start, SOS boots on without the network (#546,
    // audit F208): returning from main() rebooted the board forever with no console to say
    // why. Everything that would take the driver's lock checks board_radio_ok() first.
#ifdef SOS_TEST_CYW43_INIT_FAIL
    // TEST ONLY: as if the driver failed to start (the init isn't called at all).
    log_msg(SOS_LOG_KERN | SOS_LOG_WARNING, "TEST: the Wi-Fi chip's driver is not started");
    bool radio = false;
#else
    bool radio = cyw43_arch_init_with_country(wifi_country_code()) == 0;
#endif
    board_radio_set(radio);
    if (radio)
        wifi_start();                   // connects in the background; the console works meanwhile
    else
        log_msg(SOS_LOG_KERN | SOS_LOG_ERR, "cyw43 init failed: no Wi-Fi until a reset; the "
                "console works");
#if SOS_HAVE_HTTPD
    httpd_boot();                       // the web server, if `httpd on`: listens before Wi-Fi joins
#endif
    board_led_set(true);                // steady while booting, until the loop's first pattern
    pin_board_init();                   // `pin`'s hardware (shell/pin_cmd.h)
#if SOS_BOARD_PLUS2
    pwrbtn_init();                      // the shutdown button (core/pwrbtn.h)
#endif

#if SOS_HAVE_WIREGUARD
    wg_boot();                          // the tunnel, if it was on: starts once there's a network
#endif

    // Every key has been derived by now: no more until reset (core/keyprov.h).
    keyprov_lock();

    // The console: locked until its password is typed, or open straight away if none is set.
    shell_bind(&console_shell, &console_io, NULL);
    console_hold_init(&console_shell, &console_io, NULL);
    shell_console_start(&console_shell);
    chat_init(&chat_hooks);
    chat_register(&console_shell, 0, "console", "console");
    // From here on, log lines are printed by log_flush() in the loop, between commands.
    log_set_deferred(true);
#if SOS_HAVE_FILES
    logfile_start();                    // and written to /sys/log on the SD card, when there's one
#endif

    // A failed start is tried again, waiting 5 s, then twice as long each time up to a minute:
    // right after sshd_stop() (`config reset`) the old connections sit in TIME_WAIT for
    // 2 x TCP_MSL (2 min) and the port can't be bound until they're gone; memory may be short
    // for a moment (#485, audit F108). Never for good: nothing else would start it again.
    uint32_t sshd_retry_ms = 0;
    absolute_time_t sshd_retry_at = nil_time;
    bool usb_was = stdio_usb_connected();
    uint32_t link_was = usb_link_events;
    bool locked_was = login_locked();
    absolute_time_t next_blink = get_absolute_time();
    bool led = true;                    // on since the boot set it
    ledpat_player_t led_player;
    ledpat_start(&led_player);
    load_init(&sos_load, time_us_64());
    for (;;) {
        wdog_feed();
        // The wakes before this pass: its polls find their work.
        uint32_t woke = loop_pass_begin();
#if SOS_HAVE_FILES
        sdcard_pass_begin();            // what a failing card may keep this pass waiting
#endif
        load_pass_begin(&sos_load, time_us_64());
        loophold_begin(&sos_loophold, time_us_32());
        if (woke && !(woke & ~WAKE_STRANGERS))  // a peer not logged in drives it (decision 5)
            load_pass_peer(&sos_load);
#ifdef SOS_TEST_COMMANDS
        polltime_pass_begin(&sos_polltime, time_us_64());
#endif
        POLL_MARK(WIFI);
        wifi_poll();
        wifi_ap_poll();                 // the board's own network, if it is to run one
        fw_poll();                      // a change to the filter on trial: is its time up?
        route_poll();                   // or to the routes
#if SOS_HAVE_WIREGUARD
        POLL_MARK(WG);
        wg_poll();                      // packets through the tunnel, a handshake a step a pass
#endif
        POLL_MARK(SSHD_START);
        // Serve SSH once there's a network and someone to let in (keys may be added later).
        if (!sshd_running() && wifi_network() && settings()->key_count &&
            time_reached(sshd_retry_at)) {
            // A board set up since boot gets its host key now: it is tied to the owner, who
            // didn't exist before.
            // Asked every time, not remembered here: `config reset` takes the host key away
            // with the owner it belonged to (hostkey_owner_gone).
            if (hostkey_get(&hostkey, &hostkey_len) && !sshd_start(hostkey, hostkey_len)) {
                sshd_retry_ms = sshd_retry_ms ? sshd_retry_ms * 2 : 5000;
                if (sshd_retry_ms > 60000)
                    sshd_retry_ms = 60000;
                sshd_retry_at = make_timeout_time_ms(sshd_retry_ms);
            } else if (sshd_running()) {
                sshd_retry_ms = 0;
            }
        }
        // Only a retry still to come: with no host key (no root secret, the keys gate shut)
        // sshd_retry_at stays as it was, and a time passed would keep the loop awake.
        if (!sshd_running() && wifi_network() && settings()->key_count &&
            !time_reached(sshd_retry_at))
            loop_due(to_us_since_boot(sshd_retry_at));
        POLL_MARK(TIMESYNC_START);
        // Without the Wi-Fi chip or a network to join, no boot check of the RTC will come.
        timesync_network_possible(board_radio_ok() && settings()->wifi[0].ssid[0] != '\0' &&
                                  !wifi_ap_alone());
        if (wifi_up())
            timesync_network_up();      // starts an NTS sync when one is due (SNTP: on request only)
        POLL_MARK(SENSORS);
        sensors_poll();                 // before glitchdet_poll, which keeps the latest readings
        POLL_MARK(HEALTH);
        health_poll();                  // one step of a background check, when one is due
        POLL_MARK(RNGKEYS);
        rngkeys_poll();                 // the master DRBG's hourly reseed (and trng after it)
#ifdef SOS_UPDATE_INSTALL
        POLL_MARK(UPDATE);
        updrun_poll();                  // an installed image's trial: kept, or given up
#endif
        POLL_MARK(GLITCHDET);
        clocks_poll();                  // a new system clock's trial
        glitchdet_poll();
        POLL_MARK(TIMESYNC);
        timesync_poll();
        POLL_MARK(NTS);
        nts_poll();
        POLL_MARK(TLS_TICK);
        tls_tick();                     // connections still opening, for the heap's reserve
        POLL_MARK(CONSOLE);
        shell_poll(&console_shell);
        POLL_MARK(CONSOLE_HOLD);
        console_hold_poll();            // the password shell, while a command is held (#701)
        POLL_MARK(USB_STATE);
        // The console locks itself when the USB terminal goes away (for a second: shorter drops
        // happen around a port being reopened, #153), and when nothing was typed for
        // SOS_CONSOLE_IDLE_LOCK_MIN minutes. (The UART has no connection signal: for it there is
        // only the idle lock.) Each change of the line state is logged at debug level, which
        // `log history debug` keeps, to see what a host does.
        bool usb = stdio_usb_connected();
        uint32_t link = usb_link_events;
        if (link != link_was) {             // a (re)enumeration: maybe another host (login.h)
            link_was = link;
            // The state now, not at each event: several between two passes show as one line.
            log_msg(SOS_LOG_AUTH | SOS_LOG_DEBUG, "console: USB link changed (now %s)",
                    tud_mounted() ? "configured" : "unconfigured");
            login_link_reset(&console_shell);
        }
        if (usb != usb_was) {
            usb_was = usb;
            log_msg(SOS_LOG_AUTH | SOS_LOG_DEBUG, "console: terminal %s",
                    usb ? "connected" : "disconnected");
        }
        POLL_MARK(LOGIN);
        login_poll(&console_shell, usb, SOS_CONSOLE_IDLE_LOCK_MIN * 60000u);
        // The terminal's line state has no interrupt: looked at this often while logged in,
        // so a terminal that goes away locks the console about on time (login.h).
        if (!login_locked())
            loop_due(time_us_64() + CONSOLE_LINE_POLL_US);
        console_gate_set(login_locked());   // follows a login, a logout or a lock in this pass
        if (login_locked() && !locked_was)
            pin_release_all();          // pins `pin` drove: back to input, no pull (#442)
        locked_was = login_locked();
        POLL_MARK(CHAT);
        if (!login_locked())            // a locked console shows nothing
            chat_deliver(&console_shell);   // wall and chat messages from SSH sessions
        chat_poll();                    // the message ring back to the heap once it's unused
        POLL_MARK(SSHD);
        sshd_poll();
        sshc_run_poll();                // an outgoing connection whose question nobody answers
#if SOS_HAVE_HTTPD
        POLL_MARK(HTTPD);
        httpd_poll();                   // the web server: a chunk of a file at most
#endif
#if SOS_HAVE_LUA
        POLL_MARK(LUA);
        script_host_poll(true);            // requests from a Lua script on core 1
#endif
#if SOS_HAVE_NATIVE
        POLL_MARK(NATIVE);
        native_poll();                  // a native program: loads its file, collects it
        make_poll();                    // what a stopped `make` left half-written (make/make.h)
#endif
#if SOS_HAVE_FILES
        POLL_MARK(CARD_JOB);
        card_job_poll();                // a card job its shell let go of (files/card_job.h)
#endif
        POLL_MARK(CORE1);
        core1_poll();                   // core 1 parked once idle CORE1_PARK_S (core/core1.h)
#if SOS_HAVE_FILES
        POLL_MARK(CRON);
        cron_poll();                    // scheduled tasks: the minute's tick, the running task
#endif
        POLL_MARK(LOG);
        log_flush();                    // messages logged in interrupt context
#if SOS_HAVE_FILES
        POLL_MARK(SDCARD);
        sdcard_poll();                  // a card taken out or put in, or one that stopped answering
        POLL_MARK(LOGFILE);
        if (!sdcard_put_off())
            logfile_poll();             // new messages to the log files
#endif
#ifdef SOS_TEST_COMMANDS
        POLL_MARK(MEMHOLD);
        memhold_poll();                 // a delayed `mem release first <s>`
#endif
#if SOS_BOARD_PLUS2
        POLL_MARK(PWRBTN);
        pwrbtn_poll();                  // held long enough: shuts down and halts
#endif
        POLL_MARK(LED);
        // The LED: the heartbeat, or the most important thing wrong (core/ledpat.h, #709). Here,
        // after the pass's work, as the heartbeat always was: one change per step at most.
#if SOS_BOARD_PLUS2
        bool btn_on;
        if (pwrbtn_led(&btn_on)) {          // the shutdown button has it; then a new period
            if (btn_on != led) {
                led = btn_on;
                board_led_set(led);
            }
            ledpat_start(&led_player);
            next_blink = make_timeout_time_ms(50);
        }
#endif
        if (time_reached(next_blink)) {
            bool on;
            ledpat_state_t st = {
#if SOS_HAVE_FILES
                .card_ok = sdcard_mounted(),
#else
                .card_ok = true,        // no card to miss: never the "no card" pattern
#endif
                .net_ok = wifi_network(),
                .clock_ok = timesync_clock_checked(),
            };
#if SOS_HAVE_LUA
            st.lua_running = script_host_runs(&lua_lang) && core1_running();
#endif
            ledpat_t was = led_player.pat;
            uint32_t ms = ledpat_step(&led_player, &st, &on);
            if (led_player.pat != was)          // one line per change of what it shows
                log_msg(SOS_LOG_KERN | SOS_LOG_INFO, "led: %s",
                        ledpat_def(led_player.pat)->name);
            if (on != led) {
                led = on;
                board_led_set(led);
            }
            next_blink = make_timeout_time_ms(ms);
        }
        loop_due(to_us_since_boot(next_blink));
        POLL_MARK(RESTART);
        // One that a command asked for: closes the SSH sessions first.
#if SOS_HAVE_WIREGUARD
        restart_poll(wg_poll);
#else
        restart_poll(NULL);
#endif
        // The pass's work ends here; the sleep is core 0's idle time (core/load.h). Core 1 is
        // sampled on its own timer: a task that runs and isn't waiting for anything is busy.
        load_core1_add(&sos_load, core1_take());
        load_pass_end(&sos_load, time_us_64(), false);
        LOOP_WORD = LOOPHOLD_WORD(LOOP_SLEEP);
        if (loophold_end(&sos_loophold, time_us_32()))
            say_loop_held();
#ifdef SOS_TEST_COMMANDS
        polltime_pass_end(&sos_polltime, time_us_64());
#endif
        // No sleep after a pass in which work was found ready (a job's shell_job_ready(),
        // #1079): the next pass runs at once, every poll above in its turn. Otherwise the loop
        // sleeps until a wake (core 1, the console, SSH input: core/loopwake.h) or for at most
        // LOOP_SLEEP_MAX_US, as sleep_ms(5) did.
        loop_sleep(loop_clock, loop_wait);
    }
}
