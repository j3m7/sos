-- SPDX-License-Identifier: GPL-3.0-or-later
-- Copyright (C) 2026 Julio Martinez
--
-- tools/board/torture.py's core 1 lane: follow.lua <in> <out> <last line>. Reads a file that
-- another session is appending to, until its last line has come, and writes to <out> the SHA-256
-- and the length of all it read.

local path, out, last = arg[1], arg[2], arg[3] .. "\n"
local at, got, till = 0, {}, sos.uptime() + 150
local why = "no last line"
while sos.uptime() < till do
  sos.stat(path)    -- any other request than a read lets go of the file: a read at the end that an
                    -- earlier one reached is answered without a look at what came since
  local s, err = sos.read(path, at, 4096)
  if s and #s > 0 then
    at = at + #s
    got = { table.concat(got) .. s }
    if got[1]:sub(-#last) == last then
      sos.write(out, sos.hash("sha256", got[1]) .. " " .. at .. "\n")
      return
    end
  else
    why = err or why
    sos.sleep(100)
  end
end
sos.write(out, "gave up after " .. at .. " bytes: " .. why .. "\n")
