# TLSF in SOS

The PSRAM pool's allocator (docs/design/psram.md §4.6): Matthew Conte's Two-Level Segregated Fit,
version 3.1, BSD-3-Clause (the licence is at the top of `tlsf.h`).

- **Source:** https://github.com/mattconte/tlsf, commit
  `deff9ab509341f264addbd3c8ada533678591905` (2020-03-29), the latest when copied (2026-12-07).
  The upstream is quiet, so SOS keeps this copy rather than a submodule.
- **Line endings:** upstream's CRLF were converted to LF. Of upstream's code only the next
  point changed.
- **`FL_INDEX_MAX` is 24,** where upstream has 30, and 32 on a 64-bit machine. A block can be at most 16 MB, which
  is as much PSRAM as the chip can address, and each larger class would cost 132 bytes in every control block:
  792 bytes less for the pool's, and as much for each script's arena. A larger request fails as any that doesn't
  fit. A pool of more than 16 MB would be refused (`tlsf_add_pool()`).
- **Don't call `tlsf_realloc()`:** given a size past that limit it cuts the block to nothing and
  returns it, where it should fail (upstream's code, unchanged). SOS uses `tlsf_resize_in_place()`.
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

To compare with upstream (the diff shows the additions and `FL_INDEX_MAX`):

```sh
u=https://raw.githubusercontent.com/mattconte/tlsf/deff9ab509341f264addbd3c8ada533678591905
diff <(curl -sL $u/tlsf.c | sed 's/\r$//') lib/tlsf/tlsf.c
```

On a 32-bit build TLSF aligns blocks to 4 bytes. `core/psheap.c` asks for 8, as newlib's malloc
gives, through `tlsf_memalign()`; `src/lua/lua_mem.c` by the sizes it asks for.
