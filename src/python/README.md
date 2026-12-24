# python: MicroPython

Runs a Python script in MicroPython (`lib/micropython`), beside Lua. **Not in the firmware yet:** so
far only the host tests build it. The design, and what comes next:
[docs/design/micropython.md](../../docs/design/micropython.md).

| File | What it does |
|---|---|
| `py_run.c`, `.h` | One script from text to result: the heap, the stack's limit, both stages of a stop, the report of an error. It knows nothing of core 1 or the shell; what serves a script comes in as functions |
| `mpconfigport.h` | MicroPython's configuration, with what a script must not reach switched off (design §6) |
| `mphalport.h` | What MicroPython asks of its port |

`cmake/micropython.cmake` builds it; `tests/test_py_run.c` tests it.
