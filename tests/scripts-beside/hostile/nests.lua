-- SPDX-License-Identifier: GPL-3.0-or-later
-- Copyright (C) 2026 Julio Martinez
--
-- nests.lua: too deep, in Lua, in C calls, in a pattern and in the compiler. Each is an error that it can catch, and it then says
-- "held": the stack's limit faulted for nobody.

local function deep(n) return 1 + deep(n + 1) end
local function inc(n) return (("x"):gsub("x", function() return inc(n + 1) end)) end
local function meta() local t = setmetatable({}, {}) getmetatable(t).__index = function(_, k) return t[k .. "x"] end return t.a end
local ways = {
    function() return deep(1) end,
    function() return inc(1) end,
    meta,
    function() return assert(load(("("):rep(5000) .. "1" .. (")"):rep(5000))) end,
    function() return ("a"):rep(300000):match(("(a?)"):rep(33)) end,
}
for i, way in ipairs(ways) do
    if pcall(way) then print("way " .. i .. " got through") os.exit(false) end
end
print("held")
