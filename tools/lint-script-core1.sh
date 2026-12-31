#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# Core 1's half of the script mailbox is written in one place, src/script/script_core1.c, whatever the
# language (docs/design/micropython.md §3.1): no file of a language (src/lua, src/python) names script_req,
# script_ans, script_left, script_out_head or script_out_err, nor a request's type (LR_*). script_host.c is core 0's side.
# Comments count too: they would describe what isn't there.
#
#   tools/lint-script-core1.sh [<checkout>]      (`just lint`)
#
# Exits 0 when clean, 1 listing the lines.
set -euo pipefail
cd "${1:-$(dirname "$0")/..}"
found=0
while IFS= read -r file; do
    if grep -nHE '\b(script_(req|ans|left|out_head|out_err)\b|LR_[A-Z])' "$file"; then
        found=1
    fi
done < <(find src/lua src/python -name '*.[ch]' 2>/dev/null | sort)
if [[ $found == 1 ]]; then
    echo "lint-script-core1: use script/script_core1.h's functions (docs/design/micropython.md §3.1)" >&2
    exit 1
fi
