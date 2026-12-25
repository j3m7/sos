-- SPDX-License-Identifier: GPL-3.0-or-later
-- Copyright (C) 2026 Julio Martinez
--
-- tools/board/torture.py's core 1 lane: computes until `core1 stop`, or for two minutes.

local till, x = sos.uptime() + 120, 0
while sos.uptime() < till do
  for i = 1, 10000 do x = (x * 31 + i) % 1000003 end
end
