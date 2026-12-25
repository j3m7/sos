-- files/ under plain Lua 5.5, from the repository's top directory: lua tests/fileio.lua
-- Run with LuaFileSystem and without it (hostlfs.lua): the same results. A card that is full is
-- Linux's /dev/full.
package.path = "files/?.lua;" .. package.path
local passed, failed = 0, 0
local function ok(cond, what)
  if cond then passed = passed + 1 else failed = failed + 1 print("FAIL  " .. what) end
end

local dir = os.tmpname()
os.remove(dir)

local function all(files, with)
  local function is(cond, what) ok(cond, with .. ": " .. what) end
  local d = dir .. "/it's/a b"
  is(files.mkdir(d) and files.is_dir(d) and files.mkdir(d), "a directory and those above it, twice")
  local a = d .. "/a.dat"
  is(files.write(a, "12345\n") and files.append(a, "6") and files.read(a) == "12345\n6", "write, append, read")
  is(files.read(a, 2, 3) == "345" and files.read(a, 5) == "\n6" and files.read(a, 99, 4) == "", "a part, and past the end")
  is(files.write(d .. "/empty", "") and files.read(d .. "/empty") == "", "an empty file")
  is(files.exists(a) and files.exists(d) and not files.exists(d .. "/none") and not files.is_dir(a), "what is there")
  is(files.size(a) == 7 and not files.size(d .. "/none"), "its size")
  is(math.abs(files.time(a) - os.time()) < 60 and not files.time(d .. "/none"), "its time")
  local s, why = files.read(d .. "/none")
  is(not s and why == "No such file or directory", "why, without the path: " .. tostring(why))
  is(not files.write(d .. "/no/file", "x") and not files.mkdir(a .. "/x"), "no directory to write in, or make one in")
  is(files.replace(a, "new") and files.read(a) == "new" and not files.exists(a .. ".tmp"), "replaced")
  is(not files.replace(d .. "/no/file", "x"), "nowhere to put it")
  files.write(d .. "/.hidden", "x")
  is(table.concat(files.names(d), " ") == ".hidden a.dat empty", "the names, sorted")
  is(table.concat(files.names(d, function(n) return n:match("^(.+)%.dat$") end), " ") == "a", "those picked")
  is(not files.names(a) and not files.names(d .. "/none"), "no directory, no names")
  is(files.remove_dir(d) and not files.exists(d) and files.remove_dir(d), "gone with its files; again is no error")
  local f = io.open("/dev/full", "w")
  if f then
    f:close()
    for _, n in ipairs({ 1, 100000 }) do        -- one that fails at the close, one at the write
      for _, how in ipairs({ "write", "append" }) do
        local done, full = files[how]("/dev/full", ("x"):rep(n))
        is(not done and full == "No space left on device", ("a full card, %s of %d: %s"):format(how, n, tostring(full)))
      end
    end
    -- a replacement that doesn't fit: the old file stays, and nothing beside it
    files.mkdir(dir)
    files.write(dir .. "/page", "old")
    os.execute("ln -s /dev/full '" .. dir .. "/page.tmp'")
    local done, full = files.replace(dir .. "/page", "new")
    is(not done and full == "No space left on device" and files.read(dir .. "/page") == "old" and
      table.concat(files.names(dir), " ") == "it's page", "a replacement that doesn't fit")
    os.remove(dir .. "/page")
  end
  -- SOS puts the path before what a file's own calls say too: it is taken off
  local open0 = io.open
  local fail = {}
  for _, name in ipairs({ "read", "write", "close", "seek" }) do fail[name] = function(f) return nil, f.path .. ": card full", 28 end end
  io.open = function(path) return setmetatable({ path = path }, { __index = fail }) end
  for _, how in ipairs({ "write", "append", "replace" }) do
    local done, said = files[how]("some/page", "x")
    is(done == nil and said == "card full", how .. " says why, without the path: " .. tostring(said))
  end
  is(select(2, files.read("some/page")) == "card full" and select(2, files.read("some/page", 5, 1)) == "card full", "so does a read")
  io.open = open0
  files.remove_dir(dir .. "/it's")
  files.remove_dir(dir)
end

local has, real = pcall(require, "lfs")
if has then all(require("fs"), "LuaFileSystem") else print("LuaFileSystem isn't installed: only hostlfs.lua is tested") end
package.loaded.fs, package.loaded.lfs = nil, nil
package.preload.lfs = function() error("not here") end
all(require("fs"), "hostlfs")
ok(package.loaded.hostlfs, "hostlfs.lua in its place")

-- An SOS without lfs says so.
package.loaded.fs = nil
sos = {}
local good, why = pcall(require, "fs")
sos = nil
ok(not good and tostring(why):find("needs a newer SOS"), "an older SOS: " .. tostring(why))

print(("%d passed, %d failed"):format(passed, failed))
os.exit(failed == 0)
