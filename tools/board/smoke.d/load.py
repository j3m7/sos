# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# smoke.py module: CPU load accounting (#655, docs/system.md "CPU load"): `load`, the `load:`
# line of `uptime`, and the `load` health check. Reads only; the scratch directory stays empty.

import boardio          # tools/board, on smoke.py's path

SECTION = "3"
DIR = "/smoke-load"
FILES = []
NEEDS_CARD = False      # reads only: runs on a board without a card

STEPS = [
    ("load: the cores", ("load", [r"^core 0: +\d+ % +\d+ % +\d+ % +\(1, 5, 15 min\)",
                                  r"^core 1: +\d+ % +\d+ % +\d+ %", r"^pass: .*now \d+\.\d ms avg"])),
    ("uptime: load line", ("uptime", [r"^load: core 0 \d+ % \d+ % \d+ %, core 1 \d+ %"])),
    # The load check first runs a minute after boot: health_row() waits for it (#1066).
    ("health: load", boardio.health_step(
        "load", [r"^load +PASS +.*core 0 \d+ %, core 1 \d+ %, pass max \d+ ms"])),
]
