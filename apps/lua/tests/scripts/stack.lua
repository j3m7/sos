-- SPDX-License-Identifier: GPL-3.0-or-later
-- Copyright (C) 2026 Julio Martinez
--
-- lua stack.lua <case>: calls that lead through C again and again, each in another way, until Lua says stop. Prints how it ended and how deep it
-- came. At every level it also does what takes most stack without calling deeper: a pattern at the matcher's own limit, a long number, a file,
-- a date, nested functions as precompiled code, a traceback. stack.sh measures; test.sh runs some with the program as it is installed.
local depth = 0
local pattern, subject = ("a*"):rep(199) .. "b", ""
local nested = assert(load(("return function() "):rep(12) .. ("end "):rep(12)))
local function leaf()
    depth = depth + 1
    string.find(subject, pattern)
    string.format("%.99f %a", 1e300, depth / 3)
    local f = io.open("stack.tmp", "w")
    if f then f:write(depth, "\n"):close() end
    os.date()
    load(string.dump(nested))
    debug.traceback()
end

local cases = {}
function cases.gsub() leaf() return (("a"):gsub("a", cases.gsub)) end
function cases.gsub_captures() leaf() return (("a"):rep(32):gsub(("(a)"):rep(32), cases.gsub_captures)) end
function cases.gsub_index()         -- the same, and what to put there comes from a table's __index
    leaf()
    return (("a"):rep(32):gsub(("(a)"):rep(32), setmetatable({}, {__index = cases.gsub_index})))
end
function cases.pcall() leaf() local ok, e = pcall(cases.pcall) if not ok then error(e, 0) end end
function cases.xpcall() leaf() local ok, e = xpcall(cases.xpcall, debug.traceback) if not ok then error("again", 0) end end
function cases.sort() leaf() table.sort({1, 2, 3}, function() cases.sort() end) end
function cases.sort_deep()          -- the comparison comes from as deep in sort's own recursion as 4,000 elements get it
    leaf()
    local t, n = {}, 0
    for i = 1, 4000 do t[i] = i end
    table.sort(t, function(a, b) n = n + 1 if n == 7990 then cases.sort_deep() end return a < b end)
end
function cases.index() leaf() return setmetatable({}, {__index = cases.index}).x end
function cases.arith() leaf() return "1" + setmetatable({}, {__add = cases.arith}) end
function cases.concat() leaf() return table.concat(setmetatable({}, {__index = cases.concat, __len = function() return 1 end})) end
function cases.format() leaf() return string.format("%s", setmetatable({}, {__tostring = cases.format})) end
function cases.print() leaf() print(setmetatable({}, {__tostring = cases.print})) end
function cases.resume() leaf() local ok, e = coroutine.resume(coroutine.create(cases.resume)) if not ok then error(e, 0) end end
function cases.wrap() leaf() coroutine.wrap(cases.wrap)() end
function cases.close_coroutine()
    leaf()
    local co = coroutine.create(function() local x <close> = setmetatable({}, {__close = cases.close_coroutine}) coroutine.yield() end)
    coroutine.resume(co)
    local ok, e = coroutine.close(co)
    if not ok then error(e, 0) end
end
function cases.close() leaf() local x <close> = setmetatable({}, {__close = cases.close}) end
function cases.load() leaf() local f, e = load(function() cases.load() end) if not f then error(e, 0) end end
function cases.load_in_brackets()   -- the parser asks for more in the middle of something nested
    leaf()
    local n = 0
    local f, e = load(function() n = n + 1 if n == 1 then return "return {{{" end cases.load_in_brackets() end)
    if not f then error(e, 0) end
end
function cases.require()
    leaf()
    local name = "m" .. depth
    package.preload[name] = cases.require
    require(name)
end
function cases.search()             -- a searcher of package.searchers that requires
    leaf()
    package.searchers[2] = cases.search
    require("m" .. depth)
end
function cases.dofile()
    leaf()
    STEP = cases.dofile
    local f = assert(io.open("stack.lua.tmp", "w"))
    f:write("STEP()"):close()
    dofile("stack.lua.tmp")
end
function cases.gc() leaf() setmetatable({}, {__gc = function() leaf() end}) collectgarbage() cases.index() end
local function in_handler(name)     -- the handler of the overflow itself goes on, into the tenth that Lua adds
    return function()
        leaf()
        local _, e = xpcall(cases[name], function() depth = 0 return cases[name]() end)
        error(e, 0)
    end
end
cases.overflow_handler = in_handler("gsub")
cases.overflow_handler_index = in_handler("gsub_index")     -- takes most of all
function cases.handler() leaf() xpcall(error, function() cases.handler() end) end
local function parse(a, b) return function() leaf() local f, e = load(a:rep(500) .. b) if not f then error(e, 0) end end end
cases.parse_brackets = parse("(", "")
cases.parse_tables = parse("x={", "")
cases.parse_tables_in = function() leaf() local f, e = load("x=" .. ("{"):rep(500)) if not f then error(e, 0) end end
cases.parse_functions = function() leaf() local f, e = load(("return function() "):rep(500)) if not f then error(e, 0) end end
cases.parse_blocks = parse("do ", "")
cases.parse_loops = parse("for i = 1, 2 do ", "")
cases.parse_concat = function() leaf() local f, e = load("return x" .. ("..x"):rep(500)) if not f then error(e, 0) end end
cases.parse_deep = function()       -- at the end of a chain of gsub, where the parser's own levels are all that is left
    leaf()
    local f, e = load(("return function() "):rep(500))
    return (("a"):gsub("a", cases.parse_deep))
end

if arg[1] == "list" then
    local names = {}
    for name in pairs(cases) do names[#names + 1] = name end
    table.sort(names)
    print(table.concat(names, " "))
else
    local ok, e = pcall(cases[arg[1]])
    print(ok, (tostring(e):match("C stack overflow") or tostring(e):match("error in error handling") or tostring(e)), depth)
    os.remove("stack.tmp")
    os.remove("stack.lua.tmp")
end
