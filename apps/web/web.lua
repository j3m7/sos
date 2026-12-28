-- web: a text browser for SOS, like lynx (web/README.md).
--   web [<address or file>]        the full-screen browser
--   web -d <address or file>       the page as text, printed (for a pipe or a file)
-- On a workstation: lua web/web.lua ..., with curl for the requests.
local here = arg and arg[0] and arg[0]:match("^(.*)/[^/]*$") or "."
package.path = here .. "/?.lua;" .. here .. "/../tui/?.lua;" .. here .. "/../files/?.lua;" .. package.path
local fs = require("fs")              -- before host.lua makes a `sos`: it tells a board by that
local host = rawget(_G, "sos") == nil and require("host") or nil
-- Every module is loaded from here, those that others need first. SOS allows a script 20 nested
-- levels of C calls and of the compiler's own nesting together (docs/lua.md, "Nesting"): a
-- module first loaded from inside another one's load would be compiled that much deeper.
require("html")
local text = require("text")
local url = require("url")
require("store")
require("render")
local page = require("page")

local find, sub, byte = string.find, string.sub, string.byte
local width, cut, fit, plain = text.width, text.cut, text.fit, text.plain

-- Where words typed at "Go to" are searched for: "!w words" names the place, plain words go to
-- SEARCH: FrogFind, since DuckDuckGo's own page at times answers with a picture puzzle, which
-- can't be done here. All of these answer a browser without scripts (tried 2026-12-24).
local ENGINES = {
  d = "https://lite.duckduckgo.com/lite/?q=",
  f = "https://frogfind.com/?q=",       -- DuckDuckGo's results; opens what it finds as plain text
  w = "https://en.wikipedia.org/w/index.php?search=",
  m = "https://old-search.marginalia.nu/search?query=",
}
local SEARCH = "f"
local KEEP = 4                          -- pages back whose files are kept, to return to at once
local WRAP = 100                        -- text is wrapped at the screen's width, at most this

-- Where it is installed says whose it is, or, from the system's area, their modules' directory on package.path.
local home = here:match("^(/home/[^/]+)/") or package.path:match("(/home/[^/;]+)/lib/%?%.lua")
local cache = host and host.cache or home and home .. "/.web"

local HELP = [[<title>web: a text browser</title>
<h1>web</h1>
<p>A text browser for SOS. Pages are read over HTTPS, laid out as text and kept on the card
while they are shown; there are no pictures, no scripts and no cookies.</p>
<h2>Keys</h2>
<dl>
<dt>Down, Up</dt><dd>the next or previous link on the screen, else a line down or up</dd>
<dt>j, k</dt><dd>a line down, up</dd>
<dt>Space or PgDn, b or PgUp</dt><dd>a screen down, up</dd>
<dt>Home, End</dt><dd>the top, the end</dd>
<dt>Tab</dt><dd>the next link, wherever it is</dd>
<dt>Enter or Right</dt><dd>follow the link; edit, tick or choose in a form; send it from a button</dd>
<dt>Left or Backspace</dt><dd>the page before, where it was left</dd>
<dt>g</dt><dd>go to an address, or search for the words typed: they go to FrogFind
(frogfind.com), which shows DuckDuckGo's results. <b>!w words</b> searches in Wikipedia,
<b>!m words</b> with Marginalia, <b>!d words</b> at DuckDuckGo itself, which at times answers
with a picture puzzle</dd>
<dt>G</dt><dd>the same, starting from this page's address</dd>
<dt>/, n</dt><dd>find text on the page, find it again</dd>
<dt>], [</dt><dd>the next, the previous heading</dd>
<dt>m</dt><dd>all the page's menus laid out, or folded again</dd>
<dt>r</dt><dd>read the page again</dd>
<dt>=</dt><dd>this page's address</dd>
<dt>?</dt><dd>this page</dd>
<dt>q</dt><dd>quit</dd>
</dl>
<p>In a question, Enter answers and Ctrl-G leaves it; Ctrl-U clears the line. Ctrl-C stops the
browser, also while a page is on its way.</p>
<h2>What a page looks like</h2>
<p>A page's menus are folded to a line each, <b>[+] Site (12 links)</b>: Enter on the line lays
the menu out, Enter on its <b>[-]</b> line folds it again; <b>m</b> does it for all of them. A
line that says <b>a form</b> has a search box or the like in it. A page that says where its main part
starts is shown from there: Home goes to its top.</p>
<h2>When a site doesn't open</h2>
<p>Many won't at first: a new board trusts no root certificates, and a site under one it lacks answers
"Not trusted". Root adds a site's root once, at the shell, with <b>tls roots add &lt;host&gt;</b>;
after that the site and the others under that root open.</p>
<p>Only https is spoken: an http address is asked for over https. Sites that need cookies, a
login or scripts don't work.</p>
]]

