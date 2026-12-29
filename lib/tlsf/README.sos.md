# TLSF in SOS

The PSRAM pool's allocator (docs/design/psram.md §4.6): Matthew Conte's Two-Level Segregated Fit,
version 3.1, BSD-3-Clause (the licence is at the top of `tlsf.h`).

- **Source:** https://github.com/mattconte/tlsf, commit
  `deff9ab509341f264addbd3c8ada533678591905` (2020-03-29), the latest when copied (2026-12-07).
  The upstream is quiet, so SOS keeps this copy rather than a submodule.
- **Line endings:** upstream's CRLF were converted to LF. Nothing else in upstream's code
  changed.
- **SOS additions,** at the end of `tlsf.c` and declared at the end of `tlsf.h`, each in a block
  marked "SOS additions":
  - `tlsf_largest_free_class()`: the lower bound of the largest non-empty free list's size
    class, from the two bitmaps in O(1). `core/psheap.c` turns it into the largest request that
    surely succeeds, for admission checks.
  - `tlsf_resize_in_place()`: `tlsf_realloc()` without the move. It grows into a free next block
    or shrinks, else returns NULL. `core/psheap.c` uses it so that a block that has to move is
    copied outside the pool's lock.
  - `tlsf_malloc_near()`: `tlsf_malloc()` that also looks in the request's own size class, so that
    a freed block can serve its own size again (upstream starts at the next class up). For a Lua
    script's arena (`src/lua/lua_mem.c`), which is as small as 16 KB and often nearly full.
  - `tlsf_memalign_top()`: `tlsf_memalign()` that cuts the block from the end of the free block
    it finds. `core/psheap.c` uses it for the memory of a script or a program, so that small blocks
    taken meanwhile don't lie behind it and split the pool when it is freed. As
    `tlsf_malloc_near()`, it also finds the hole that one of the same size left.
  - `tlsf_top_fits()`: whether `tlsf_memalign_top()` would serve a size now, for admission checks.

To compare with upstream (the diff shows only the additions):

```sh
u=https://raw.githubusercontent.com/mattconte/tlsf/deff9ab509341f264addbd3c8ada533678591905
diff <(curl -sL $u/tlsf.c | sed 's/\r$//') lib/tlsf/tlsf.c
```

On a 32-bit build TLSF aligns blocks to 4 bytes. `core/psheap.c` asks for 8, as newlib's malloc
gives, through `tlsf_memalign()`; `src/lua/lua_mem.c` by the sizes it asks for.
