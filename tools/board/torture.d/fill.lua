-- SPDX-License-Identifier: GPL-3.0-or-later
-- Copyright (C) 2026 Julio Martinez
--
-- tools/board/torture.py's core 1 lane: takes memory until its own limit stops it, saying how far
-- it got: "held <KB>" for every 16 KB, then Lua's "not enough memory".

local t = {}
for kb = 1, 16384 do
  t[kb] = string.rep(string.char(65 + kb % 26), 1024 - 32)
  if kb % 16 == 0 then print("held " .. kb) end
end
print("no limit")
