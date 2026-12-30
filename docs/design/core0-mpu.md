# Memory protection on core 0: design note

Status (2026-12-26): the design's four questions are answered (§1). All four steps of §10 are built
and have run on both boards. It is about SOS's own privileged
code, on both cores. What a script or a native program may touch is settled elsewhere
([script-box.md](script-box.md), [native.md](native.md)) and doesn't change.

Read for it: main at ed649867, pico-sdk 2.3.1, the RP2350 datasheet, and the symbols of a Plus 2 W
image at 60e84b6c, from which the addresses below are.

## 1. Decisions (the user, 2026-12-26)

1. **Both boards** get it. The Pico 2 W needs the linker marks the Plus 2 W has (§4).
2. **Core 1's privileged code too,** as a step of its own after core 0 (§6). Without it, a stray
   write from core 1 could still change the code in RAM and the vectors that core 0 uses. On the
   Pico 2 W that covers Lua, which runs with privilege there.
3. **The DMA as well,** as the last step (§7): it touches the SD card and the Wi-Fi chip.
4. **No switch to turn it off in a release build.** A test build has one, to run the same image both
   ways.

## 2. What it is for

Core 0's MPU is off. The chip's default map then lets privileged code run whatever lies in SRAM or
PSRAM: the heap, the stack, a network buffer. The goal, usually called W^X: **no memory is both
writable and executable, outside the moments in which SOS itself changes an interrupt handler.**

| It stops | It doesn't stop |
|---|---|
| running bytes that came in as data | reuse of code that is already there (return addresses, function pointers) |
| a stray write to the code in RAM | a stray write to other data |
| a stray write to the vector table | code that already runs privileged: it can turn the MPU off |
| a stray write to the image's window going unnoticed | a flash write through the QMI or the boot ROM |

So it is one more layer behind the bounds checks and the stack canaries
([security/design.md](../security/design.md)), and it makes some bugs show where they happen. It is
not a wall between parts of core 0.

**The flash is mostly covered already.** `XIP_CTRL.WRITABLE_M0` is 0 from reset, and the chip turns
a write to that window into a read: it has no effect and nobody hears of it. A read-only region
adds the fault, and so the record of where it came from. Real flash writes don't go through the
window, so they need no exception.

## 3. The table

Eight regions, on 32-byte boundaries, that must not overlap. The default map stays on under them
(`PRIVDEFENA`), so an address in none is as today.

