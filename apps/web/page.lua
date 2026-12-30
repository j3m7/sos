-- page: a page fetched to the card and laid out there (store.lua), a piece at a time, so the
-- browser can show its start while the rest is still being read. HTTPS is `sos.http` (on a
-- workstation, host.lua's stand-in).
local page = {}

local fs = require("fs")
local url = require("url")
local html = require("html")
local render = require("render")
local text = require("text")
local store = require("store")

local CHUNK = 8192                      -- of the source, a step
local MAX_BODY = 4 * 1024 * 1024        -- a page at most
local MAX_HOPS = 6
local AGENT = "sos-web/0.1 (text browser; SOS on a microcontroller)"

-- --- fetching ------------------------------------------------------------------------------------

-- An address as this can fetch it: http becomes https (sos.http has no plain http). Returns the
-- address, or nil and why.
function page.fetchable(u)
  local t = url.parse(u)
  if t.scheme == "http" then t.scheme = "https" end
  if t.scheme ~= "https" then return nil, "can't open " .. (t.scheme or "such") .. ": addresses" end
  if not t.host or t.host == "" then return nil, "no host in " .. u end
  if t.host:find("[^%w%.%-:%[%]]") then return nil, "can't open the host name " .. t.host end
  t.fragment = nil
  if t.path == "" then t.path = "/" end
  return url.build(t)
end

-- How much of a POST's answer fits: it comes through the script's memory.
local function post_room()
  local m = sos.mem and sos.mem()
  local free = m and m.script and m.script.limit and (m.script.limit - (m.script.used or 0)) or 2097152
  return math.max(16384, math.min(1024 * 1024, math.tointeger(free // 3) or 16384))
end

-- Fetch `u` into the file `dest`, following redirects. `post` is a form's data, sent with POST.
-- Returns {url = where it came from, status =, reason =, ctype =, encoding = how the body is
-- encoded still (nil for one SOS decoded), posted = the form
-- data went to that address (no redirect took its place)}, or nil and why.
function page.fetch(u, dest, post)
  local hops = 0
  while true do
    local why
    u, why = page.fetchable(u)
    if not u then return nil, why end
    -- gzip: the page may come compressed, some five times smaller, where SOS can decode it
    -- (r.decoded says it did; a firmware without the option sends for the page as it is)
    local opts = {headers = {["User-Agent"] = AGENT, ["Accept"] = "text/html, text/plain;q=0.8, */*;q=0.1"},
                  max_body = MAX_BODY, gzip = true}
    local r
    if post then
      opts.max_body, opts.content_type = post_room(), "application/x-www-form-urlencoded"
      r, why = sos.http.post(u, post, opts)
    else
      r, why = sos.http.download(u, dest, opts)
    end
    if not r then
      -- the card's approved roots weren't in use: the site's may be among them, so nothing to add
      local unused = tostring(why):match("approved root list wasn't used %((.-)%); see")
      if unused then
        why = "Root list not used; see 'tls roots': " .. unused
      elseif tostring(why):find("root this firmware trusts", 1, true) then
        -- the command first: the bottom row cuts what doesn't fit
        why = "Not trusted. As root: tls roots add " .. (url.hostname(u) or "<host>") .. " (its root is missing)"
      end
      return nil, why
    end
    local st, h = r.status, r.headers or {}
    if (st == 301 or st == 302 or st == 303 or st == 307 or st == 308) and h.location then
      hops = hops + 1
      if hops > MAX_HOPS then return nil, "too many redirects" end
      u = url.resolve(u, h.location)
      if st ~= 307 and st ~= 308 then post = nil end
    else
      local posted = post ~= nil
      if r.body then                    -- not a download's 200: the body came in memory
        local ok, werr = fs.write(dest, r.body)
        if not ok then return nil, "saving the page: " .. tostring(werr) end
      end
      return {url = u, status = st, reason = r.reason, ctype = h["content-type"],
              encoding = not r.decoded and h["content-encoding"] or nil, posted = posted}
    end
  end
end

-- What a response is: "html", "plain", or nil and why it can't be shown.
function page.kind(res)
  local enc = (res.encoding or ""):lower()
  if enc ~= "" and enc ~= "identity" then
    return nil, "the server sent the page compressed (" .. enc .. "), which SOS can't read"
  end
  local ct = (res.ctype or ""):lower():match("^%s*([^;%s]*)")
  if ct == "" or ct == "text/html" or ct == "application/xhtml+xml" then return "html" end
  if ct:find("^text/") or ct == "application/json" or ct == "application/xml" then return "plain" end
  return nil, "not a page (" .. ct .. "): `fetch` saves it"
end

-- --- a page being laid out -----------------------------------------------------------------------

local D = {}
D.__index = D

-- Lay out the source at o.src (a file) for o.width columns. o: url, src, kind ("html" or
-- "plain"), ctype (the Content-Type header, for its charset), width, files (the path the page's
-- own files start with), keep_src (the source isn't the page's to remove), unfold (the menus
-- laid out whole: render.lua). Returns the page (not yet read: step() reads it), or nil and why.
function page.open(o)
  local d = setmetatable({url = o.url, src = o.src, kind = o.kind, ctype = o.ctype,
                          width = o.width, files = o.files, keep_src = o.keep_src,
                          off = 0, done = false, ctl = {}, anc = {}, ancbytes = 0, unfold = o.unfold,
                          frag = o.fragment}, D)
  local why
  d.lines, why = store.new(o.files .. ".txt")
  if not d.lines then return nil, why end
  d.links, why = store.new(o.files .. ".lnk")
  if not d.links then return nil, why end
  local ok
  ok, why = fs.write(o.files .. ".anc", "")
  if not ok then return nil, why end
  d.size = fs.size(o.src) or 0
  -- Whatever the layout let through, no control character reaches a line (but its own marks)
  -- or a link's address: the lines go to a terminal, and both are kept a line each.
  local sink = {}
  function sink.line(s)
    if s:find("[%z\3-\31\127]") then s = s:gsub("[%z\3-\31\127]", "") end
    d.lines:add(text.plain(s))
  end
  function sink.link(spec)
    if spec:find("%c") then spec = spec:gsub("%c", "") end
    d.links:add(spec)
    local n = d.links:count()
    d.lines.tag = n
    if spec:byte() == 67 then d.ctl[n] = d.r.controls[tonumber(spec:sub(2))] end
    return n
  end
  function sink.anchor(name, line)
    name = name:gsub("[%c]", "")
    if #name > 100 then return end
    if name == d.frag and not d.frag_line then d.frag_line = line end
    d.anc[#d.anc + 1] = name .. "\t" .. line .. "\n"
    d.ancbytes = d.ancbytes + #name + 8
    if d.ancbytes > 4096 then d:flush_anchors() end
  end
  d.r = render.new{width = o.width, sink = sink, plain = o.kind == "plain", unfold = o.unfold}
  d.controls, d.forms, d.heads = d.r.controls, d.r.forms, d.r.heads
  if o.kind == "html" then d.parser = html.parser(d.r) end
  return d
end

function D:flush_anchors()
  if #self.anc == 0 then return end
  local ok, why = fs.append(self.files .. ".anc", table.concat(self.anc))
  if not ok then error("writing the page: " .. tostring(why), 0) end
  self.anc, self.ancbytes = {}, 0
end

-- The charset of the page's bytes: the header's, else a <meta>'s in the first piece.
local function charset_of(ctype, first)
  local name = ctype and ctype:lower():match("charset%s*=%s*[\"']?([%w_%-]+)")
  if not name then
    name = first:sub(1, 2048):lower():match("<meta[^>]-charset%s*=%s*[\"']?%s*([%w_%-]+)")
  end
  return name
end

-- Read and lay out one more piece. True while there is more; false once the page is whole (or
-- cut: self.cut says why).
function D:step()
  if self.done then return false end
  local ok, more = pcall(self.step_, self)
  if ok then return more end
  self.done, self.cut = true, tostring(more)
  self.parser = nil
  pcall(self.lines.flush, self.lines)
  pcall(self.links.flush, self.links)
  return false
end

function D:step_()
  local s, why = fs.read(self.src, self.off, CHUNK)
  if not s then error("reading the page: " .. tostring(why), 0) end
  if s == "" then
    if self.parser then
      self.parser:feed(self.reader and self.reader() or "")
      self.parser:finish()
    elseif self.reader then
      self.r.text(self.reader())
    end
    self.r:finish()
    self.lines:finish()
    self.links:finish()
    self:flush_anchors()
    self.done, self.parser = true, nil
    return false
  end
  if not self.reader then
    local name = charset_of(self.ctype, s)
    self.charset = text.charset(name)
    if not self.charset then self.charset, self.odd_charset = "utf-8", name end
    self.reader = text.reader(self.charset)
  end
  self.off = self.off + #s
  local t = self.reader(s)
  if self.parser then self.parser:feed(t) else self.r.text(t) end
  return true
end

function D:title() return self.r.title end

-- The address relative ones on the page start from.
function D:base()
  if not self.base_ or self.base_from ~= self.r.base then
    self.base_from = self.r.base
    self.base_ = self.r.base and url.resolve(self.url, self.r.base) or self.url
  end
  return self.base_
end

-- Link n: "U" and its address as the page wrote it, "C" and a control's number, or "F" and a
-- menu's number.
function D:link(n)
  return self.links:get(n)
end

-- The number of the menu link n opens or folds, or nil if it is no such link.
function D:menu(n)
  local spec = self.links:get(n)
  return spec and spec:byte() == 70 and tonumber(spec:sub(2)) or nil
end

-- Is menu m laid out whole? Then: the line that stands for it and that line's link, once the
-- layout has come to it.
function D:menu_open(m)
  return self.unfold == true or (self.unfold ~= nil and self.unfold[m] == true)
end
function D:menu_at(m)
  local f = self.r.folds[m]
  if f and f.line and self.lines:count() >= f.line then return f.line, f.link end
  return nil
end

-- Every menu but m laid out whole, as a table for page.open's unfold.
function D:menus_but(m)
  local t = {}
  for k in pairs(self.r.folds) do t[k] = true end
  t[m] = nil
  return t
end

-- The line the page's main part starts on, if it says and the layout has come to it.
function D:main_line()
  local l = self.r.main_line
  return l and self.lines:count() >= l and l or nil
end

-- The whole address link n goes to, or nil if it is a control.
function D:target(n)
  local spec = self.links:get(n)
  if not spec or spec:byte() ~= 85 then return nil end
  return url.resolve(self:base(), spec:sub(2))
end

-- The line link n starts on, or nil if it has no text on the page (yet).
function D:link_line(n)
  local from = self.lines:line_before_tag(n)
  local pat = "\1." .. n .. "\2"
  for i = from, math.min(self.lines:count(), from + 8 * store.PER) do
    if self.lines:get(i):find(pat) then return i end
  end
  return nil
end

-- The numbers of the links on line i, in order (a table, empty if none).
function D:links_on(i)
  local out, line = {}, self.lines:get(i)
  if line then
    for digits in line:gmatch("\1.(%d+)\2") do
      local id = tonumber(digits)
      if out[#out] ~= id then out[#out + 1] = id end
    end
  end
  return out
end

-- The line the fragment `name` is at, or nil.
function D:anchor_line(name)
  self:flush_anchors()
  local key, off, held = name .. "\t", 0, ""
  while true do
    local s = fs.read(self.files .. ".anc", off, 8192)
    if not s or s == "" then return nil end
    off = off + #s
    s = held .. s
    local pos = 1
    while true do
      local nl = s:find("\n", pos, true)
      if not nl then break end
      if s:sub(pos, pos + #key - 1) == key then return tonumber(s:sub(pos + #key, nl - 1)) end
      pos = nl + 1
    end
    held = s:sub(pos)
  end
end

-- The first line from `from` on with `needle` in it (ASCII letters in either case), or nil.
function D:search(needle, from)
  needle = needle:lower()
  for i = from, self.lines:count() do
    local line = self.lines:get(i)
    if line ~= "" and line:gsub("\1[^\2]*\2", ""):lower():find(needle, 1, true) then return i end
  end
  return nil
end

-- What submitting the form with control c sends: "get" and the address, or "post", the address
-- and the data.
function D:submit(c)
  local f = self.forms[c.form]
  if not f then return nil end
  local data = {}
  for _, k in ipairs(self.controls) do
    if k.form == c.form and k.name and k.name ~= "" then
      local kind = k.kind
      if kind == "text" or kind == "hidden" then data[#data + 1] = {k.name, k.value}
      elseif kind == "checkbox" or kind == "radio" then
        if k.on then data[#data + 1] = {k.name, k.value} end
      elseif kind == "select" then data[#data + 1] = {k.name, k.values[k.at] or ""}
      elseif kind == "submit" and k == c then data[#data + 1] = {k.name, k.value}
      end
    end
  end
  local action = url.split_fragment(url.resolve(self:base(), f.action))
  if f.method == "post" then return "post", action, url.query(data) end
  local t = url.parse(action)
  t.query = url.query(data)
  return "get", url.build(t)
end

-- The first link after link `after` (0: any) with text on line `from` or below: its number and
-- its line, or nil.
function D:next_link(from, after)
  for i = from, self.lines:count() do
    local line = self.lines:get(i)
    if line:find("\1", 1, true) then
      -- a mark at a line's end has its text on the next line: that is where the link is
      for digits, nxt in line:gmatch("\1.(%d+)\2()") do
        local id = tonumber(digits)
        if id > after and nxt <= #line and line:byte(nxt) ~= 1 then return id, i end
      end
    end
  end
  return nil
end

-- A line as plain text: no marks, and each form control as its value shows.
function D:text(line, control_text)
  if not line:find("\1", 1, true) then return line end
  local out, pos, link = {}, 1, 0
  while true do
    local a, b, id = line:find("\1.(%d*)\2", pos)
    local seg = line:sub(pos, (a or #line + 1) - 1)
    local c = link > 0 and self.ctl[link]
    out[#out + 1] = c and control_text(c, seg) or seg
    if not a then break end
    link, pos = tonumber(id) or 0, b + 1
  end
  return table.concat(out)
end

-- Remove the page's layout, and with remove() its source too.
function D:remove_layout()
  self.lines:remove()
  self.links:remove()
  os.remove(self.files .. ".anc")
end

function D:remove()
  self:remove_layout()
  if not self.keep_src then os.remove(self.src) end
end

return page
