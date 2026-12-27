-- vpnconf's tests under plain Lua 5.5, from apps/:
--   lua vpnconf/tests/vpnconf.lua
-- tests/servers.json is an answer of NordVPN's server API of 2026-12-27, cut down, with made-up addresses and keys.
package.path = "vpnconf/?.lua;" .. package.path
local passed, failed = 0, 0
local function ok(cond, what)
  if cond then passed = passed + 1 else failed = failed + 1 print("FAIL  " .. tostring(what)) end
end

-- Enough of sos.json.decode for these files.
local function decode(s)
  local at = 1
  local value
  local function skip() at = s:find("%S", at) or #s + 1 end
  local function str()
    local e = s:find('"', at + 1, true)
    local v = s:sub(at + 1, e - 1)
    at = e + 1
    return v
  end
  function value()
    skip()
    local c = s:sub(at, at)
    if c == '"' then return str() end
    if c == "[" or c == "{" then
      local t, close = {}, c == "[" and "]" or "}"
      at = at + 1
      while true do
        skip()
        if s:sub(at, at) == close then at = at + 1 return t end
        if s:sub(at, at) == "," then at = at + 1 skip() end
        if c == "{" then
          local k = str()
          skip()
          at = at + 1
          t[k] = value()
        else
          t[#t + 1] = value()
        end
      end
    end
    local w = s:match("^[%w%.%-]+", at) or error("not JSON", 0)
    at = at + #w
    return tonumber(w) or w == "true"
  end
  local good, v = pcall(value)
  if not good then return nil, v end
  return v
end

local servers = assert(io.open("vpnconf/tests/servers.json")):read("a")
local KEY = "AAECAwQFBgcICQoLDA0ODxAREhMUFRYXGBkaGxwdHh8="
local PEER = "ERERERERERERERERERERERERERERERERERERERERERE="
local nord = require("providers").nordvpn

local c = nord(KEY .. "\n", servers, decode)
ok(c and c.private_key == KEY and c.public_key == PEER and c.endpoint == "203.0.113.7:51820", "a bare key")
ok(c and c.name == "us1.example", "the server that is offline is passed over")
c = nord('{"id": 1, "nordlynx_private_key": "' .. KEY .. '"}', servers, decode)
ok(c and c.private_key == KEY, "the credentials' answer")
local _, why = nord('{"errors": 1}', servers, decode)
ok(why and why:find("nordlynx_private_key", 1, true), "a refused token")
_, why = nord(KEY, "<html>", decode)
ok(why and why:find("isn't JSON", 1, true), "a page in place of the servers")
_, why = nord(KEY, "[]", decode)
ok(why and why:find("no server", 1, true), "no servers")
_, why = nord(KEY, (servers:gsub(PEER, "x\\nPostUp = y")), decode)
ok(why and why:find("no server", 1, true), "a key that is none")

-- The program, over files in a table.
local files, modes, printed = { ["/key"] = KEY, ["/servers"] = servers }, {}, nil
package.loaded.lfs = { attributes = function(p, what)
  if not files[p] then return nil end
  return what == "mode" and "file" or modes[p] or "rw-r--r--"
end }
sos = { json = { decode = decode } }
local env = setmetatable({ arg = { [0] = "vpnconf/vpnconf.lua" }, print = function(s) printed = s end,
  io = { open = function(p, mode)
    if mode == "w" then
      files[p] = ""
      return { write = function(f, ...) files[p] = files[p] .. table.concat({ ... }) return f end,
               close = function() return true end }
    end
    if not files[p] then return nil, p .. ": no such file" end
    return { read = function() return files[p] end, close = function() return true end }
  end } }, { __index = _G })
local program = assert(loadfile("vpnconf/vpnconf.lua", "t", env))
local function run(...) return pcall(program, ...) end
local good, err = run("nordvpn", "/key", "/servers")
ok(not good and err:find("usage:", 1, true) and err:find("nordvpn", 1, true), err)
good, err = run("nordvpn", "/none", "/servers", "/wg.conf")
ok(not good and err:find("no such file", 1, true), err)
good, err = run("nordvpn", "/key", "/servers", "/wg.conf")
ok(not good and err:find("chmod 600 /wg.conf", 1, true) and files["/wg.conf"] == "", err)
modes["/wg.conf"] = "rw-------"
good, err = run("nordvpn", "/key", "/servers", "/wg.conf")
ok(good, err)
ok(printed and printed:find("us1.example. Now, as root: wg import /wg.conf", 1, true) and not printed:find(KEY, 1, true), printed)
ok(files["/wg.conf"] == [[
[Interface]
PrivateKey = ]] .. KEY .. [[

Address = 10.5.0.2/32
DNS = 103.86.96.100, 103.86.99.100

[Peer]
PublicKey = ]] .. PEER .. [[

AllowedIPs = 0.0.0.0/0
Endpoint = 203.0.113.7:51820
PersistentKeepalive = 25
]], files["/wg.conf"])
print(("%d passed, %d failed"):format(passed, failed))
os.exit(failed == 0)
