-- host: what web uses of `sos`, on a workstation: HTTPS through curl, the screen through
-- ../tui/tui_ansi.lua. For trying the browser without a board; its package leaves it out. Returns
-- {cache = a directory for the pages' files}.
local io, os = io, os
local fs = require("fs")

local function q(s) return "'" .. tostring(s):gsub("'", "'\\''") .. "'" end

local sos = {}

-- One request with curl: the headers to a file, the body to another.
local function request(u, opts, body)
  local hdr, out = os.tmpname(), os.tmpname()
  local cmd = {"curl", "-sS", "-g", "--max-time", "60", "--max-filesize", tostring(opts.max_body or 32768),
               "-D", q(hdr), "-o", q(out)}
  for name, value in pairs(opts.headers or {}) do
    cmd[#cmd + 1] = "-H " .. q(name .. ": " .. value)
  end
  if opts.gzip then cmd[#cmd + 1] = "--compressed" end   -- curl decodes, as SOS does
  if body then
    cmd[#cmd + 1] = "-H " .. q("Content-Type: " .. (opts.content_type or "text/plain"))
    cmd[#cmd + 1] = "--data-binary " .. q(body)
  end
  cmd[#cmd + 1] = q(u)
  cmd[#cmd + 1] = "2>&1"
  local p = io.popen(table.concat(cmd, " "))
  local said = p:read("a")
  local ok = p:close()
  local head = fs.read(hdr) or ""
  os.remove(hdr)
  if not ok then
    os.remove(out)
    return nil, (said:gsub("%s+$", ""):gsub("^curl: %(%d+%) ", ""))
  end
  local status, reason = head:match("^HTTP/%S+ (%d+) ?([^\r\n]*)")
  local headers = {}
  for name, value in head:gmatch("\n([%w%-]+):[ \t]*([^\r\n]*)") do headers[name:lower()] = value end
  local decoded = opts.gzip and headers["content-encoding"] ~= nil or nil
  return {status = tonumber(status), reason = reason, headers = headers, url = u, decoded = decoded}, out
end

sos.http = {}

function sos.http.download(u, path, opts)
  local r, out = request(u, opts or {})
  if not r then return nil, out end
  if r.status == 200 or r.status == 203 then
    os.rename(out, path)
    r.size = fs.size(path)
  else
    r.body = fs.read(out)
    os.remove(out)
  end
  return r
end

function sos.http.post(u, body, opts)
  local r, out = request(u, opts or {}, body)
  if not r then return nil, out end
  r.body = fs.read(out)
  os.remove(out)
  return r
end

sos.screen = {open = function() return require("tui_ansi").open() end}

_G.sos = sos

local cache = os.tmpname()
os.remove(cache)
os.execute("mkdir -p " .. q(cache))
return {cache = cache, remove = function() os.execute("rm -rf " .. q(cache)) end}
