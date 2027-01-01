# python: MicroPython

Runs a Python script in MicroPython (`lib/micropython`), beside Lua. Only an
image built with `SOS_FEATURE_PYTHON` has it, for the Plus 2 W; no preset sets that. The design, and what comes next:
[docs/design/micropython.md](../../docs/design/micropython.md).

| File | What it does |
|---|---|
| `py_run.c`, `.h` | One script from text to result: the heap, the stack's limit, both stages of a stop, the report of an error. It knows nothing of core 1 or the shell; what serves a script comes in as functions; and the prompt's session: one interpreter for all lines, put right after each, however it ended |
| `py_complete.[ch]` | Tab at the prompt: names from dictionaries only, so none of the script's code runs |
| `py_core1.c` | The task on core 1: `py_run()` over `script/script_core1.h`'s services, the script's file and its modules', the error text it leaves |
| `py_files.c`, `.h` | `open()` and `os`, over the calls of `files/openfiles.h`: buffers, and the files a script never closed |
| `py_io.c` | `input()`, `sys.stdin`, `sys.stdout`, `sys.stderr`, and `time` |
| `py_sos.c` | `import sos`: what Lua has under `sos`, over the same services (design §7 says which part) |
| `py_lang.c`, `.h` | Python as core 0 sees it (`script/script_lang.h`), and the `python` command |
| `mpconfigport.h` | MicroPython's configuration, with what a script must not reach switched off (design §6) |
| `mphalport.h` | What MicroPython asks of its port |

`cmake/micropython.cmake` builds it; `tests/test_py_*.c` test it, each file with stand-ins (`tests/py_no_*.c`) for the others.
