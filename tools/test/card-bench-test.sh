#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# Test of tools/board/card-bench.py without a board (tools/test/card-bench-test.py: its readers on a
# real transcript's lines, and whole runs against a fake board over a fake `ssh`), with a slot
# directory and a boards.conf of the test's own. Exits with the number of failed checks.
#
# Usage: tools/test/card-bench-test.sh

set -uo pipefail
root=$(cd "$(dirname "$0")/../.." && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
export SOS_BOARD_SLOTS=$tmp/slots SOS_BOARDS_CONF=$tmp/boards.conf
printf '[CCCCCCCCCCCCCCCC]\nname = bench\nshared = yes\nopen = yes\nhost = board.invalid\n' > "$SOS_BOARDS_CONF"
unset SOS_BOARD_LOCK_NOW
timeout 300 python3 -I "$root/tools/test/card-bench-test.py"
exit $?
