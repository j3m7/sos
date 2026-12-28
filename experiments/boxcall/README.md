# Boxed calls: the experiment

For docs/design/multitasking.md §4 (PR #1854). In no image. A function on core 0 without privilege, in the regions it is given.

- `./qemu.sh`: builds and runs the tests in QEMU (`qemu-system-arm`, machine `mps3-an524`), about 5 s. `core1_box.c` is tested too.
- `board/`: the same tests on dev-3 (Plus 2 W), from RAM. Nothing is written to the flash and SOS starts again afterwards:
  `PICO_SDK_PATH=~/sos-deps/pico-sdk cmake -S board -B out/board -G Ninja && ninja -C out/board`, then
  `tools/board/lock.sh run --board dev-3 --who NAME --expect 10m --note TEXT -- experiments/boxcall/board/run.sh`.
- `DEFS=-DWITHOUT_SVC_FIX`, `-DWITHOUT_FLOAT_FIX`, `-DWITHOUT_LAZY_FIX` or `-DWITHOUT_GPIO_FIX` (only the chip shows the last): without one of the repairs, to see its test fail (on the board the
  first and the third reset the chip).

The row "the check of its answer" in the board's times isn't to be trusted: the compiler moves the work out of the timed part.