| Region | Covers | Access |
|---|---|---|
| 0 | the image in flash, `__flash_binary_start` to `__flash_binary_end` | read, execute |
| 1 | from there to 0x20000000: the rest of the flash, PSRAM, the uncached windows, the cache's maintenance window | read, write |
| 2 | the vector table | read |
| 3 | `.uninitialized_data` (the SDK's random number state) | read, write |
| 4 | the code in RAM (§4) | read, execute |
| 5 | the rest of SRAM to 0x20082000: data, heap, core 0's stack | read, write |

Two regions stay free.

- **Left to the default map:** the boot ROM, which has to run, and the peripherals with the USB
  and boot RAM, where the architecture allows no execution anyway.
- **Region 1 is writable** because PSRAM and cache maintenance need it. A write to the flash
  outside the image is still dropped without a fault. A free region could change that.
- **Attributes** are those of the default map, normal memory, as in `core1_mpu.c`. Left at reset
  they would mean device memory, where an unaligned access faults.
- **The MPU is off in the hard fault handler** (`HFNMIENA` clear), as on core 1.
- **Cost:** none in time, since the checks are in hardware. An estimate for the rest: under 1 KB
  of flash, 256 bytes of it for §4's copy, and about 100 bytes of RAM for alignment.

The table is made with `core1_regions.c`, which touches no register and has host tests. (As built:
`memguard_plan.c` lists the ranges, `mpu.c` has the registers, `memguard.c` the rest.)

## 4. Two pieces of code that lie among the data

A search of the image for code in SRAM finds everything between `__core1_reads_start` and
`__core1_reads_data`, but for two things of the SDK's. Either would fault with §3's table.
(Since 2026-12-30 the Plus 2 W's AES is code in SRAM too, just before `__core1_reads_start`; region 4
covers it: code-placement.md §2.)

**`boot2_copyout`** (`hardware_flash/flash.c`), 256 bytes in `.bss`. The first flash operation copies
the boot ROM's XIP setup code there, and every flash operation then runs it to turn XIP back on.

- The linker script puts it in region 4, by its object and section name.
- It has to be filled before the table is on. Reading the flash chip's ID does that
  (`flash_do_cmd()` in `flash_safe_execute()`), as the flash health check does later in the boot.

**`irq_handler_chain_slots`** (`hardware_irq/irq_handler_chain.S`), in `.data`, with two short
functions after it. Each slot is three instructions that the SDK writes when a shared handler is
added, and changes when one is removed.

- It goes to region 4 too. §5 is about the writes.

Both go **in front of** `__core1_reads_start`, with a mark of their own (`__ram_code_start`) on a
32-byte boundary. A script's regions start at the old mark, so nothing new is visible to a script.

The other linker changes:

- the vector table ends at 0x20000110 and the random number state follows at once: a 32-byte edge
  between them;
- the Pico 2 W gets the Plus 2 W's `section_default_data.incl`, or the marks from it.

**A check at link time**, beside `core1-reads.cmake`: no code in SRAM outside region 4 (the ELF's
`$t` symbols show it) and `boot2_copyout` inside. An SDK update that moves either then fails the
build, not a flash write on a board. `boot2_copyout` needs its own test, because it holds no code
until it runs. The build also gets `-Wtrampolines`: GCC's nested functions put code on the stack.

## 5. Changing a handler

Handlers are set after boot too, so the vectors can't simply be closed once:

| Who | When |
|---|---|
| USB, the timers, the Wi-Fi chip, core 1's tick | at boot, on core 0 |
| the console on the UART, turned on or off | at any time, on core 0 |
| `flash_safe_execute_core_init()` | at every launch of core 1, on core 1. It writes even when the handler is already there |
| the supervisor call's handler (`core1_box.c`) | the first time a box is used, on core 1 |

Every one goes through one of four SDK functions: `irq_set_exclusive_handler()`,
`irq_add_shared_handler()`, `irq_remove_handler()`, `exception_set_exclusive_handler()`. The linker
wraps them (`--wrap`, as for `flash_range_program()`): interrupts off, this core's MPU off, the real
function, the MPU as it was, interrupts as they were. That way no caller can be forgotten.

- **A handler that removes itself** while it runs makes the SDK write a slot outside the wrap.
  Nothing in SOS does that. It would show as a fault.
- **`fault_boot()`** writes its vector directly. It runs before the table is on.
- **The wrap is a way to open the MPU,** for someone who can already call any function. §2 says
  that isn't covered.

**When it is turned on:** in `main()`, right after `fault_boot()`. From there a fault leaves a
record. It is before the card, the settings and the network are read. Thanks to the wrap it needn't
wait for the last handler.

## 6. Core 1

Each core has its own MPU, and core 1's is on only while a script or a program runs. A card job, a
PSRAM test and the runner itself have none.

- `core1_main()` turns on §3's table first, before `flash_safe_execute_core_init()`.
- A boxed task's table replaces it for the task's run. Afterwards the runner puts §3's back,
  where it calls `core1_mpu_off()` today.
- During that run privileged code on core 1, the runner and its interrupts, is without §3's
  protection: the box uses seven of the eight regions.

**One thing must change with it.** `fault.c` takes "core 1's MPU is on" to mean "a boxed task is
running", and then contains the fault: only the task ends. With §3's table always on, a card job's
fault would be contained as well, although it may have damaged anything. So `fault_containable()` and
`trap_if_contained()` have to ask whether the *box's* table is on, a flag that `core1_mpu_on()` and
`core1_mpu_off()` keep in `.core1_priv`. `tests/test_fault_rule.c` gets the case.

## 7. The DMA

The MPU sees only its own core's accesses. A DMA channel with a wrong address still writes
anywhere in SRAM. The chip has two means of its own.

**The DMA's own MPU.** Each channel has a security level, the highest from reset, and up to eight
address ranges can ask for a minimum level.

- At boot, before the SD card and the Wi-Fi driver claim channels, all 16 channels are set to
  Secure, unprivileged. The first use of a channel locks its level.
- The vector table and region 4 are marked as Secure, privileged. No channel then reaches them.
- The peripherals the channels use (SPI, PIO) allow that level from reset, and so does SRAM.
- **A trap:** this MPU doesn't tell reads from writes, and the SD driver's DMA reads its fill byte
  from the code in RAM (`dummy` in `my_spi.c`, `.time_critical`). It has to become ordinary data
  first, or every read from the card fails.

**`ACCESSCTRL`,** which says what each of the two cores, the DMA and the debugger may reach. Most
of what matters is closed to the DMA from reset: the QMI, `XIP_CTRL`, the watchdog, `POWMAN`. What is
left to do:

- close OTP, `XIP_AUX` and the DMA's own registers to the DMA. SOS has no transfer that uses them;
- close OTP to core 1, if nothing there reads it (to check);
- close the DMA's registers to unprivileged code, which the channels' own level (above) lets in;
- then set `LOCK` for both cores, so that the settings hold until a reset. The debugger keeps its
  access. Every restart of SOS is a watchdog reset, which clears the lock before the boot ROM runs. A
  debugger's reset of a core alone doesn't: the boot ROM then starts with `ACCESSCTRL` as SOS left it,
  so with a debugger, reset the whole chip.

## 8. What was left out

- **Trapping null pointers.** A read at address 0 returns the boot ROM's bytes. A region can't
  forbid reading to privileged code. Only leaving the default map can, with every range listed, the
  peripherals too. The SDK also reads the ROM's table pointers from the first 32 bytes, the MPU's
  smallest step. A lot of work for one kind of bug.
- **Parsers without privilege on core 0** (SSH, TLS, archives). It would contain a parser that was
  taken over, which nothing here does. But they share the heap, lwIP and wolfSSL's state with
  everything else. That is a redesign and would need a note of its own.
- **Read-only settings and keys.** They lie among data that changes, and they change themselves.

## 9. Faults and tests

A fault on core 0 is what it is today: the record, a reset, the line in the log at the next boot.
`fault_what()` calls all of these "bad memory access". Two bits of the status register tell more:

- `IACCVIOL`: "ran data as code". The recorded address is the target, and "called from" the caller;
- `DACCVIOL`: "access to protected memory". The recorded address is the instruction's.

**Host tests:** the table's ranges and permissions for both boards, the texts, §6's rule.

**On a board,** test builds only, more words for `crash`: run code in the heap, on the stack and
in PSRAM; write to the vector table, the code in RAM and the image. Each must reset the board and
leave its own text. Then what must still work:

- a flash write (a changed setting), and one while core 1 runs a script;
- `update install`, the restart on trial, and its confirmation, which uses the boot ROM's functions;
- an update on trial that faults as soon as the table is on: the board must go back to the image
  before it. With no switch in a release build (§1) this is the way out, and it isn't confirmed
  for a fault that early;
- the console on the UART turned on and off;
- a Wi-Fi reconnect, USB unplugged and plugged in;
- a script, a native program and a card job one after the other, each also with a provoked fault;
- a restart into BOOTSEL. Expected to be fine, as a reset clears the MPU and should clear
  `ACCESSCTRL`; the second is not confirmed.

That is a run of minutes on each of the two boards. No soak is asked for.

**A health check** reads core 0's MPU registers back and compares them with the table, so that an
MPU left open doesn't go unnoticed.

## 10. Steps

Each is a pull request of its own and useful without the next.

| Step | What | Main risk |
|---|---|---|
| 1 | The linker changes and the check at link time (§4). No change in behaviour | an SDK file that is copied and has to follow updates |
| 2 | The table on core 0, the wraps, the fault texts, `crash`'s new words, the health check | something that runs from RAM and wasn't found: a reset |
| 3 | The same table on core 1, and the containment rule (§6) | a fault contained that shouldn't be |
| 4 | The DMA and `ACCESSCTRL` (§7) | the card or Wi-Fi stops: tested on both |
