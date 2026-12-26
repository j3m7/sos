# Source layout

SOS is one firmware image with one main loop. Each directory holds one subsystem and has a
README on how it works. Headers are included by subsystem path, e.g.
`#include "time/nts.h"`, with `src/` on the include path. So every dependency between
subsystems is visible at the top of the file.

| Directory | Subsystem |
|---|---|
| [`core/`](core/README.md) | System log, configuration (format and flash storage), root secret (flash or OTP) and key provider, wrong-password count, key sector, flash write timing, heap, build version, chip revision name, OTP reading and the boot key check, the console-only marker, glitch detector, watchdog, fault record and stack canaries, stack monitor, crypto heap accounting, health self-checks |
| [`shell/`](shell/README.md) | Command shell: line editing, questions, long-running jobs, pipes (text filters and commands that read a pipe), the commands |
| [`net/`](net/README.md) | Wi-Fi station connection, HTTPS client, network health checks |
| [`ssh/`](ssh/README.md) | SSH server (shell sessions, detached sessions and `attach`, SFTP), host key; `pico-sshd/` is the adapted upstream server |
| [`files/`](files/README.md) | SD card, file commands, path handling and the write check, checksums, gzip and tar, `sd check` and the card's health checks |
| [`edit/`](edit/README.md) | Full-screen text editor (`edit`) |
| [`time/`](time/README.md) | RTC, system clock, NTS (authenticated NTP) and SNTP, time zones |
| [`tls/`](tls/README.md) | TLS client (1.3, and 1.2 for servers without it), its trusted root certificates and adding one (`tls roots add`) |
| [`lua/`](lua/README.md) | Lua scripts on core 1 |
| [`make/`](make/README.md) | `make`: runs a Makefile's recipes for what is out of date (Plus 2 W) |
| [`pkg/`](pkg/README.md) | Packages: the `pkg` command, signed archives, the repository's index |
| [`python/`](python/README.md) | MicroPython; only in the host tests so far |
| [`cron/`](cron/README.md) | Scheduled tasks: the `cron` table, its tick, the runner that runs one task at a time with its output in the log |
| [`chat/`](chat/README.md) | Messages between the people logged in: `wall`, `chat`, `who` |
| [`irc/`](irc/README.md) | IRC client |
| [`mail/`](mail/README.md) | Email: the `mail` command (accounts so far), the IMAP session and login, the IMAP response parser and command builder, account files and sealed passwords, folder names (phases: #374) |

`main.c` sets everything up and runs the main loop.

## The main loop

There are no threads and no RTOS: everything on core 0 runs from one loop in `main.c`. Each
subsystem has a `*_poll()` function that does a bounded amount of work and returns. Nothing may
block: a step that waits (a TCP connect, a TLS handshake, a question on the console) is a state
machine that moves on when the loop comes round again. The watchdog is fed once per pass, so a
pass that takes longer than `SOS_WATCHDOG_MS` (8 s) resets the chip.

```
boot:  stack paint, stdio, log, watchdog, clock from RTC, wolfSSL/wolfSSH,
       configuration and host key (both may write flash), CYW43, Wi-Fi, console shell

loop:  wdog_feed        wifi_poll          sshd_start (once Wi-Fi and a trusted key exist)
       timesync_poll    nts_poll           shell_poll + chat_deliver (console)
       sshd_poll (SSH sessions, each: shell_poll + chat_deliver)
       script_host_poll    cron_poll          log_flush               LED blink    loop_sleep
```

`loop_sleep()` (`core/loopwake.h`) waits at most 100 ms, until the earliest time a poll asked for
(`loop_due()`), and not at all when work was found ready (`loop_due_now()`, `shell_job_ready()`).
Every poll with a timer reports it that way, so nothing timed waits for the cap. A wake ends the
sleep early: core 1 handing core 0 a Lua request, output or a finished script; console input; SSH
input and output room; the network (TLS, NTS, SNTP, DNS, `ping`, the Wi-Fi scan and link); and
the loop's own work (a ring drained, held output shown, a chat post, a log message). Wakes from
SSH connections that haven't logged in end a sleep at most once a millisecond
(`docs/design/wake-on-event.md`, decision 5). Batch job steps loop on `loop_step_more()`, which
ends a step early when someone types in a shell, so the keystroke is handled in the next pass
rather than after the step's whole budget. A job step can say what its next step waits for
(`shell_job_wait_until()`, `shell_job_wait_room()`, `shell_job_wait_event()`, `shell.h`): until
then the shell doesn't step it, and a background job that waits takes no turn. A step that says
nothing is stepped again within 5 ms, the old sleep. `tail -f`, `watch`, the idle pager, `ping`,
`dmesg -w`, `fetch`, `http` and the commands that stop when their output has no room wait that
way.

## Interrupt context

lwIP and the CYW43 driver run in interrupt context (`pico_cyw43_arch_lwip_threadsafe_background`).
Their callbacks only buffer data and set flags. The `*_poll()` functions do the real work in
the main loop, and wrap lwIP calls in `cyw43_arch_lwip_begin()`/`end()`. Interrupt handlers
share the core 0 stack (8 KB, the two scratch banks above main RAM). The log stores messages from interrupt
context, and `log_flush()` prints them later.

## Core 1

Core 1 runs only Lua scripts (see [`lua/`](lua/README.md)). It never touches the card, the
network, the log or the shells; it asks core 0 through a mailbox. Writing flash pauses core 1
(`flash_safe_execute`).

## Trust boundary

The USB/UART console is the only channel that acts as root (`shell_io_t.console`, then
`shell_is_root()`). Only the console can
change the configuration, write `/sys` or `/var/conf` with file commands, format the card or approve root certificates. SSH
sessions can view the configuration and use files, but can't change any of that. The console is
also needed for what affects everyone or what TLS trusts: log levels, `timectl sync sntp`,
`nts ke <host>` and `sd test`.

The console itself is behind the console password (`shell/login.c`): it takes no command, and
shows no log lines or messages, until the password is typed. On a board without secure boot
that slows down someone with physical access but doesn't stop them, since the flash can be read
and rewritten over USB; the rest of issue #64 is what closes that.

## Tests

Modules marked *pure C* in their READMEs have no Pico SDK dependency and are unit tested on the
host (`tests/`, see [docs/building.md](../docs/building.md#unit-tests)). Platform access goes through small interfaces
(`setrec_port_t`, `log_hooks_t`, `shell_io_t`), so the logic runs without the hardware.
