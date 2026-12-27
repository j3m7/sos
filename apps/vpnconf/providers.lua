-- What each provider without a WireGuard file gives, and where in it the settings are.
-- A provider is a function (key text, servers text, decode) that returns the settings, or nil and why:
--   name, private_key, public_key, endpoint, address, dns
-- decode is sos.json.decode. More in README.md.
local M = {}

local function is_key(s)
  return type(s) == "string" and #s == 44 and s:find("^[%w+/]+=$") ~= nil
end

local function trim(s) return (s:gsub("^%s+", ""):gsub("%s+$", "")) end

-- key: the answer of .../v1/users/services/credentials, or the key alone.
-- servers: the answer of .../v1/servers/recommendations or .../v1/servers. The first one that is online
-- and has WireGuard is taken.
function M.nordvpn(key, servers, decode)
  local private = trim(key)
  if not is_key(private) then
    local t = decode(key)
    private = type(t) == "table" and t.nordlynx_private_key
    if not is_key(private) then return nil, "the key file has no nordlynx_private_key" end
  end
  local list, err = decode(servers)
  if type(list) ~= "table" then return nil, "the servers file isn't JSON: " .. tostring(err) end
  for _, s in ipairs(list) do
    for _, t in ipairs(type(s) == "table" and s.status == "online" and s.technologies or {}) do
      for _, m in ipairs(t.identifier == "wireguard_udp" and t.metadata or {}) do
        if m.name == "public_key" and is_key(m.value) and type(s.station) == "string"
           and s.station:find("^%d+%.%d+%.%d+%.%d+$") then
          return {name = s.hostname, private_key = private, public_key = m.value,
                  endpoint = s.station .. ":51820", address = "10.5.0.2/32",
                  dns = "103.86.96.100, 103.86.99.100"}
        end
      end
    end
  end
  return nil, "the servers file has no server that is online and has WireGuard"
end

return M
