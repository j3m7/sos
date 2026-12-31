# Tests on QEMU's Cortex-M33

What only a processor can show: exceptions, stacks, privilege. `run.sh` builds the switch into a program
(`src/core/core1_box.c`) and the fault handler (`src/core/fault.c`) as they are, for QEMU's `mps3-an524`, and runs
`test_program_end.c`: every way a program ends, and that the next one finds nothing of it. Then `test_script_end.c`: the same
for a script, with its runner (`src/core/core1_user.c`) and ticks that come at any instruction. `test_two_programs.c` has two programs take turns
(`src/core/core1_turns.c`) while core 0 rings, stops or cuts one of them at any instruction: the other one ends with every register right. Then the same with every place in use. A minute in all.

There each place brings its record and its own code's stack along, as a service will. As soon as its slot is empty, core 0 shuts both with the machine's
memory protection controllers: whatever still looks at them, privileged or in an interrupt, is a bus fault (`free_one()`). The image `slots` does that at every instruction around
each kind of end, starts the next one at that very moment, and fills every slot.

`test_programs.c` has whole programs, from their files: the loader (`src/native/load*.c`) and core 1's side (`run_core1.c`) start examples
and the programs of `sdk/tests/hostile`, made by GCC as ELF files (`sdk/tools/gcc.sh`), and with `SOS_TCC=<directory>` by our compiler too. `SOS_TCC_TWO=<directory>`: as files in two parts, by a compiler that makes them.

`test_nmi.c` raises the NMI, as the redundancy coprocessor does on the board: in ordinary code, in an interrupt, in a hard
fault's handler and with a full stack. The record must say where, and the chip must be reset. Then the same, and a bus
fault, while the code's memory is shut, as the flash is while it is written: the handler runs from RAM alone. Only a board shows the coprocessor.

`run.sh repairs` takes out one repair of [program-end.md](../../docs/design/program-end.md) §4 at a time and expects the tests
to fail. Some minutes; run it when the test or one of the files changes.

`test_fp_heap.c` is of another kind: the board's C library converts floats on `src/lua/lua_fp_heap.c`'s memory, and each allocation
fails in its turn.

- Needs `qemu-system-arm` and `arm-none-eabi-gcc`. `just pr-ready` runs `run.sh` when a change touches what it builds; CI doesn't.
- Core 0 is the SysTick interrupt, and the doorbell a timer whose interrupt also stays up until it is cleared.
- `-icount` makes an instruction a tick: each run is the same, and an interrupt can come at every instruction.
- `test_several_scripts.c` has the scripts' stacks below their variables, as in a Pico Plus 2 W's PSRAM. With a stack above them a script that puts its stack pointer
  there is under its limit and faults at once (STKOF).
- A program that goes to the Non-secure state faults at its first instruction there, and a ring at that moment is the same: its frame can't be stored.
- Not in it: a fault in the Non-secure state itself (its own status is cleared too, but no test shows it), the double coprocessor, the real doorbell, the real second core, flash writes, timing. A board shows those.
