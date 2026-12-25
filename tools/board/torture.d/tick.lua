-- SPDX-License-Identifier: GPL-3.0-or-later
-- Copyright (C) 2026 Julio Martinez
--
-- tools/board/torture.py's cron lane: adds the line "tick" to <this script's path>.txt. An entry's
-- script gets no arguments, so each entry has a copy of its own.

assert(sos.append(arg[0] .. ".txt", "tick\n"))
