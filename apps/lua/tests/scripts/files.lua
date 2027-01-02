-- SPDX-License-Identifier: GPL-3.0-or-later
-- Copyright (C) 2026 Julio Martinez
--
-- Files with Lua's own io and os, a script as precompiled code, and a file of os.tmpname().
local name = os.tmpname()
local f = assert(io.open(name, "w"))
assert(f:write("one\n", 2, "\n", 3.5, "\n"))
assert(f:close())
f = assert(io.open(name, "a+"))
assert(f:write("end"))
assert(f:seek("set") == 0)
assert(f:read("l") == "one" and f:read("n") == 2 and f:read("n") == 3.5 and f:read("a") == "\nend")
f:close()
local n = 0
for line in io.lines(name) do n = n + #line end
assert(n == 3 + 1 + 3 + 3)
assert(os.rename(name, "moved"))
assert(not io.open(name))

f = assert(io.open("code", "wb"))
f:write(string.dump(load("return ... + 1"))):close()
assert(assert(loadfile("code", "b"))(41) == 42)
assert(os.remove("moved") and os.remove("code"))
local ok, why, number = os.remove("moved")
assert(not ok and why:find("No such file", 1, true) and number == 2)
print("ok")
