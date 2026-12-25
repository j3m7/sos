-- test_lua_file.c's lfs_as_the_library, in an empty directory. It prints the same with LuaFileSystem:
--   mkdir /tmp/e && cd /tmp/e && lua -e 'lfs = require "lfs"' <path>/lfs_same.lua
local function kind(ok, why, n) print(ok, type(why), n) end
local function first(why) print((why:gsub("^.-:%d+: ", ""):gsub("^bad argument.*%((.*)%)$", "%1"):gsub(": .*", ""))) end
local function raises(...) local ok, why = pcall(...) assert(not ok) first(why) end

print(lfs.mkdir("a"))
print(lfs.mkdir("sub/"))
kind(lfs.mkdir("a"))
kind(lfs.mkdir("none/b"))
local f = io.open("b.txt", "w") f:write("hello") f:close()

local names = {}
for name in lfs.dir(".") do names[#names + 1] = name end
table.sort(names)
print(table.concat(names, " "))

local t = lfs.attributes("b.txt")
print(t.mode, t.size, t.permissions, t.nlink, t.ino > 0 and math.type(t.modification) == "integer")
print(lfs.attributes("a", "mode"), lfs.attributes("a").permissions)
local mine = {}
print(lfs.attributes("b.txt", mine) == mine, mine.mode)
local ok, why, n = lfs.attributes("none")
print(ok, (why:gsub(": .*", "")), n)
print(lfs.attributes("b.txt/x"), (select(3, lfs.attributes("b.txt/x"))))
print(lfs.attributes("none", "mode"), (select(3, lfs.attributes("none", "mode"))))
raises(lfs.attributes, "a", "nosuch")
raises(lfs.attributes, "a", 7)
raises(lfs.dir, "none")
raises(lfs.dir, "b.txt")

local it, d, z, closes = lfs.dir("a")
print(type(it), type(d), z, closes == d)
local one, two = d:next(), d:next()
if one > two then one, two = two, one end
print(one, two, d:next() == nil)
raises(it, d)
it, d = lfs.dir("a")
d:close()
d:close()
raises(d.next, d)

lfs.mkdir("a/x") lfs.mkdir("a/x/y") lfs.mkdir("a/x/y/z")
io.open("a/x/y/z/file", "w"):close()
kind(lfs.rmdir("a"))
kind(lfs.rmdir("b.txt"))
kind(lfs.rmdir("none"))
local found = {}
local function walk(dir)
    for name in lfs.dir(dir) do
        if name ~= "." and name ~= ".." then
            local path = dir == "." and name or dir .. "/" .. name
            found[#found + 1] = path
            if lfs.attributes(path, "mode") == "directory" then walk(path) end
        end
    end
end
walk(".")
table.sort(found)
print(table.concat(found, " "))
ok, why, n = lfs.symlinkattributes("b.txt", "target")
print(lfs.symlinkattributes("b.txt", "mode"), ok, (why:gsub(": .*", "")), n)
print(lfs.rmdir("sub"))
print((lfs.attributes("sub")))
