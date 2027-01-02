-- Strings of 3,000 characters that become garbage, with so many KB in use. With 1 MB and Lua's usual settings of the collector they fail
-- from about 600 on, as one of Lua's text buffers doesn't collect before it says "not enough memory".
local live = {}
for i = 1, tonumber(arg[1]) do live[i] = ("x"):rep(970) .. i end
for i = 1, 2000 do local s = ("y"):rep(3000) .. i end
print("ok")
