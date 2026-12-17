#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# H3 (docs/design/ext4.md §9): lwext4's stack and size on the board. Compiles lib/lwext4 and
# SOS's code over it (cmake/lwext4.cmake's lists) for the RP2350 with the release image's flags
# and GCC's call graph (-fcallgraph-info=su), then:
#   - the deepest stack below each lwext4 call SOS makes (tools/stack-depth.py), the block
#     device's read and write (called through pointers) counted as --indirect bytes;
#   - the code and data that a program calling those functions links (--gc-sections), with
#     extended attributes off (SOS's configuration) and on.
#
#   tools/ext4-stack.sh [--indirect BYTES]
#
# Needs arm-none-eabi-gcc with newlib; writes only to a temporary directory.

set -euo pipefail
cd "$(dirname "$0")/.."
root=$PWD
indirect=0
if [[ ${1-} == --indirect ]]; then
    indirect=${2:?--indirect needs a number}
fi

work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

# The release image's code generation flags (CMakeLists.txt, the Pico SDK's for the RP2350).
flags=(-mcpu=cortex-m33 -mthumb -march=armv8-m.main+fp+dsp -mfloat-abi=softfp -O2 -std=gnu11
       -fno-math-errno -ffunction-sections -fdata-sections -fstack-protector-strong -DNDEBUG
       -I"$root/config/lwext4" -I"$root/lib/lwext4/include" -I"$root/src" -w)

# The sources from cmake/lwext4.cmake: one list, read here rather than repeated.
mapfile -t lwext4 < <(sed -nE 's|^ *\$\{LWEXT4_DIR\}/(src/[a-z0-9_]+\.c)\)?$|lib/lwext4/\1|p' \
    cmake/lwext4.cmake)
pat='s|^ *\$\{CMAKE_CURRENT_LIST_DIR\}/\.\./(src/fs/[a-z0-9_]+\.c)\)?$|\1|p'
mapfile -t sos < <(sed -nE "$pat" \
    cmake/lwext4.cmake)
((${#lwext4[@]} > 10 && ${#sos[@]} > 0)) || { echo "ext4-stack: no sources read" >&2; exit 1; }

# The calls the file layer and `sd format` make (ext4.md §4, §5.5, §5.6).
roots=(ext4_mount ext4_umount ext4_recover ext4_journal_start ext4_journal_stop ext4_cache_flush
       ext4_fopen ext4_fclose ext4_fread ext4_fwrite ext4_fseek ext4_ftruncate ext4_fremove
       ext4_frename ext4_dir_open ext4_dir_entry_next ext4_dir_mk ext4_dir_rm ext4_mode_set
       ext4_owner_set ext4_mtime_set ext4_raw_inode_fill ext4_format ext4_shape_check)

build() {       # build <dir> <extra flag>...
    local dir=$1
    shift
    mkdir -p "$dir"
    local f
    for f in "${lwext4[@]}" "${sos[@]}" "$@"; do
        [[ $f == -* ]] && continue
        arm-none-eabi-gcc "${flags[@]}" "${extra[@]}" -fcallgraph-info=su -c "$root/$f" \
            -o "$dir/$(basename "${f%.c}").o" -dumpdir "$dir/"
    done
}

extra=()
build "$work/off"
echo "== stack (extended attributes off, as SOS builds it; indirect calls $indirect B)"
root_args=()
for r in "${roots[@]}"; do root_args+=(--root "$r"); done
python3 tools/stack-depth.py --indirect "$indirect" --top 12 "${root_args[@]}" "$work"/off/*.ci

# The size a program calling the roots links: a stub that references each, with the allocator
# hooks stubbed and newlib for the rest. Counted: the functions and data of lwext4's and SOS's
# objects that the linker kept (newlib's share, such as snprintf, is shared with the image).
stub() {        # stub <dir> <root>...
    local dir=$1
    shift
    {
        echo '#include <stddef.h>'
        echo 'void *ext4_mem_raw_alloc(size_t n, _Bool big) { (void)n; (void)big; return 0; }'
        echo 'void ext4_mem_raw_free(void *p) { (void)p; }'
        local r
        for r in "$@"; do echo "extern char ${r}[];"; done
        echo "void *const keep[] = { $(printf '%s, ' "$@") };"
        echo 'void _start(void) { for (;;) ; }'
    } > "$dir/stub.c"
    arm-none-eabi-gcc "${flags[@]}" -nostartfiles -specs=nosys.specs -Wl,--gc-sections \
        -Wl,-u,keep -Wl,-e,_start "$dir/stub.c" "$dir"/*.o -o "$dir/stub.elf" \
        > "$dir/ld.log" 2>&1 ||
        { cat "$dir/ld.log" >&2; exit 1; }
    # Our objects' symbols, and their sizes in the linked program.
    local ours
    ours=$(arm-none-eabi-nm --defined-only "$dir"/*.o | awk 'NF == 3 { print $3 }' | sort -u)
    arm-none-eabi-nm -S --size-sort "$dir/stub.elf" | awk -v list="$ours" '
        BEGIN { n = split(list, a, "\n"); for (i = 1; i <= n; i++) mine[a[i]] = 1 }
        NF == 4 && ($4 in mine) {
            s = strtonum("0x" $2)
            if ($3 ~ /[tT]/) text += s; else if ($3 ~ /[rR]/) ro += s; else data += s
        }
        END { printf "  code %d B, read-only data %d B, data and bss %d B\n", text, ro, data }'
}
xattr_roots=(ext4_setxattr ext4_getxattr ext4_listxattr ext4_removexattr)
echo
echo "== size, extended attributes off (SOS's configuration)"
stub "$work/off" "${roots[@]}"
extra=(-DCONFIG_XATTR_ENABLE=1)
build "$work/on" lib/lwext4/src/ext4_xattr.c
echo "== size, extended attributes on and their four calls used"
stub "$work/on" "${roots[@]}" "${xattr_roots[@]}"
