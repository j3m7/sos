-- url: addresses for web (RFC 3986): the parts of one, a reference resolved against a page's
-- address, and form data. Plain Lua.
local url = {}

-- The parts of an address: scheme (lower case) and host (as written) or nil, path ("" if none),
-- query and fragment or nil.
function url.parse(s)
  local t = {}
  local rest = s
  local a, frag = rest:match("^([^#]*)#(.*)$")
  if a then rest, t.fragment = a, frag end
  local b, query = rest:match("^([^?]*)%?(.*)$")
  if b then rest, t.query = b, query end
  local scheme, c = rest:match("^(%a[%w+.-]*):(.*)$")
  if scheme then t.scheme, rest = scheme:lower(), c end
  local host, d = rest:match("^//([^/]*)(.*)$")
  if host then t.host, rest = host, d end
  t.path = rest
  return t
end

function url.build(t)
  return (t.scheme and t.scheme .. ":" or "") .. (t.host and "//" .. t.host or "") .. t.path ..
         (t.query and "?" .. t.query or "") .. (t.fragment and "#" .. t.fragment or "")
end

-- A path without its "." and ".." segments (RFC 3986 5.2.4); empty segments stay.
local function no_dots(path)
  if not path:find(".", 1, true) then return path end
  local out, n = {}, 0
  local floor = path:sub(1, 1) == "/" and 1 or 0     -- the leading "" is never popped
  local i, len = 1, #path
  while true do
    local j = path:find("/", i, true)
    local seg = path:sub(i, (j or len + 1) - 1)
    if seg == "." or seg == ".." then
      if seg == ".." then
        if n > floor and out[n] ~= ".." then
          out[n] = nil
          n = n - 1
        elseif floor == 0 then                       -- above where a relative path starts
          n = n + 1
          out[n] = ".."
        end
      end
      if not j then n = n + 1 out[n] = "" end        -- "a/." and "a/.." end in a directory
    else
      n = n + 1
      out[n] = seg
    end
    if not j then break end
    i = j + 1
  end
  return table.concat(out, "/", 1, n)
end

-- A reference as it may be sent: no blanks or controls at its ends, none inside, and bytes a
-- request line can't carry (blanks, quotes, past ASCII) percent-encoded.
function url.clean(ref)
  local a, b = 1, #ref
  while a <= b and (ref:byte(a) <= 32 or ref:byte(a) == 127) do a = a + 1 end
  while b >= a and (ref:byte(b) <= 32 or ref:byte(b) == 127) do b = b - 1 end
  ref = ref:sub(a, b):gsub("[\r\n\t]", "")
  return (ref:gsub('[^!#-;=?-~]', function(c) return ("%%%02X"):format(c:byte()) end))
end

-- The address a reference on a page at `base` means, whole and cleaned.
function url.resolve(base, ref)
  ref = url.clean(ref)
  local r = url.parse(ref)
  if r.scheme then
    r.path = r.host and no_dots(r.path) or r.path
    return url.build(r)
  end
  local b = url.parse(base)
  local t = {scheme = b.scheme, fragment = r.fragment}
  if r.host then
    t.host, t.path, t.query = r.host, no_dots(r.path), r.query
  else
    t.host = b.host
    if r.path == "" then
      t.path = b.path
      t.query = r.query or b.query
    else
      if r.path:sub(1, 1) == "/" then
        t.path = no_dots(r.path)
      elseif b.host and b.path == "" then
        t.path = no_dots("/" .. r.path)
      else
        t.path = no_dots((b.path:match("^(.*/)") or "") .. r.path)
      end
      t.query = r.query
    end
  end
  if t.host and t.path == "" then t.path = "/" end
  return url.build(t)
end

-- The address without its fragment, and the fragment (decoded) or nil.
function url.split_fragment(s)
  local a, f = s:match("^([^#]*)#(.*)$")
  if not a then return s, nil end
  return a, url.decode(f)
end

function url.decode(s)
  return (s:gsub("%%(%x%x)", function(h) return string.char(tonumber(h, 16)) end))
end

-- A form field's name or value in a query (application/x-www-form-urlencoded).
function url.encode(s)
  s = s:gsub("\r?\n", "\r\n")
  s = s:gsub("[^%w%-%._~ ]", function(c) return ("%%%02X"):format(c:byte()) end)
  return (s:gsub(" ", "+"))
end

-- name=value pairs ({name, value} each) as a query.
function url.query(pairs_)
  local out = {}
  for i, p in ipairs(pairs_) do out[i] = url.encode(p[1]) .. "=" .. url.encode(p[2]) end
  return table.concat(out, "&")
end

-- The host of an https address without its port, lower case; nil if it has none.
function url.hostname(s)
  local t = url.parse(s)
  if not t.host or t.host == "" then return nil end
  return (t.host:gsub("^.*@", ""):gsub(":%d*$", ""):lower())
end

return url
