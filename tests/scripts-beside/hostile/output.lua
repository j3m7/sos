-- SPDX-License-Identifier: GPL-3.0-or-later
-- Copyright (C) 2026 Julio Martinez
--
-- output.lua: prints without end and never waits. Ends only by a stop. Send it to a file or read it: its own output must be all that waits.

local line = ("0123456789"):rep(20)
while true do print(line) end
