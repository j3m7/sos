-- SPDX-License-Identifier: GPL-3.0-or-later
-- Copyright (C) 2026 Julio Martinez
--
-- tools/board/torture.py's core 1 lane: la.lua <n> <rounds>. Solves n by n systems whose answers
-- are known (sos.la), and says so: "la ok <n> <rounds>".

local n, rounds = math.tointeger(tonumber(arg[1])), math.tointeger(tonumber(arg[2]))
local seed = 12345
local function rnd()
  seed = (seed * 1103515245 + 12345) % 2147483648
  return seed / 2147483648 - 0.5
end
for round = 1, rounds do
  local a, x, b = {}, {}, {}
  for i = 1, n do
    x[i] = rnd()
    a[i] = {}
    for j = 1, n do a[i][j] = rnd() end
    a[i][i] = a[i][i] + n
  end
  sos.la.mv(b, a, x, 1, n, n)
  local indx = assert(sos.la.lu(a, n))
  sos.la.solve(a, n, indx, b)
  for i = 1, n do
    if math.abs(b[i] - x[i]) > 1e-9 then
      print(("la wrong in round %d: x[%d] is %g, not %g"):format(round, i, b[i], x[i]))
      return
    end
  end
end
print(("la ok %d %d"):format(n, rounds))
