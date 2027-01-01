#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# gcc.sh [-heap-size=<bytes>] [-stack-size=<bytes>] [-with-strex] <gcc's arguments>: a program for SOS made by GCC, an ELF file
# (docs/design/program-file.md §6), with the startup code alone (start/), not the C library.
# GCC makes atomic operations with strex, which never stores in PSRAM, where a program's data is: a program with one is an error, and
# its file stays. -with-strex: it is meant, for variables in the chip's SRAM.
set -euo pipefail
here=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
heap=0 stack=32768 args=() out=a.out last="" links=1
for a in "$@"; do
    case $a in
    -heap-size=*) heap=${a#*=} ;;
    -stack-size=*) stack=${a#*=} ;;
    -with-strex) links="" ;;
    *) args+=("$a") ;;
    esac
    [ "$last" != -o ] || out=$a
    case $a in -o?*) out=${a#-o} ;; -c | -S | -E | -r) links="" ;; esac
    last=$a
done
[ ${#args[@]} != 0 ] || { echo "usage: gcc.sh [-heap-size=<bytes>] [-stack-size=<bytes>] [-with-strex] <gcc's arguments>" >&2; exit 2; }
# Pages of 32 bytes: code and data as close as the memory protection lets them. No build id: our note stands alone.
"${GCC:-arm-none-eabi-gcc}" -mcpu=cortex-m33 -mthumb -mfloat-abi=softfp -mfpu=fpv5-sp-d16 -fPIE -fvisibility=hidden \
    -ffreestanding -nostdlib -Wl,-pie,--no-dynamic-linker,-z,text,-z,noseparate-code,-z,noexecstack,--build-id=none \
    "-Wl,-z,max-page-size=32,-z,common-page-size=32,-z,stack-size=$stack" "-DSOS_HEAP=$heap" \
    "-I$here/start" "-I$here/../src" "$here/start/start.c" "$here/start/note.c" "${args[@]}" -lgcc
[ -z "$links" ] || python3 -I "$here/tools/apart.py" -only-strex "$out"
