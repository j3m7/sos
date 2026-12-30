-- SPDX-License-Identifier: GPL-3.0-or-later
-- Copyright (C) 2026 Julio Martinez
--
-- files.lua: opens its own file until it is refused, keeps all of them and waits. Says "open <n>", then ends only by a stop. Its files
-- must be closed after it: a second run says the same number.

local held = {}
while #held < 1000 do
    local f = io.open(arg[0], "rb")
    if not f then break end
    held[#held + 1] = f
end
print("open " .. #held)
io.stdout:flush()
while #held > 0 do sos.sleep(1000) end