-- --- a page as text, printed ---------------------------------------------------------------------

local function usage()
  print("usage: web [-d] [<address or file>]")
end

local dump = arg[1] == "-d"
local first = dump and arg[2] or arg[1]
if arg[dump and 3 or 2] or (dump and not first) or (first and first:find("^%-")) then return usage() end
if not cache then
  print("web: run it as a user: root's scripts have no home")
  return
end
if not sos.http or not sos.screen then
  print("web: this SOS has no sos.http or no sos.screen; update the image")
  return
end
fs.mkdir(cache)

-- What was typed as an address: a file on the card, an address, or words to search for.
local function address(s)
  s = s:gsub("^%s+", ""):gsub("%s+$", "")
  if s == "" then return nil end
  if s == "about:help" then return s end
  if s:find("^file:") then return s end
  if s:find("^%a[%w+.-]*://") then return url.clean(s) end
  if s:find("^[/~.]") or (not s:find("[%s:]") and fs.exists(s)) then return "file:" .. s end
  if not s:find("%s") and (s:find("^[%w-]+%.[%w.-]*%a") or s:find("^localhost")) then
    return "https://" .. url.clean(s)
  end
  local e, words = s:match("^!(%a)%s+(.+)$")
  if e and ENGINES[e] then return ENGINES[e] .. url.encode(words) end
  return ENGINES[SEARCH] .. url.encode(s)
end

local serial = 0

-- Fetch (or find on the card) what `u` names and start laying it out for `w` columns. `post` is
-- form data. Returns the page, or nil and why.
local function load(u, w, post, unfold)
  serial = serial + 1
  local files = cache .. "/" .. serial
  local base, frag = url.split_fragment(u)
  local o = {url = base, width = w, files = files, fragment = frag, src = files .. ".htm",
             unfold = unfold}
  if base == "about:help" then
    assert(fs.write(o.src, HELP))
    o.kind = "html"
  elseif base:find("^file:") then
    o.src, o.keep_src = url.decode(base:sub(6):gsub("%?.*$", "")), true
    if not fs.exists(o.src) then return nil, o.src .. ": no such file" end
    local name = o.src:lower()
    local first = fs.read(o.src, 0, 512) or ""
    o.kind = (name:find("%.html?$") or first:find("^%s*<[!%a]")) and "html" or "plain"
  else
    local res, why = page.fetch(base, o.src, post)
    if not res then return nil, why end
    o.kind, why = page.kind(res)
    if not o.kind then
      os.remove(o.src)
      return nil, why
    end
    o.url, o.ctype, o.status, o.posted = res.url, res.ctype, res.status, res.posted
    if res.status >= 400 then o.note = res.status .. " " .. (res.reason or "") end
  end
  local d, why = page.open(o)
  if not d then return nil, why end
  d.note, d.is_local, d.posted = o.note, o.keep_src or base == "about:help", o.posted
  return d
end

-- What was typed and ticked in a page's forms, to put back when the page is laid out again. A
-- control is known by the open menu it is in, its form's address, its kind and name, and which of
-- those it is: the page may be laid out with other menus open, and what is in a folded menu isn't
-- laid out at all.
local function control_key(d, c, seen)
  local f = d.forms[c.form]
  local k = (c.menu or 0) .. "\0" .. (f and f.action or "") .. "\0" .. tostring(c.kind) .. "\0" .. tostring(c.name)
  seen[k] = (seen[k] or 0) + 1
  return k .. "\0" .. seen[k]
end

