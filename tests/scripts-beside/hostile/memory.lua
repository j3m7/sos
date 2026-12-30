-- SPDX-License-Identifier: GPL-3.0-or-later
-- Copyright (C) 2026 Julio Martinez
--
-- memory.lua: takes memory until there is none, in small pieces and then in the largest, three times. Each time it gets an error, and
-- all of it is free again after it. Says "held".

local function small() local t = {} for i = 1, math.huge do t[i] = ("x"):rep(100) .. i end end
local function large() local s = "0123456789abcdef" while true do s = s .. s end end
for _ = 1, 3 do
    for _, way in ipairs { small, large } do
        local ok, why = pcall(way)
        if ok or not tostring(why):find("memory") then print("got through: " .. tostring(why)) os.exit(false) end
        collectgarbage()
    end
end
print("held")
