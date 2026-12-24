# lib/micropython: SOS's copy of MicroPython

MicroPython at the release `UPSTREAM` names, with upstream's paths, less everything SOS doesn't
build (docs/design/micropython.md §4). What is here:

- `py/`: the interpreter, whole but for files only other builds use (dynamic modules, frozen
  manifests, the Makefile rules). The native code generators are compiled to nothing: SOS's
  configuration has them off, and the build fails if one is on (`src/python/py_run.c`).
- `extmod/`: `binascii`, `heapq`, `json`, `random`, `re`, and two headers.
- `lib/re1.5/`: the regular expressions behind `re`.
- `shared/runtime/gchelper*`: the collector's look at the registers and the C stack.

Licence: MIT (`LICENSE`); `lib/re1.5/` is BSD-3-Clause (its own `LICENSE`, from its upstream,
<https://github.com/pfalcon/re1.5>, since MicroPython's copy leaves the text out).

SOS's configuration is SOS's own file, `src/python/mpconfigport.h`, not a change here.

To update: copy the same files from the new release, set `UPSTREAM`, make the changes below again
where upstream doesn't have them, go through the new options in `py/mpconfig.h` against
docs/design/micropython.md §6, and run `test_py_run`.

## Changes

Each is marked in the code with `Changed by SOS` and this file's name.

### Stack checks where C code calls itself: `py/compile.c`, `py/obj.c`, `py/objtuple.c`, `py/objtype.c`, `py/sequence.c`, `lib/re1.5/compilecode.c`

Upstream checks the C stack's limit on calls, printing, iteration and matching a regular
expression. These recursions had no check, so a script could overflow the stack, 32 KB on core 1:

| Function | Driven by |
|---|---|
| `compile_node()` | deeply nested source |
| `mp_obj_equal_not_equal()` | `==` on nested lists, tuples or dictionaries |
| `mp_seq_cmp_objs()` | `<` and `>` on nested lists or tuples |
| `tuple_unary_op()` | `hash()` of nested tuples |
| `mp_obj_class_lookup()`, `mp_obj_is_subclass_fast()`, `instance_count_native_bases()` | classes with several bases, nested |
| `_compilecode()` | nested groups in a regular expression |

Each now raises `RuntimeError`, as upstream's own checks do. Found by trial on 2026-12-24 and tested
by `tests/test_py_run.c` (`nesting_is_an_error`). It isn't proven that these are all. Not offered
upstream yet. Drop each when upstream has a check there.

### `py/makeversionhdr.py`: the version comes from `UPSTREAM`

Upstream asks git for the version and takes today's date. In this copy git would answer for SOS's
repository, and the date in `sys.version` would make every day's image a different one. Now both
come from `UPSTREAM`, checked against the version in `py/mpconfig.h`. Keep it as long as this is a
copy.