local function form_state(d)
  local t = d.saved or {}               -- of a layout before it: the part not put back yet stays
  local seen = {}
  for _, c in ipairs(d.controls) do t[control_key(d, c, seen)] = {c.value, c.on, c.at} end
  return next(t) and t or nil
end

-- Put it back into the controls laid out since the last call (before a key can reach them).
local function put_form_state(d)
  local saved = d.saved
  if not saved then return end
  d.saved_seen = d.saved_seen or {}
  for i = (d.saved_n or 0) + 1, #d.controls do
    local k = d.controls[i]
    local c = saved[control_key(d, k, d.saved_seen)]
    if c then
      if k.kind == "text" then k.value = c[1]
      elseif k.kind == "select" then k.at = math.min(c[3], #k.labels)
      elseif k.kind == "checkbox" or k.kind == "radio" then k.on = c[2]
      end
    end
  end
  d.saved_n = #d.controls              -- (kept: a control in a menu now folded has no other record)
end

-- The page `old` laid out again for `w` columns, from its source on the card; `old` is gone.
local function relayout(old, w)
  serial = serial + 1
  local saved = form_state(old)
  old:remove_layout()
  local d, why = page.open{url = old.url, src = old.src, kind = old.kind, ctype = old.ctype,
                           width = w, files = cache .. "/" .. serial, keep_src = old.keep_src,
                           unfold = old.unfold}
  if not d then
    old:remove()
    return nil, why
  end
  d.note, d.is_local, d.posted, d.saved = old.note, old.is_local, old.posted, saved
  return d
end

-- Text for the terminal: nothing in it is a control character, whatever it came from.
local function safe(s)
  s = plain(s)
  if find(s, "%c") then s = s:gsub("%c", " ") end
  return s
end

-- What a form control shows in its place on the line.
local function control_text(c, seg)
  local kind = c.kind
  if kind == "text" then
    local v = c.value
    if c.secret then v = string.rep("*", utf8.len(v) or #v) end
    if v == "" and c.hint then v = c.hint end
    return fit(safe(v), c.w, "_")
  elseif kind == "checkbox" then return c.on and "x" or " "
  elseif kind == "radio" then return c.on and "*" or " "
  elseif kind == "select" then return fit(safe(c.labels[c.at] or ""), c.w, " ")
  end
  return seg
end

-- The cache as it should be between runs: empty.
local function empty_cache()
  for _, name in ipairs(fs.names(cache) or {}) do
    local path = cache .. "/" .. name
    if not fs.is_dir(path) then os.remove(path) end
  end
end
empty_cache()                           -- what a run that was stopped left behind

if dump then
  local u = address(first)
  if not u then return usage() end
  local d, why = load(u, 79, nil, true)   -- all of the page: its menus laid out
  if not d then
    print("web: " .. safe(tostring(why)))
    return
  end
  local shown = 0
  repeat
    local more = d:step()
    for i = shown + 1, d.lines:count() do print(d:text(d.lines:get(i), control_text)) end
    shown = d.lines:count()
  until not more
  if d.cut then print("web: the page is cut short: " .. safe(d.cut)) end
  d:remove()
  empty_cache()
  if host then host.remove() end
  return
end
-- --- the browser ---------------------------------------------------------------------------------

local scr, rows, cols
local hist, hi = {}, 0                  -- the pages gone through: {url =, doc =, top =, cur =}
local doc                               -- the one shown
local top, cur = 1, 0                   -- its first line on the screen, and the link chosen (0: none)
local vis = {}                          -- the links on the screen, top to bottom
local msg                               -- what the bottom row says until the next key
local dirty = true
local last_find

local function body() return rows - 2 end
local function wrap_width() return math.min(cols, WRAP) end

local STYLE = {}                        -- attributes, 4 for a link, 8 for the chosen one
for i = 0, 15 do
  local t = {}
  if i & 1 ~= 0 then t[#t + 1] = "bold" end
  if i & 2 ~= 0 then t[#t + 1] = "dim" end
  if i & 8 ~= 0 then t[#t + 1] = "reverse" elseif i & 4 ~= 0 then t[#t + 1] = "underline" end
  STYLE[i] = table.concat(t, " ")
end

-- A line as the screen's spans; the links on it are added to vis.
local function spans(line)
  if not find(line, "\1", 1, true) then return line end
  local out, pos, attr, link = {}, 1, 0, 0
  while true do
    local a, b, ac, id = find(line, "\1(.)(%d*)\2", pos)
    local seg = sub(line, pos, (a or #line + 1) - 1)
    if seg ~= "" then
      local style = attr
      if link > 0 then
        local c = doc.ctl[link]
        if c then seg = control_text(c, seg) end
        style = style | (link == cur and 8 or 4)
        if vis[#vis] ~= link then vis[#vis + 1] = link end
      end
      out[#out + 1] = style ~= 0 and {seg, STYLE[style]} or seg
    end
    if not a then break end
    attr, link = (byte(ac) - 64) & 3, tonumber(id) or 0
    pos = b + 1
  end
  return out
end

local function clamp_top()
  local n = doc and doc.lines:count() or 0
  top = math.max(1, math.min(top, n - body() + 1))
end

-- What the bottom row says of the link chosen.
local function about_link()
  if cur == 0 or not doc then return nil end
  local c = doc.ctl[cur]
  if not c then
    local m = doc:menu(cur)
    if m then return doc:menu_open(m) and "Enter folds this menu" or "Enter lays this menu out" end
    return doc:target(cur)
  end
  local kind = c.kind
  if kind == "submit" then
    local method, to = doc:submit(c)
    if not method then return nil end
    return "Enter sends the form (" .. method .. ") to " .. to
  elseif kind == "text" then return "Enter edits " .. (c.name and cut(c.name, 30) or "the field")
  elseif kind == "select" then return "Enter chooses the next of " .. #c.labels
  end
  return "Enter ticks it"
end

local function draw()
  local n = doc and doc.lines:count() or 0
  local right = ""
  if doc then
    if n > 0 then right = (" %d-%d of %d"):format(top, math.min(top + body() - 1, n), n) end
    if not doc.done then
      right = right .. (" (%d%%)"):format(doc.size > 0 and doc.off * 100 // doc.size or 0)
    end
    right = right .. " "
  end
  local title = safe(doc and (doc:title() or doc.url) or "web")
  scr:row(1, {{fit(" " .. title, cols - width(right)) .. right, "reverse"}})
  vis = {}
  for r = 1, body() do
    local line = doc and doc.lines:get(top + r - 1)
    scr:row(r + 1, line and spans(line) or "")
  end
  local found = false
  for _, id in ipairs(vis) do found = found or id == cur end
  local last = msg or (found and about_link()) or (doc and doc.note) or ""
  scr:row(rows, (cut(safe(last), cols - 1)))
  scr:cursor()
  scr:flush()
  dirty = false
end

-- A question on the bottom row: the answer, or nil if it was left (Ctrl-G, Esc).
local function ask(label, initial)
  local ch = {}
  for _, c in utf8.codes(initial or "", true) do ch[#ch + 1] = utf8.char(c) end
  local pos, off = #ch, 0
  label = safe(label)
  while true do
    local room = cols - width(label) - 1
    if pos < off then off = pos end
    -- a line end in a text area's value shows as a blank, and stays what it is
    local function shown(a, b) return safe(table.concat(ch, "", a, b)) end
    local function span(a, b) return width(shown(a, b)) end
    while off < pos and span(off + 1, pos) > room - 1 do off = off + 1 end
    scr:row(rows, label .. (cut(shown(off + 1), room)))
    scr:cursor(rows, width(label) + span(off + 1, pos) + 1)
    local k = scr:key()
    if k == "enter" then return table.concat(ch) end
    if k == nil or k == "esc" or k == "C-g" then return nil end
    if k == "resize" then
      rows, cols = scr:size()           -- the page is laid out again once the question is over
    elseif k == "left" or k == "C-b" then pos = math.max(0, pos - 1)
    elseif k == "right" or k == "C-f" then pos = math.min(#ch, pos + 1)
    elseif k == "home" or k == "C-a" then pos = 0
    elseif k == "end" or k == "C-e" then pos = #ch
    elseif k == "backspace" or k == "C-h" then
      if pos > 0 then table.remove(ch, pos) pos = pos - 1 end
    elseif k == "delete" or k == "C-d" then
      if pos < #ch then table.remove(ch, pos + 1) end
    elseif k == "C-u" then ch, pos = {}, 0
    elseif k == "C-k" then
      for i = #ch, pos + 1, -1 do ch[i] = nil end
    elseif utf8.len(k) == 1 and byte(k) >= 32 then
      table.insert(ch, pos + 1, k)
      pos = pos + 1
    end
  end
end

local function say(s)
  msg, dirty = s, true
end

-- The bottom row at once, before something slow.
local function busy(s)
  scr:row(rows, (cut(safe(s), cols - 1)))
  scr:cursor()
  scr:flush()
end

-- Pages further back than KEEP lose their files; they are fetched again if returned to.
local function forget_old()
  for i = 1, hi - KEEP do
    local e = hist[i]
    if e.doc then e.doc:remove() e.doc = nil end
  end
end

-- Show `d` as a new page after the current one.
local function push(d, u, post)
  if hist[hi] then hist[hi].top, hist[hi].cur = top, cur end
  for i = #hist, hi + 1, -1 do
    if hist[i].doc then hist[i].doc:remove() end
    hist[i] = nil
  end
  hi = hi + 1
  hist[hi] = {url = u, post = post, doc = d}
  doc, top, cur = d, 1, 0
  forget_old()
  dirty = true
end

local function jump_to_fragment(name)
  local line = doc:anchor_line(name)
  if line then
    top = line
    clamp_top()
    dirty = true
  else
    say("no place named #" .. name .. " on this page" .. (doc.done and "" or " yet"))
  end
end

-- Go to an address: a place on this page, or another page. `from_link`: a link on the page asks.
local function go(u, post, from_link)
  local base, frag = url.split_fragment(u)
  if doc and not post and frag and base == doc.url then return jump_to_fragment(frag) end
  if from_link and base:find("^file:") and not doc.is_local then
    return say("a page from the net can't open a file on the card")
  end
  if from_link and not base:find("^https?:") and not base:find("^file:") then
    return say("can't open " .. (base:match("^(%a[%w+.-]*):") or "such") .. ": addresses")
  end
  busy("Reading " .. base .. " ...")
  local d, why = load(u, wrap_width(), post)
  if not d then return say(tostring(why)) end
  -- a form's answer that a redirect led to is a page of its own: returning to it sends nothing
  if post and not d.posted then u, post = d.url, nil end
  push(d, u, post)
  d.fresh = not frag                    -- shown from its main part, once that is known
end

-- The page at hist[hi] again: as it was kept if that fits the screen, laid out again from its
-- source on the card if the screen's width changed, else fetched anew (`fresh`: always).
-- False if it can't be had: what is shown stays, and the bottom row says why ("declined" as a
-- second result if the person didn't want a form sent again).
local function restore(fresh)
  local e = hist[hi]
  dirty = true
  if e.doc and e.doc.width == wrap_width() and not fresh then
    doc, top, cur = e.doc, e.top or 1, e.cur or 0
    return true
  end
  local d, why
  if e.doc and not fresh then
    d, why = relayout(e.doc, wrap_width())
    e.doc = nil
    if not d then                       -- the card failed in the middle: nothing left to show
      doc, top, cur = nil, 1, 0
      say(tostring(why))
      return false
    end
  else
    if e.post then                      -- a form's answer: fetching it sends the form again
      busy("This page answered a form. y sends the form again, any other key leaves it")
      local k
      repeat
        k = scr:key()
        if k == "resize" then rows, cols = scr:size() end
      until k ~= "resize"
      if k ~= "y" then
        say("the form wasn't sent again")
        return false, "declined"
      end
    end
    busy("Reading " .. e.url .. " ...")
    d, why = load(e.url, wrap_width(), e.post)
    if not d then
      say(tostring(why))
      return false
    end
    if e.doc then e.doc:remove() end    -- only now: a reload that fails keeps the page
  end
  e.doc, doc, top, cur = d, d, 1, 0
  d.want_top = e.top
  return true
end

local function back()
  if hi <= 1 then return say("this is the first page") end
  hist[hi].top, hist[hi].cur = top, cur
  local was = hi
  while hi > 1 do
    hi = hi - 1
    local ok, why = restore()
    if ok or not doc then return end
    if why ~= "declined" then break end -- a form's answer not wanted again: the page before it
  end
  hi = was
end

-- The page again from the net (or the card), in place.
local function reload()
  local e = hist[hi]
  if not e then return end
  e.top = top
  restore(true)
end

local function scroll(d)
  local was = top
  top = top + d
  clamp_top()
  dirty = dirty or top ~= was
end

local function index_of(id)
  for i, v in ipairs(vis) do
    if v == id then return i end
  end
end

local function step_link(d)
  local i = index_of(cur)
  local nxt
  if i then nxt = vis[i + d] elseif d > 0 then nxt = vis[1] else nxt = vis[#vis] end
  if nxt then
    cur, dirty = nxt, true
  else
    scroll(d)
  end
end

local function next_link()
  if not doc then return end
  -- the one after the chosen link if that is on the screen, else the first from the top row on
  local id, line = doc:next_link(top, index_of(cur) and cur or 0)
  if not id then return say("no more links" .. (doc.done and "" or " so far")) end
  cur, dirty = id, true
  if line > top + body() - 1 then
    top = line - body() // 3
    clamp_top()
  end
end

local function to_heading(d)
  local heads, target = doc and doc.heads or {}, nil
  if d > 0 then
    for _, l in ipairs(heads) do
      if l > top then target = l break end
    end
  else
    for i = #heads, 1, -1 do
      if heads[i] < top then target = heads[i] break end
    end
  end
  if not target then return say(d > 0 and "no heading further down" or "no heading further up") end
  local was = top
  top = target
  clamp_top()
  if top == was then say("no heading further down") end
  dirty = true
end

local function search(again)
  if not doc then return end
  if not again then
    local s = ask("Find: ", "")
    dirty = true
    if not s or s == "" then return end
    last_find = s
  elseif not last_find then
    return say("nothing to find yet: / asks")
  end
  busy("Looking for " .. last_find .. " ...")
  local line = doc:search(last_find, top + 1)
  if not line and top > 1 then line = doc:search(last_find, 1) end
  if not line then return say("'" .. last_find .. "' isn't on this page" .. (doc.done and "" or " so far")) end
  top = line
  clamp_top()
  dirty = true
end

local function submit(c)
  local method, to, data = doc:submit(c)
  if not method then return say("this button belongs to no form") end
  if method == "post" and #data > 16384 then return say("the form is too long to send") end
  go(to, method == "post" and data or nil, true)
end

-- The page laid out again with other menus open (page.open's unfold). The view goes to menu
-- m's line when the layout has come to it, or to the top.
local function refold(unfold, m)
  local e = hist[hi]
  if not e or e.doc ~= doc then return end
  local line = m and doc:menu_at(m)
  local row = line and math.max(0, math.min(line - top, body() - 1)) or 0
  doc.unfold = unfold
  local d, why = relayout(doc, wrap_width())
  e.doc = nil
  dirty = true
  if not d then                         -- the card failed in the middle: nothing left to show
    doc, top, cur = nil, 1, 0
    return say(tostring(why))
  end
  e.doc, doc, top, cur = d, d, 1, 0
  d.want_menu, d.want_row = m, row
end

-- Enter on the chosen link or control.
local function activate()
  if not doc or not index_of(cur) then return say("no link chosen: Down or Tab chooses one") end
  local c = doc.ctl[cur]
  local m = not c and doc:menu(cur)
  if m then
    local u = doc.unfold
    if u == true then
      u = doc:menus_but(m)
    else
      u = u or {}
      u[m] = not u[m] or nil
    end
    return refold(u, m)
  end
  if not c then return go(doc:target(cur), nil, true) end
  dirty = true
  local kind = c.kind
  if kind == "checkbox" then
    c.on = not c.on
  elseif kind == "radio" then
    for _, k in ipairs(doc.controls) do
      if k.kind == "radio" and k.form == c.form and k.name == c.name then k.on = false end
    end
    c.on = true
  elseif kind == "select" then
    c.at = c.at % #c.labels + 1
  elseif kind == "text" then
    local v = ask((c.name and cut(c.name, 30) or "text") .. ": ", c.value)
    if not v then return end
    c.value = v
    local texts = 0
    for _, k in ipairs(doc.controls) do
      if k.form == c.form and k.kind == "text" then texts = texts + 1 end
    end
    if texts == 1 then return submit(c) end
  elseif kind == "submit" then
    return submit(c)
  end
end

local KEYS = {
  down = function() step_link(1) end, up = function() step_link(-1) end,
  j = function() scroll(1) end, k = function() scroll(-1) end,
  [" "] = function() scroll(body() - 1) end, pgdn = function() scroll(body() - 1) end,
  b = function() scroll(1 - body()) end, pgup = function() scroll(1 - body()) end,
  home = function() scroll(-top) end,
  ["end"] = function() scroll(doc and doc.lines:count() or 0) end,
  tab = next_link, enter = activate, right = activate, left = back, backspace = back,
  g = function()
    local s = ask("Go to: ", "")
    dirty = true
    local u = s and address(s)
    if u then go(u) end
  end,
  G = function()
    local s = ask("Go to: ", doc and doc.url or "")
    dirty = true
    local u = s and address(s)
    if u then go(u) end
  end,
  ["/"] = function() search(false) end, n = function() search(true) end,
  ["]"] = function() to_heading(1) end, ["["] = function() to_heading(-1) end,
  r = reload,
  m = function()
    if doc then refold(doc.unfold ~= true or nil) end
  end,
  ["="] = function() say(doc and doc.url or "no page") end,
  ["?"] = function() go("about:help") end,
}

local function run()
  rows, cols = scr:size()
  go(first and address(first) or "about:help")
  while true do
    if doc and not doc.done then
      -- the page is still coming: a piece of it between keys
      local before = doc.lines:count()
      doc:step()
      if doc.frag_line and doc.lines:count() >= doc.frag_line then
        top, doc.frag_line = doc.frag_line, nil
        dirty = true
      end
      if doc.want_menu then
        local line, link = doc:menu_at(doc.want_menu)
        if line then
          top, cur, doc.want_menu = math.max(1, line - doc.want_row), link, nil
          dirty = true
        end
      end
      if doc.fresh then
        local line = doc:main_line()
        if line then
          doc.fresh = nil
          if line > 3 then
            top, dirty = line, true
            say("shown from the page's main part: Home goes to its top")
          end
        end
      end
      put_form_state(doc)
      if doc.done then
        doc.want_menu, doc.fresh = nil, nil
        if doc.want_top then top, doc.want_top = doc.want_top, nil end
        clamp_top()
        if doc.cut then say("the page is cut short: " .. doc.cut)
        elseif doc.odd_charset then say("the page's charset (" .. doc.odd_charset .. ") isn't one web reads") end
        dirty = true
      elseif before < top + body() - 1 then
        dirty = true
      end
    end
    if dirty then draw() end
    local k
    if doc and not doc.done then
      k = scr:key(0)
      if not k then
        if doc.lines:count() // 200 ~= (doc.shown or 0) then   -- the count in the title, now and then
          doc.shown, dirty = doc.lines:count() // 200, true
        end
        goto continue
      end
    else
      k = scr:key()
    end
    if k == "q" then break end
    if doc then doc.fresh = nil end     -- the person is moving about: the view is theirs
    if msg then msg, dirty = nil, true end
    if k == "resize" then
      rows, cols = scr:size()
      dirty = true
    elseif KEYS[k] then
      KEYS[k]()
    end
    -- the terminal's width changed, now or while a question was on the bottom row
    if doc and doc.width ~= wrap_width() and hist[hi] and hist[hi].doc == doc then
      hist[hi].top = doc.want_top or top
      restore()
    elseif k == "resize" then
      clamp_top()
    end
    ::continue::
  end
end

local why
scr, why = sos.screen.open()
if not scr then
  print("web: " .. tostring(why))
  return
end
local ok, err = pcall(run)
scr:close()
empty_cache()
if host then host.remove() end
if not ok then error(err, 0) end
