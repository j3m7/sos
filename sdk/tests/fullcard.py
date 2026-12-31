#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
"""fullcard.py <SOS checkout> <directory> <program> [arguments]: tools/run.py with a card that has CARD_FREE bytes
left. A write to a file takes what fits, the next one fails (ENOSPC). CARD_AGAIN: only one fails, then there is room."""
import os
import sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "../tools"))
import run

WRITE, ENOSPC = 4, 28


class FullCard(run.Program):
    free = int(os.environ.get("CARD_FREE", 1 << 30))

    def serve(self, n, a):
        if n != WRITE or a[0] < 3:
            return super().serve(n, a)
        if not self.free:
            if os.environ.get("CARD_AGAIN"):
                self.free = 1 << 30
            return -ENOSPC
        took = super().serve(n, [a[0], a[1], min(a[2], self.free), *a[3:]])
        self.free -= max(took, 0)
        return took


sys.exit(FullCard(*sys.argv[1:3], sys.argv[3:]).run())
