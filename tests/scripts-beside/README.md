# Scripts beside others on core 1

For [scripts-beside-programs.md](../../docs/design/scripts-beside-programs.md) §6.1, Pico Plus 2 W only. `tools/board/beside.py` runs all of it on a
board, by hand: `--help` says what it needs. Its own test, `tools/test/beside-test.py`, runs with the host tests: a board in memory on which one thing at
a time goes wrong, and the watchers with each of their checks spoiled.

- **The watchers,** `keeps.lua`, `keeps.py` and the program `sdk/tests/hostile/watch.c`, make the same checks and end with the same line: rounds, how
  many were wrong, the longest their turns stayed away, and the longest that an answer from core 0 took.
- **`hostile/`:** each script tries one thing, and its first lines say how it must end. Those that must be stopped would run for ever.
- **What a script's C code must not do** is `sos.fault()` in test images, called by the runner: its own surroundings today, and with
  `read_at`, `write_at` and `run_at` the memory of each neighbour that `core1 places` lists, and what is closed to it of its own.

| Row of §6 | Tried by |
|---|---|
| faults anywhere | steps `faults`, `near` and `own` |
| computes for ever | `loop.lua`, `loop.py`, `pattern.lua` |
| ignores a stop | `sos.fault('hang')`; `stubborn.py`, which catches the first; `stubborn.lua` tries |
| uses up its memory | `memory.lua`, `memory.py` |
| goes too deep | `nests.lua`, `nests.py`, `sos.fault('overflow')` |
| floods core 0 | `requests.lua`, `log.lua` |
| prints without end | `output.lua`, `output.py` |
| keeps files open | `files.lua` |
| takes the last connection | **not tested.** It needs a server that boards can reach and that keeps connections open |

**Does the runner notice?** On a board too: `--spoil memory` (or another of the words in `keeps.lua`) makes the watcher fail, and the step
`through` does what an attack that gets through would. Both must end with "BAD".
