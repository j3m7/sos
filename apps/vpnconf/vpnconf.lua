-- vpnconf <provider> <key file> <servers file> <out file>: a standard WireGuard file, for SOS's
-- `wg import`, from what a VPN provider gives in place of one (README.md).
local dir = arg[0]:match("^(.*)/[^/]*$") or "."
package.path = dir .. "/?.lua;" .. package.path
local lfs = require("lfs")
local providers = require("providers")

local function stop(why) error("vpnconf: " .. why, 0) end

local function read(path)
  local f, err = io.open(path)
  if not f then stop(err) end
  local s = f:read("a")
  f:close()
  if not s then stop(path .. ": can't be read") end
  return s
end

local name, key, servers, out = ...
if not out or select("#", ...) ~= 4 or not providers[name] then
  local names = {}
  for n in pairs(providers) do names[#names + 1] = n end
  table.sort(names)
  stop("usage: vpnconf <provider> <key file> <servers file> <out file>\nproviders: " .. table.concat(names, ", "))
end

local c, why = providers[name](read(key), read(servers), sos.json.decode)
if not c then stop(why) end

-- The key goes only into a file others can't read. A script can't change a file's mode.
if not lfs.attributes(out, "mode") then
  local f, err = io.open(out, "w")
  if not f then stop(err) end
  f:close()
end
if not (lfs.attributes(out, "permissions") or ""):find("^rw%-%-%-%-%-%-%-") then
  stop(("others can read %s, and a private key goes there. Type 'chmod 600 %s', then this again"):format(out, out))
end
local f, err = io.open(out, "w")
if not f then stop(err) end
-- Not the server's own name: it is text from outside.
local ok, werr = f:write("[Interface]\nPrivateKey = ", c.private_key, "\nAddress = ", c.address, "\nDNS = ", c.dns,
                         "\n\n[Peer]\nPublicKey = ", c.public_key, "\nAllowedIPs = 0.0.0.0/0\nEndpoint = ", c.endpoint,
                         "\nPersistentKeepalive = 25\n")
local closed, cerr = f:close()
if not (ok and closed) then stop(out .. ": " .. tostring(werr or cerr)) end
print(("%s: server %s. Now, as root: wg import %s"):format(out, (tostring(c.name):gsub("[^%w%.%-]", "?")), out))
