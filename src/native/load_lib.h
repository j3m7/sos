// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A native program's shared libraries (docs/design/shared-code.md): files like those of a program in two parts, whose code all
// programs read and whose data each has for itself. As for the program (load.h) there are two halves:
//   - the runner's, privileged: which libraries a file names, and where each one's parts go (load_elf.c);
//   - link_fix() (link_fix.c), in the box: it finds the names and puts the addresses in, for the program and its libraries.
// Pure, tested on the host. Nothing here assumes the core that the program runs on.

#ifndef SOS_NATIVE_LOAD_LIB_H
#define SOS_NATIVE_LOAD_LIB_H

#include <stdbool.h>
#include <stdint.h>

#include "native/load.h"

#define LOAD_LIBS     BOX_LIBS
#define LOAD_MODULES  (1 + LOAD_LIBS)   // number 0 is the program
#define LOAD_LIB_NAME 32u               // "libc.so.1", its end included
#define LOAD_LIB_MORE 60u               // its note: a program's, and the file's SHA-256
#define LOAD_LIB_HASH 28u               // where that is in the note, 32 bytes
#define LOAD_DYNAMIC  256u              // the most that is read of a dynamic section
#define LOAD_DESCS    1024u             // bytes of the arena that own_size() adds for link_fix()'s table

// The dynamic section, which names the libraries: where it is in the file and how many bytes. 0: it has none (*why is NULL), or the
// file is no good (*why).
uint32_t load_dynamic_at(const uint8_t head[LOAD_HEAD], uint64_t file, bool lib, uint32_t *len, const char **why);

// Where in the file the names are, each to be read with LOAD_LIB_NAME bytes at most, or as many as the file has.
typedef struct {
    unsigned needs;
    uint32_t need[LOAD_LIBS];
    uint32_t own;                       // the library's own name; 0: a program
} load_names_t;
const char *load_names(load_names_t *n, const uint8_t head[LOAD_HEAD], uint64_t file, bool lib, const uint8_t *dynamic, uint32_t len);
// Is it one, with its end in `room` bytes? Letters, digits and "._+-", and no dot first: it is looked for in one directory.
bool load_name_ok(const char *name, uint32_t room);

// As load_more_at(), load_code() and load_wish() for a library: LOAD_LIB_MORE bytes; the code's; and the most its data takes of
// the arena, 0 when it is no library.
uint32_t load_lib_more_at(const uint8_t head[LOAD_HEAD], uint64_t file, const char **why);
uint32_t load_lib_code(const uint8_t head[LOAD_HEAD], const uint8_t more[LOAD_LIB_MORE], uint64_t file, uint32_t *align);
uint32_t load_lib_data(const uint8_t head[LOAD_HEAD], const uint8_t more[LOAD_LIB_MORE], uint64_t file);

// What the file has of its data, from the first byte to the last: how many bytes, and where they begin (*from).
uint32_t load_lib_image(const uint8_t head[LOAD_HEAD], uint64_t file, uint32_t *from);

// Its layout: its code at `code`, its data at the beginning of what is free in the program's arena. `l` is the library's: pieces, `elf`,
// mem.code, and `heap`, where the free memory begins behind its data. Only what is about the code depends on `code`.
// NULL, or why not.
const char *load_lib_layout(load_t *l, const uint8_t head[LOAD_HEAD], const uint8_t more[LOAD_LIB_MORE], uint64_t file,
                            uint32_t code, core1_span_t free);

// What link_fix() needs of all libraries, kept with the program's load_t.
typedef struct {
    uint32_t n;                         // 0: none, and load_fix() does it
    load_elf_t elf[LOAD_LIBS];
    uint8_t uses[LOAD_MODULES][LOAD_LIBS];      // the modules that each one names, in its order; 0: no more
} load_libs_t;

// Of one module, while link_fix() runs: addresses from the module's 0, but for r9.
typedef struct {
    load_elf_t elf;
    uint8_t uses[LOAD_LIBS];
    uint32_t r9, symbols, strings, string_bytes, buckets, n_buckets, n_symbols, relocs, reloc_bytes;
} link_module_t;

// It lies on the program's stack. Everything that link_fix() says is the box's word.
typedef struct {
    uint8_t *host;                      // a test's: where the byte of address `host_at` is; NULL and 0 on a board
    uint32_t host_at;
    uint32_t n;
    link_module_t module[LOAD_MODULES];
    uint32_t heap, heap_end;            // what is free: link_fix() puts the functions' descriptors there, and moves `heap` behind them
    uint32_t descs;                     // where they begin
    uint32_t at, name;                  // for LINK_MISSING: which module wants it, and the name's address; `at` for LINK_DAMAGED too
} link_fix_t;
void link_fixes(link_fix_t *f, const load_t *l, const load_libs_t *libs);

enum { LINK_DONE, LINK_DAMAGED, LINK_NOT_OURS, LINK_MISSING, LINK_NO_ROOM };
int link_fix(link_fix_t *f);

#endif
