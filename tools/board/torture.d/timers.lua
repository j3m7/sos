-- SPDX-License-Identifier: GPL-3.0-or-later
-- Copyright (C) 2026 Julio Martinez
--
-- tools/board/torture.py's core 1 lane: timers.lua <count>. Counts a timer's calls, then says
-- "ticks <count>".

local want, n = tonumber(arg[1]), 0
sos.every(0.1, function(id)
  n = n + 1
  if n == want then
    sos.cancel(id)
    print(("ticks %d"):format(n))
  end
end)
