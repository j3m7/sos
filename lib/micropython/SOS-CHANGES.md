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

Upstream's interpreter is written for a script that owns the board. In SOS it runs beside the rest,
so an error in a script must end as an exception. All but the last four changes below serve that. They were
found by trial and by reading, on 2026-12-24, and `tests/test_py_run.c` tests them. **They aren't
proven complete:** more such places are likely. Drop each when upstream has its own; where one is
known upstream, its issue or pull request is named below (looked up on 2026-12-24). SOS has offered
none of the others there yet.

### Stack checks where C code calls itself

Upstream checks the C stack's limit on calls, printing, iteration and matching a regular expression.
These had no check, and core 1's stack is 32 KB. Each now raises `RuntimeError`.

| File | Function | Driven by |
|---|---|---|
| `py/compile.c` | `compile_node()`, `c_if_cond()`, `c_assign()`, `c_del_stmt()` | deeply nested source |
| `py/emitcommon.c` | `strictly_equal()` | nested constant tuples |
| `py/obj.c`, `py/sequence.c` | `mp_obj_equal_not_equal()`, `mp_seq_cmp_objs()` | comparing nested containers |
| `py/objtuple.c`, `py/objset.c` | the hash | nested tuples, frozensets |
| `py/objtype.c` | `mp_obj_class_lookup()`, `mp_obj_is_subclass_fast()`, `instance_count_native_bases()` | classes with several bases, nested |
| `py/objtype.c` | `mp_obj_instance_call()`, `mp_obj_instance_make_new()` | `__call__` or `__new__` that is itself such an object |
| `lib/re1.5/compilecode.c` | `_compilecode()` | nested groups in a regular expression |

### Sizes are checked before use

| File | Change |
|---|---|
| `py/misc.h`, `py/obj.h` | `m_size_mul()`: the allocation macros multiply without wrapping |
| `py/gc.c`, `py/vstr.c` | More than half the address space is refused before it is rounded up; the rounding mask is as wide as a pointer |
| `py/objstr.c`, `py/objlist.c`, `py/objtuple.c`, `py/objarray.c` | Repeating a sequence, and an array's size, use `m_size_mul()`; a width in a format has a limit |
| `py/objstringio.c` | A write far past the end changes nothing when there is no memory for it; `seek()` and `flush()` on a closed stream are an error |
| `py/modstruct.c` | Counts and totals have a limit; offsets are compared as sizes, not as pointers |
| `py/objrange.c`, `py/objdeque.c`, `py/mpz.c` | The length is computed unsigned, a range ends at the largest integer, its items' and slices' numbers are checked; a deque is extended from a copy of itself; big integers shift no `int` |
| `py/sequence.c`, `py/objstr.c` | A slice's step, `center()`'s width and `rsplit()`'s limit are cut to what the sequence needs; an empty sequence is repeated at once |
| `py/objstr.c`, `py/objstrunicode.c` | `splitlines()` and a character taken by its index stop at the string's end |
| `py/runtime.c` | `divmod()` of the smallest small integer by -1 makes a big one |

### Lengths and containers are looked at again after a script's code ran

| File | Change |
|---|---|
| `py/objarray.c`, `py/runtime.c` | `__len__()` is only a hint when an array is filled or arguments are unpacked |
| `py/obj.c`, `py/objfloat.c` | A number is taken from an instance only by `int()` and `float()`, not in the middle of an index, an array store or `struct`. CPython does the same for `__int__`. A subclass of `int` or `float` still counts as one |
| `py/sequence.c`, `py/obj.h`, `py/objlist.c`, `py/objtuple.c` | Comparing, `count()` and `index()` read the list again after each comparison |
| `py/objlist.c` | A list is empty while it is sorted, as in CPython, and gets its items back at the end |
| `py/map.c`, `extmod/modheapq.c` | `RuntimeError` if the dictionary, set or heap changed during a comparison; the hash is taken before the table is looked at |
| `py/objlist.c`, `py/objarray.c` | A list or an array assigned to a slice of itself is copied first |
| `py/objdict.c` | A value is read before its key is compared or printed; `popitem()` has a check for its assert |

### Objects are what C takes them for

| File | Change |
|---|---|
| `py/objint_mpz.c` | What takes an integer's low bits checks that it has an integer |
| `py/parse.c` | `eval()` of source that ends in a backslash is a `SyntaxError`, not an assert |
| `py/objtype.c` | `super()` checks its object when it's used; a base's `__init__` from C checks its object |
| `py/objtype.c`, `py/runtime.c` | A built-in method reached through a script's class checks its object |
| `py/runtime.c` | `from x import *` takes only a dictionary, and reads `__all__` again after each name |
| `py/modbuiltins.c`, `py/obj.h`, `py/objcell.c` | `__build_class__()` stores the class only in a cell |
| `extmod/modre.c` | The match given to `re.sub()`'s function is on the heap, since the function can keep it |
| `py/objtype.c` | A script's class doesn't inherit its base's C protocol (so `json.load()` refuses a subclass of `StringIO`); a base that isn't made yet isn't handed out |
| `py/runtime.c` | An operator an integer doesn't have is a `TypeError`, not an assert |
| `py/modmicropython.c` | `heap_unlock()` undoes only a `heap_lock()` |

### For the sanitizers, and for stopping

| File | Change |
|---|---|
| `py/gc.c` | Built with ASan, the heap's free blocks, and what a block has past the size asked for, are poisoned. The heap is one block of `malloc()`'s, so without this an access past an object isn't seen. Nothing in other builds |
| `py/cstack.c` | `MICROPY_CSTACK_CHECK_HOOK`, with every check of the stack: a function's start, each item taken from an iterator, each level of a recursion. SOS looks there for a stop, or `sum(range(1 << 60))` would run until core 1 is stopped by force |
| `py/objtuple.c`, `py/objset.c` | A hash is summed unsigned |

### Known upstream

| Change | Upstream |
|---|---|
| `__len__()` when an array is filled | #18617, PR #20152 |
| An array's size | #18620, PR #19222 |
| Repeating a sequence | #19314, #17925 |
| `struct`'s total | PR #19189 |
| Arguments being unpacked | PR #20150 |
| Sorting a list | #18170, #17941 |
| Comparing nested containers | PR #20144 |
| Nested groups in a regular expression | #17720 |
| A list changed by `count()`, `index()` or a comparison | #19753 |
| `__int__()` in the middle of an index, or of `struct.pack_into()` | #19754, #19755 |
| A dictionary changed while two are compared | #18619 |
| The length of a range | #18144 |
| A subclass of `StringIO` used as a stream | #10402 |
| A base that isn't made yet; a built-in method through a script's class | PR #20145 (its code) |
| `re.sub()`'s match | #19756, PR #20179 (its code) |
| A slice's step | PR #20141 (its code) |
| `center()` | PR #20142 (its code) |
| `rsplit()` | PR #20146 (its code) |
| A character by its index | PR #20143 (its code) |
| A list put into itself | PR #20147 |
| An array put into itself | PR #20148 (its code) |
| An integer's low bits | PR #20153 (its code) |
| `splitlines()` | PR #20157 (its code) |
| `divmod()` | PR #20158 (its code) |
| `__build_class__()` | PR #20151 (its code) |
| `super()` whose object was assigned to | #17728 |
| `from x import *` | #19621 |
| `eval()` and a last backslash | #17817 |

### Where the variables go

`py/mpstate.c` and `extmod/modrandom.c`: `MICROPY_PORT_STATIC` in front of the state, `random`'s and
"seeded" (which has no initial value any more). SOS's configuration makes it the linker section core 1 may
write (`src/core/core1_statics.h`). An update may bring a new variable: `arm-none-eabi-nm` on
`libmicropython.a` must show none in `.bss`, and in `.data` only `mp_sys_executable_obj`, which nothing
uses. Keep it as long as a script runs under the MPU.

### A frame holds nothing it has popped

`py/vm.c`: the arguments of a call, an exhausted iterator, and what an exception leaves above the handler's
stack are cleared in the frame. Upstream leaves them there until something else is pushed so deep, and the
collector, which scans the whole frame, takes them for uses. For memory that is only late; a file lost in
`print(1, open("a").readline())` stayed open, and `open("a", "r+")` on the next line was refused.
`MICROPY_PORT_AFTER_CALL`, or `_RAISE` in a handler, is run there as well: the port clears the part of the C stack that calls on files
have used (`py_stack_clean()` in `src/python/py_run.c`), which is scanned too. Keep it as long as lost files are closed by a collection.

### Built-in modules win over files

`py/builtinimport.c`: upstream looks for a file first for `json`, `re`, `random` and the other modules it calls
extensible, so that a port's user can replace them. In SOS a file of that name in a script's directory or a
library's isn't found, as Lua's `require` has it. Keep it.

The same file passes over a `sys.path` entry with a NUL in it: a port gets the path as a C string, so what
comes before the NUL would be run whatever its name.

### A comment at the prompt

`py/repl.c`: `mp_repl_continue_with_input()` counts brackets and quotes to see whether a statement goes on. Upstream
counts those in comments too, so after `x = 1  # (see` the prompt would wait for a `)`, and a backslash at a
comment's end asked for another line. Comments are passed over. Drop it when upstream does the same.

### `math.lgamma()` calls `lgamma_r()`

`py/modmath.c`. C's `lgamma()` also stores the sign in a variable of the library's (newlib's
`_impure_ptr`), which core 1 may not write while a script runs: the script would end with a fault. Of the C
library's functions the interpreter calls, only this one does so. Keep it as long as a script runs under
the MPU.

### `py/makeversionhdr.py`: the version comes from `UPSTREAM`

Upstream asks git for the version and takes today's date. In this copy git would answer for SOS's
repository, and the date in `sys.version` would make every day's image a different one. Now both
come from `UPSTREAM`, checked against the version in `py/mpconfig.h`. Keep it as long as this is a
copy.
