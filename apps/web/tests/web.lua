-- web's tests under plain Lua 5.5, from apps/:
--   lua web/tests/web.lua
-- A stand-in for SOS: files in a table, and sos.http answering from a table of pages.
package.path = "web/?.lua;" .. package.path
local passed, failed = 0, 0
local function ok(cond, what)
  if cond then passed = passed + 1 else failed = failed + 1 print("FAIL  " .. what) end
end
local function eq(got, want, what)
  ok(got == want, what .. ": got " .. tostring(got) .. ", want " .. tostring(want))
end

-- --- the stand-in --------------------------------------------------------------------------------

local files, site, asked = {}, {}, {}
sos = {http = {}}
local fs = {}                           -- files/fs.lua, which files/tests/fileio.lua tests
package.loaded.fs = fs
function fs.read(path, off, n)
  local s = files[path]
  if not s then return nil, "no such file" end
  if not off then return s end
  return s:sub(off + 1, off + n)
end
function fs.write(path, s) files[path] = s return true end
function fs.append(path, s) files[path] = (files[path] or "") .. s return true end
function fs.size(path) return files[path] and #files[path] end
local remove = os.remove
function os.remove(path)
  if not files[path] then return remove(path) end
  files[path] = nil
  return true
end
local function answer(u, opts, body)
  asked[#asked + 1] = {url = u, body = body, opts = opts}
  local r = site[u]
  if not r then return nil, "no route to " .. u end
  if type(r) == "string" then r = {status = 200, body = r} end
  return {status = r.status, reason = r.reason or "", headers = r.headers or {}, body = r.body or "",
          decoded = r.decoded}
end
function sos.http.download(u, path, opts)
  local r, why = answer(u, opts)
  if not r then return nil, why end
  if r.status == 200 then files[path], r.size, r.body = r.body, #r.body, nil end
  return r
end
function sos.http.post(u, body, opts) return answer(u, opts, body) end

local url = require("url")
local html = require("html")
local text = require("text")
local store = require("store")
local render = require("render")
local page = require("page")

-- --- addresses -----------------------------------------------------------------------------------

local B = "http://a/b/c/d;p?q"                  -- RFC 3986 5.4
for ref, want in pairs{
  ["g:h"] = "g:h", g = "http://a/b/c/g", ["./g"] = "http://a/b/c/g", ["g/"] = "http://a/b/c/g/",
  ["/g"] = "http://a/g", ["//g"] = "http://g/", ["?y"] = "http://a/b/c/d;p?y",
  ["g?y"] = "http://a/b/c/g?y", ["#s"] = "http://a/b/c/d;p?q#s", ["g#s"] = "http://a/b/c/g#s",
  [";x"] = "http://a/b/c/;x", [""] = "http://a/b/c/d;p?q", ["."] = "http://a/b/c/",
  [".."] = "http://a/b/", ["../g"] = "http://a/b/g", ["../.."] = "http://a/",
  ["../../../g"] = "http://a/g", ["/../g"] = "http://a/g", ["g."] = "http://a/b/c/g.",
  ["./../g"] = "http://a/b/g", ["g/../h"] = "http://a/b/c/h", ["g;x=1/./y"] = "http://a/b/c/g;x=1/y",
  ["g?y/./x"] = "http://a/b/c/g?y/./x",
} do
  eq(url.resolve(B, ref), want, "resolve '" .. ref .. "'")
end
eq(url.resolve("https://x.org", " a b/\195\169\n"), "https://x.org/a%20b/%C3%A9", "a reference is cleaned")
eq(url.resolve("https://x.org/w/", "https://e.org/web/1/https://e.com/a.b"),
   "https://e.org/web/1/https://e.com/a.b", "empty segments stay")
eq(url.resolve("file:notes/a.html", "b.html"), "file:notes/b.html", "a file beside a file")
eq(url.query{{"q", "a b&c"}, {"\195\169", "1\n2"}}, "q=a+b%26c&%C3%A9=1%0D%0A2", "form data")
eq(url.hostname("https://u@Ex.org:8443/x"), "ex.org", "the host name")
local a, f = url.split_fragment("https://x.org/p#a%20b")
ok(a == "https://x.org/p" and f == "a b", "the fragment, decoded")

-- --- the tokenizer -------------------------------------------------------------------------------

local function tokens(pieces)
  local out = {}
  local h = {wants = {a = true, input = true}}
  function h.text(s) out[#out + 1] = "T(" .. s .. ")" end
  function h.open(n, at, sc)
    local t = {}
    if at then for k, v in pairs(at) do t[#t + 1] = k .. "=" .. v end table.sort(t) end
    out[#out + 1] = "<" .. n .. (at and "{" .. table.concat(t, ",") .. "}" or "") .. (sc and "/" or "") .. ">"
  end
  function h.close(n) out[#out + 1] = "</" .. n .. ">" end
  local p = html.parser(h)
  for _, s in ipairs(pieces) do p:feed(s) end
  p:finish()
  return (table.concat(out):gsub("%)T%(", ""))
end
local doc = [[<!DOCTYPE html><html><head><title>A &amp; B</title><script>if (a<b) { x="</p>" }</script><style>p>a{}</style></head><body><!-- c > --><p class=x>Hi &lt;there&gt; &copy=2 &#65x &#x41; &apos;<a href="/x?a=1&amp;b=2" title=">">link</A><br/><input disabled value=it's><div hidden>h</div><textarea><b>raw</b></textarea>1 < 2 </p>]]
local whole = tokens{doc}
eq(whole, "<html><head><title>T(A & B)</title><script></script><style></style></head><body><p>" ..
   "T(Hi <there> &copy=2 Ax A ')<a{href=/x?a=1&b=2,title=>}>T(link)</a><br/><input{disabled=,value=it's}>" ..
   "<div{hidden=}>T(h)</div><textarea>T(<b>raw</b>)</textarea>T(1 < 2 )</p>", "tokens")
local same = true
for cut = 1, #doc do
  same = same and tokens{doc:sub(1, cut), doc:sub(cut + 1)} == whole
end
ok(same, "the same tokens wherever the page is cut in two")
local bytes = {}
for i = 1, #doc do bytes[i] = doc:sub(i, i) end
eq(tokens(bytes), whole, "the same tokens a byte at a time")
eq(tokens{"<a href='x"}, "", "a tag cut by the end is dropped")
eq(tokens{"a<"}, "T(a<)", "a lone < is text")
eq(tokens{"x &am"}, "T(x &am)", "an entity cut by the end stays as written")
eq(tokens{"<title>x"}, "<title>T(x)</title>", "a title never closed")
eq(tokens{"<a b=\"" .. ("x"):rep(20000) .. " <p>later</p>"}, "T(later)</p>", "a tag too long is dropped")
eq(html.decode("&#128;&#0;&#x110000;&#13;&#7;&nbsp;&bogus;&AMP;"), "\u{20ac}\u{fffd}\u{fffd}\r\u{a0}&bogus;&AMP;", "entities")
local t0 = os.clock()
tokens{("<"):rep(200000)} tokens{("<a "):rep(60000)} tokens{("&"):rep(200000)} tokens{"<!--" .. ("-"):rep(200000)}
tokens{("<a b='"):rep(40000)} tokens{"<script>" .. ("</scrip"):rep(30000)}
ok(os.clock() - t0 < 1, "hostile markup takes no time")

-- --- text ----------------------------------------------------------------------------------------

eq(text.width("h\195\169llo \230\151\165\230\156\172"), 10, "columns")
local c, w = text.cut("\230\151\165\230\156\172\232\170\158", 5)
ok(c == "\230\151\165\230\156\172" and w == 4, "a cut doesn't split a wide character")
eq(text.fit("ab", 4, "_"), "ab__", "fit")
local raw = "caf\xc3\xa9 \xe9t\xe9 \xe2\x82\xac \x93q\x94 \xf0\x9f\x98\x80"
local r, out = text.reader("utf-8"), {}
for i = 1, #raw do out[#out + 1] = r(raw:sub(i, i)) end
out[#out + 1] = r()
eq(table.concat(out), "caf\u{e9} \u{e9}t\u{e9} \u{20ac} \u{201c}q\u{201d} \u{1f600}", "bytes that aren't UTF-8 are Windows-1252, a byte at a time")
ok(utf8.len(text.reader("utf-8")("\xff\xfe\xc3(\xa0\xed\xa0\x80\xf4\x90\x80\x80")), "the reader's text is always valid UTF-8")
eq(text.reader("latin")("caf\xe9 \x80"), "caf\u{e9} \u{20ac}", "latin")
ok(text.charset("ISO-8859-1") == "latin" and text.charset("UTF-8") == "utf-8" and
   text.charset("iso-8859-15") == "latin" and text.charset("iso-8859-5") == nil and
   text.charset("shift_jis") == nil, "charset names")
eq(text.plain("a\u{ad}b\u{a0}c\u{200b}d\u{202e}e\u{9b}f\u{feff}g\u{3000}h"), "ab cdefg h", "nothing for the terminal to act on")

-- --- the store -----------------------------------------------------------------------------------

local l = store.new("/t/lines")
for i = 1, 1000 do
  l.tag = i // 10
  l:add("line " .. i .. (" x"):rep(i % 40))
  if i % 97 == 0 then eq(l:get(i - 50), "line " .. (i - 50) .. (" x"):rep((i - 50) % 40), "a line while writing") end
end
eq(l:get(1000), "line 1000", "the last line before the end")
l:finish()
ok(l:count() == 1000 and l:get(1) == "line 1 x" and l:get(513):find("^line 513 ") and l:get(1001) == nil, "lines read back")
local total = 0
for i = 1, 1000 do total = total + #l:get(i) + 1 end
eq(#files["/t/lines"], total, "everything is on the card")
ok(l:line_before_tag(50) <= 500 and l:line_before_tag(50) > 500 - 2 * store.PER, "where a tag starts")
eq(l:line_before_tag(0), 1, "before the first tag")

-- --- layout --------------------------------------------------------------------------------------

local function lay(src, width, plain, unfold)
  local lines, links, anchors = {}, {}, {}
  local sink = {line = function(s) lines[#lines + 1] = s end,
                link = function(s) links[#links + 1] = s return #links end,
                anchor = function(n, at) anchors[#anchors + 1] = n .. "@" .. at end}
  local rr = render.new{width = width or 40, sink = sink, plain = plain, unfold = unfold}
  if plain then rr.text(src) else
    local p = html.parser(rr)
    p:feed(src) p:finish()
  end
  rr:finish()
  local shown = table.concat(lines, "\n"):gsub("\1(.)(%d*)\2", function(at, n) return "{" .. at .. n .. "}" end)
  return shown, links, anchors, rr
end
local shown, links, anchors, rr = lay([[<html><head><title> Test  page </title><style>x{}</style></head>
<body><h1 id=top>Heading one</h1>
<p>This is a <b>bold</b> paragraph with <a href="/a b">a link</a>, and more text that must wrap at the edge of the screen (<a href=x>link</a>).</p>
<ul><li>one<li><p>two</p> <ol><li>inner a</li><li>inner b that is long enough to wrap around the edge</li></ol></li><li><a href="#top"><img src="/i/logo.png"></a><li><a href=y></a>end</ul>
<pre>
code  line
a very long line that goes past the edge of the screen
</pre>
<blockquote>Quoted</blockquote><div hidden>secret<div>x</div></div><span style="display: none">no</span>
<table><tr><th>Name</th><td><div>Age</div></td></tr><tr><td>Bo</td><td>3</td></tr></table>
Averyveryveryveryveryveryveryveryveryverylongword here.<hr>end<br><br><br>x<svg><title>no</title></svg>]])
eq(shown, [[{A}Heading one{@}

This is a{A} bold{@} paragraph with {@1}a link{@},
and more text that must wrap at the edge
of the screen ({@2}link{@}).

* one
* two
   1. inner a
   2. inner b that is long enough to
      wrap around the edge
* {@3}[image]{@}
* end

code  line
a very long line that goes past the edge
 of the screen

  Quoted

{A}Name{@} Age
Bo 3

Averyveryveryveryveryveryveryveryveryver
ylongword here.
----------------------------------------
end

x]], "a page laid out")
ok(table.concat(links, " ") == "U/a b Ux U#top Uy" and anchors[1] == "top@1" and rr.title == "Test page" and
   rr.heads[1] == 1, "its links, anchors, title and headings")
eq((lay("aaaa bbbb cccc <a href=x>dd ee</a>, f", 20)), "aaaa bbbb cccc {@1}dd\n{@1}ee{@}, f", "what sticks to a word wraps with it")
eq((lay("\230\151\165\230\156\172\232\170\158\227\129\174\227\131\134\227\130\173\227\130\185\227\131\136", 20)),
   "\230\151\165\230\156\172\232\170\158\227\129\174\227\131\134\227\130\173\227\130\185\227\131\136", "wide text fits by columns")
eq((lay("line one\r\n\tline two\n\n\nfour", 30, true)), "line one\n        line two\n\n\nfour", "plain text")
eq((lay("<meta http-equiv=refresh content='0; URL=/next'>x")), "This page goes on at {@1}/next{@}\nx", "a refresh is a link")
eq((lay("<ul>" .. ("<ul>"):rep(50) .. "<li>deep" .. ("</ul>"):rep(51) .. "after")), (" "):rep(18) .. "* deep\n\nafter", "lists nest only so deep")
shown, links, anchors, rr = lay([[<form action="/s" method=POST><input name=q size=10 value="a b"> <input type=submit name=go value="Go">
<input type=checkbox name=c checked> <input type=radio name=r value=1><input type=radio name=r value=2 checked>
<select name=s><option>One<option selected value=2>Two</select><input type=hidden name=h value=1><input name=off disabled>
<textarea name=t>some
text</textarea><button name=b value=v>Send <b>it</b></button></form><input name=outside>]], 60)
eq(shown, "[{@1}__________{@}] {@2}[ Go ]{@} [{@3} {@}] ({@4} {@})({@5} {@}) [{@6}___{@}]\n[{@7}" .. ("_"):rep(30) .. "{@}]{@}{@8}[ Send it ]{@}", "a form laid out")
local kinds = {}
for i, k in ipairs(rr.controls) do kinds[i] = k.kind end
eq(table.concat(kinds, " "), "text submit checkbox radio radio select hidden text submit", "its controls")
ok(rr.controls[6].at == 2 and rr.controls[6].values[2] == "2" and rr.controls[8].value == "some\ntext" and
   rr.forms[1].method == "post", "a select's choice, a textarea's text, the method")
t0 = os.clock()
lay(("<b>"):rep(50000) .. "x") lay(("<a href=x>"):rep(30000)) lay(("<td>"):rep(50000) .. "x")
lay(("<select>"):rep(20000) .. ("<option>x"):rep(20000)) lay(("x "):rep(100000), 30) lay(("\u{65e5}"):rep(60000), 30)
ok(os.clock() - t0 < 2, "hostile pages take no time")

-- --- pages ---------------------------------------------------------------------------------------

site["https://a.example/"] = {status = 302, headers = {location = "/home"}}
site["https://a.example/home"] = {status = 301, headers = {location = "http://b.example/p?x=1#frag"}}
site["https://b.example/p?x=1"] = {status = 200, headers = {["content-type"] = "text/html; charset=ISO-8859-1"},
  body = "<title>Caf\xe9</title><base href='/dir/'><h1 id=one>One</h1><p><a href='two.html'>two</a> " ..
         ("<p>filler</p>"):rep(300) .. "<h2 id=deep>Deep</h2><p>the Needle <a href='#one'>up</a>" ..
         "<form action=go><input name=q value='x y'><input type=submit name=s value=S><input type=submit name=other></form>"}
local res, why = page.fetch("http://a.example/#top", "/c/1.htm")
ok(res and res.url == "https://b.example/p?x=1" and res.status == 200, "redirects are followed, http as https: " .. tostring(why))
eq(asked[1].url, "https://a.example/", "the fragment isn't sent")
ok(asked[1].opts.headers["User-Agent"]:find("^sos%-web/"), "it says who asks")
eq(page.kind(res), "html", "the kind")
local d = assert(page.open{url = res.url, src = "/c/1.htm", kind = "html", ctype = res.ctype, width = 60,
                           files = "/c/1", fragment = "deep"})
local steps = 0
while d:step() do steps = steps + 1 end
ok(d.done and not d.cut and steps >= 1, "laid out in steps")
eq(d:title(), "Caf\u{e9}", "the header's charset")
eq(d:target(1), "https://b.example/dir/two.html", "a link against the page's <base>")
ok(d:link_line(1) == 3 and d:link_line(2) == d.lines:count() - 1, "where links are")
eq(d:anchor_line("deep"), d.frag_line, "the fragment asked for was seen on the way")
ok(d:anchor_line("deep") == d.heads[2] and d:anchor_line("nope") == nil, "fragments")
eq(d:search("needle", 1), d.lines:count() - 1, "find, in either case")
eq(d:search("needle", d.lines:count()), nil, "find, from further down")
local method, to, data = d:submit(d.controls[2])
ok(method == "get" and to == "https://b.example/dir/go?q=x+y&s=S", "a form's address: " .. tostring(to))
d.forms[1].method = "post"
method, to, data = d:submit(d.controls[3])
ok(method == "post" and to == "https://b.example/dir/go" and data == "q=x+y&other=", "a form's data: " .. tostring(data))
d:remove()
ok(next(files, next(files)) == nil and files["/t/lines"], "a page removes its files")

site["https://b.example/form"] = {status = 303, headers = {location = "/done"}}
site["https://b.example/done"] = {status = 404, reason = "Not Found", headers = {["content-type"] = "text/plain"}, body = "gone"}
res = page.fetch("https://b.example/form", "/c/2.htm", "q=1")
ok(res and res.status == 404 and files["/c/2.htm"] == "gone" and asked[#asked].body == nil and
   asked[#asked - 1].body == "q=1", "a POST, then a GET where it sends us; an error's body is the page")
eq(page.kind(res), "plain", "plain text")
site["https://b.example/loop"] = {status = 302, headers = {location = "/loop"}}
res, why = page.fetch("https://b.example/loop", "/c/3.htm")
ok(not res and why == "too many redirects", "a redirect loop ends")
site["https://b.example/away"] = {status = 302, headers = {location = "ftp://x/y"}}
res, why = page.fetch("https://b.example/away", "/c/3.htm")
ok(not res and why == "can't open ftp: addresses", "a redirect to another scheme is refused")
ok(not page.kind{ctype = "application/pdf"} and not page.kind{ctype = "text/html", encoding = "gzip"}, "what can't be shown")
ok(not page.fetchable("https://b\u{e9}.example/") and not page.fetchable("https:///x"), "host names it can't ask for")
-- compressed pages: asked for, and one the firmware decoded is a page like any other
site["https://b.example/z"] = {status = 200, body = "<p>decoded", decoded = true,
                               headers = {["content-type"] = "text/html", ["content-encoding"] = "gzip"}}
res = page.fetch("https://b.example/z", "/c/4.htm")
ok(res and asked[#asked].opts.gzip == true and res.encoding == nil and page.kind(res) == "html" and
   files["/c/4.htm"] == "<p>decoded", "a page SOS decoded")
site["https://b.example/z"].decoded = nil
res = page.fetch("https://b.example/z", "/c/4.htm")
ok(res and res.encoding == "gzip" and not page.kind(res), "one it didn't decode can't be shown")
res = page.fetch("https://b.example/form", "/c/2.htm", "q=1")
ok(res and asked[#asked - 1].opts.gzip == true, "a form's answer may come compressed too")

files["/c/big.htm"] = "<p>" .. ("word "):rep(20000) .. "<a href=x>end</a>"
d = assert(page.open{url = "https://b.example/big", src = "/c/big.htm", kind = "html", width = 80, files = "/c/4"})
local broke = false
local append = fs.append
fs.append = function(path, s)
  if path == "/c/4.txt" and #files[path] > 20000 then broke = true return nil, "the card is full" end
  return append(path, s)
end
while d:step() do end
fs.append = append
ok(broke and d.done and d.cut == "writing the page: the card is full" and d.lines:get(1), "a full card cuts the page short")


-- --- what a review found --------------------------------------------------------------------------

-- a button whose form ended before it did, a form's parts never closed, odd sizes
shown, links, anchors, rr = lay("<form><button></form>Go</button><p>rest")
ok(shown:find("rest", 1, true) and #rr.controls == 1 and rr.controls[1].form == 1, "a button ends with its form: " .. shown)
shown, links, anchors, rr = lay("<button>Out</button><form></form><input type=submit><p>rest")
ok(shown:find("rest", 1, true) and #rr.controls == 0, "no control without a form")
shown = lay("<form><button>Go</form><p>rest")
ok(shown:find("Go", 1, true) and shown:find("rest", 1, true), "an unclosed button doesn't eat the page: " .. shown)
shown, links, anchors, rr = lay("before<form><select><option>a<option>b</form><p>after all")
ok(shown:find("after all", 1, true) and #rr.controls == 1 and #rr.controls[1].labels == 2, "nor an unclosed select: " .. shown)
shown = lay("<form><input size=3.5><input size=1e999><input size=-4><input size=x></form><p>rest")
ok(shown:find("rest", 1, true), "sizes that are no whole numbers: " .. shown)
eq((lay("a<!-->b<!--->c<!-- x -->d<p>e")), "abcd\n\ne", "empty comments end where they start")
eq((lay("<h2 ID=x>h</h2><div HIDDEN>no</div><span Style='DISPLAY:none'>no</span>yes")), "{A}h{@}\n\nyes", "attribute names in capitals")
shown, links, anchors, rr = lay("<form><input name=a value=' two  spaces\u{a0}'><textarea name=t>\nline 1\n  line 2 </textarea></form>")
ok(rr.controls[1].value == " two  spaces\u{a0}" and rr.controls[2].value == "line 1\n  line 2 ", "a field's value is sent as written")
shown, links, anchors, rr = lay("<form><select><option label='a\u{202e}b\27[31m \n c'>x</select></form>")
eq(rr.controls[1].labels[1], "ab [31m c", "an option's label is cleaned as text is")

-- addresses
eq(url.resolve("file:../docs/a.html", "b.html"), "file:../docs/b.html", "a file above the start, a link beside it")
eq(url.resolve("file:../docs/a.html", "../../x.html"), "file:../../x.html", "and above it")
eq(url.resolve("file:a/b.html", "../../../c"), "file:../../c", "above a relative path's start")
t0 = os.clock()
url.resolve("https://a.example/", "a" .. (" "):rep(100000) .. "b")
url.clean((" "):rep(100000) .. "a" .. ("\t "):rep(50000))
ok(os.clock() - t0 < 1, "an address full of blanks takes no time")

-- memory a page can ask for
local function kb() collectgarbage() collectgarbage() return collectgarbage("count") end
local m0 = kb()
do
  local names = {}
  for i = 1, 30000 do names[i] = "&q" .. i .. ";" end
  local out = lay(table.concat(names) .. "&amp;&eacute;")
  ok(out:find("&q30000;&\u{e9}", 1, true), "names that are no entities stay as written")
end
ok(kb() - m0 < 100, "and are not kept: " .. (kb() - m0) // 1 .. " KB")
local function longest(src, w)
  local most = 0
  local out, lk, an, r = lay(src, w)
  for line in (out .. "\n"):gmatch("([^\n]*)\n") do most = math.max(most, #line) end
  return most, r, lk
end
ok(longest("x" .. ("<b></b>"):rep(30000) .. "y") < 100, "marks without text between them don't add up")
ok(longest("x" .. ("<a href=1></a>"):rep(30000) .. "y") < 100, "nor links without text")
ok(longest("<p>a" .. ("\u{301}"):rep(100000) .. " b") < 6000, "a line is only so long, whatever its width")
ok(longest("<pre>a" .. ("\u{301}"):rep(100000) .. " b") < 6000, "in preformatted text too")
local most, r2, lk = longest("<a href='" .. ("a"):rep(5000) .. "'>long</a> <a href=ok>ok</a><iframe src='" .. ("b"):rep(5000) .. "'></iframe>")
eq(table.concat(lk, " "), "Uok", "an address too long is no link")
most, r2 = longest(("<form action=x>"):rep(500) .. "<input name=a>")
ok(#r2.forms <= 100, "only so many forms: " .. #r2.forms)
most, r2 = longest("<form>" .. ("<input type=hidden name=h value='" .. ("v"):rep(15000) .. "'>"):rep(150) .. "</form>")
local held = 0
for _, c in ipairs(r2.controls) do held = held + #(c.value or "") end
ok(held <= 65536 and #r2.controls >= 1, "only so much in a page's forms: " .. held)
do
  local out, _, _, r = lay("<form><select><option>" .. ("word "):rep(200000) .. "</select><button>" .. ("w "):rep(200000) ..
                           "</button><select><option>" .. ("o "):rep(8000) .. "</select></form>")
  local _, words = out:gsub("word", "")
  ok(#r.controls == 1 and #r.controls[1].labels[1] < 16384 and words > 190000 and not r.cap,
     "a label is only so long: one longer is the page's text")
end
r2 = nil

-- text for the terminal: nothing a page says is a control character there
files["/c/esc.htm"] = "<title>T\27[31m\u{9b}2J&#27;[5m</title><p>one \27[2J\27[H two &#27;[31m &#x9b;31m \u{9b}0m \7\8\0 three" ..
  "<pre>pre \27[31m\ttab\r\n\27]0;title\7 &#27;c</pre><a href='https://x.example/\27[31m\r\n\1'>l\27[7mink</a>" ..
  "<img alt='alt \27[7m'><form action='/x\27[1m'><input name='n\27[31m' value='v\27[31m\1\2'>" ..
  "<select><option>o\27[31m</select><input type=submit value='Go \27[31m'></form>"
d = assert(page.open{url = "https://b.example/esc", src = "/c/esc.htm", kind = "html", width = 60, files = "/c/5"})
while d:step() do end
local bad
for i = 1, d.lines:count() do
  local line = d.lines:get(i)
  if line:gsub("\1.%d*\2", ""):find("[%z\1-\31\127]") or line:find("\u{9b}", 1, true) then bad = line end
end
ok(d.lines:count() > 3 and not bad, "no control character in a page's lines: " .. tostring(bad))
ok(not d:title():find("[%c]") and not d:title():find("\u{9b}", 1, true), "nor in its title")
for i = 1, d.links:count() do
  if d:link(i):find("%c") or (d:target(i) or ""):find("[%c ]") then bad = d:link(i) end
end
ok(not bad, "nor in a link's address")
local as_text = d:text(d.lines:get(d.lines:count()), function(c, seg) return c.kind == "text" and "<" .. c.value:gsub("%c", "?") .. ">" or seg end)
ok(not as_text:find("[\1\2]") and as_text:find("<v?[31m??>", 1, true), "a line as text, its controls as they are: " .. as_text)
local id, line = d:next_link(1, 0)
local id2, line2 = d:next_link(1, id)
ok(id == 1 and id2 == 2 and line2 >= line and d:next_link(1, d.links:count()) == nil and d:next_link(line2 + 1, 0) == nil,
   "the next link from a line on")
d:remove()

-- only https is spoken, wherever a page or a redirect points
site["https://b.example/down"] = {status = 302, headers = {location = "http://c.example/plain"}}
site["https://c.example/plain"] = "<p>ok"
res = page.fetch("https://b.example/down", "/c/6.htm")
ok(res and res.url == "https://c.example/plain", "a redirect to http is asked for over https, and the page says where it came from")
for _, a in ipairs(asked) do
  if not a.url:find("^https://") then bad = a.url end
end
ok(not bad, "nothing was asked for without https: " .. tostring(bad))
files["/c/6.htm"] = nil

-- the files a page is kept in are the ones it was given, whatever it is called
site["https://b.example/../../etc/x?/../../y=/c/evil"] = {status = 200, body = "<title>../../t</title><a href='../../../z' download='/c/evil'>x</a>",
  headers = {["content-disposition"] = "attachment; filename=\"../../evil\"", ["content-type"] = "text/html"}}
local had = {}
for k in pairs(files) do had[k] = true end
res = page.fetch("https://b.example/../../etc/x?/../../y=/c/evil", "/c/7.htm")
d = assert(page.open{url = res.url, src = "/c/7.htm", kind = "html", width = 60, files = "/c/7"})
while d:step() do end
d:anchor_line("x")
for k in pairs(files) do
  if not had[k] and not k:find("^/c/7%.%l%l%l$") then bad = k end
end
ok(res and not bad and files["/c/7.htm"], "a page's files are named by the browser alone: " .. tostring(bad))
d:remove()
for k in pairs(files) do
  if not had[k] then bad = k end
end
ok(not bad, "and all go with it: " .. tostring(bad))

-- a form's data: sent where the form says, and known to have been
site["https://b.example/post"] = "<p>thanks"
res = page.fetch("https://b.example/post", "/c/8.htm", "q=1")
ok(res and res.posted == true, "a POST answered in place says so")
res = page.fetch("https://b.example/form", "/c/8.htm", "q=1")
ok(res and res.posted == false, "one answered by a redirect to another page doesn't")
files["/c/8.htm"] = nil

-- a line end cut in two by the pieces a page is read in
files["/c/crlf.txt"] = ("x"):rep(8191) .. "\r\nsecond\r\n\r\nfourth\r"
d = assert(page.open{url = "file:/c/crlf.txt", src = "/c/crlf.txt", kind = "plain", width = 60, files = "/c/9", keep_src = true})
while d:step() do end
local n = d.lines:count()
ok(d.lines:get(n - 2) == "second" and d.lines:get(n - 1) == "" and d.lines:get(n) == "fourth", "CR and LF in two pieces are one line end")
d:remove()

-- a second review
t0 = os.clock()
lay("<meta http-equiv=refresh content=\"" .. (" "):rep(15000) .. "x\"><meta http-equiv=refresh content='" ..
    ("1"):rep(5000) .. (" ; "):rep(3000) .. "'><meta http-equiv=refresh content=\"0;" .. (" u"):rep(7000) .. "\">")
ok(os.clock() - t0 < 1, "a refresh full of blanks takes no time: " .. os.clock() - t0)
eq((lay("<meta http-equiv=refresh content=\"3;'/a b\u{202e}c'\">x")), "This page goes on at {@1}/a%20bc{@}\nx", "a refresh without url=, cleaned")
shown, links, anchors, rr = lay("before<select><option>a<p>after all")
eq(shown, "before\n\nafter all", "a choice ends where another tag starts")
shown, links, anchors, rr = lay("<form><select><option>a<option>b<p>after<input name=x></select></form>")
ok(#rr.controls == 2 and #rr.controls[1].labels == 2 and shown:find("after", 1, true), "and is a control if it is in a form: " .. shown)
shown, links, anchors, rr = lay("<form>" .. ("<input placeholder='" .. ("p"):rep(15000) .. "'>"):rep(150) .. "</form>")
held = 0
for _, c in ipairs(rr.controls) do held = held + #(c.hint or "") end
ok(#rr.controls == 150 and held <= 150 * 40, "a hint is short: " .. held)
eq((lay("<pre>a\r</pre><pre>b</pre>")), "a\n\nb", "a CR at a pre's end stays there")

-- a third look
shown, links, anchors, rr = lay("<form><input placeholder='a" .. ("\u{301}"):rep(250) .. "'><input placeholder='" ..
  ("\u{4e2d}"):rep(200) .. "'></form><meta http-equiv=refresh content='0;" .. ("\u{4e2d}"):rep(800) .. "'><p>rest")
ok(#rr.controls == 2 and shown:find("rest", 1, true), "a hint or a refresh cut inside a character: " .. #shown)
ok(text.width("ab\xe4\xb8") >= 2 and select(2, text.cut("ab\xe4\xb8", 10)) >= 2 and select(2, text.cut("a\xf0\x9f", 1)) == 1,
   "a character cut short has a width")
shown, links, anchors, rr = lay("<form><select><option>a<script>x</script><option>b</select></form>")
ok(#rr.controls == 1 and #rr.controls[1].labels == 2, "a script inside a choice doesn't end it")

-- --- what a small screen is spared -----------------------------------------------------------------

-- the text of a layout without its marks
local function bare(src, width, unfold)
  local t, links, anchors, r = lay(src, width, nil, unfold)
  return (text.plain(t):gsub("{[^}]*}", "")), links, anchors, r
end
local function items(n, pre)
  local t = {}
  for i = 1, n do t[i] = "<li><a href=" .. i .. ">" .. (pre or "it") .. i .. "</a></li>" end
  return table.concat(t)
end

-- menus fold to a line, and open
local MENUS = "<nav aria-label='Site  map'><ul>" .. items(6) .. "</ul><p>more</nav>" ..
              "<div role=navigation><h2>Tools</h2><a href=a>one</a> <a href=b>two</a> <a href=c>three</a>" ..
              " <a href=d>four</a> <a href=e>five</a></div><p>text"
shown, links, anchors, rr = bare(MENUS)
eq(shown, "[+] Site map (6 links)\n[+] Tools (5 links)\n\ntext", "menus are a line each")
ok(links[1] == "F1" and links[2] == "F2" and #links == 2, "and the line is a link that opens one")
ok(rr.folds[2].line == 2 and rr.folds[2].link == 2, "whose place is known")
shown, links = bare(MENUS, 40, {[2] = true})
eq(shown, "[+] Site map (6 links)\n[-] Menu\n\nTools\n\none two three four five\n\ntext", "one menu laid out")
ok(links[1] == "F1" and links[2] == "F2" and links[3] == "Ua", "under the same number")
shown, links = bare(MENUS, 40, true)
eq(shown, "[-] Site map\nit1 · it2 · it3 · it4 · it5 · it6\n\nmore\n[-] Menu\n\nTools\n\none two three four five\n\ntext",
   "all menus laid out")
eq(bare("<nav><a href=a>Home</a> <a href=b>About</a></nav>x"), "Home About\nx", "a small menu is laid out as it is")
eq(bare("<nav><ul><li><a href=a>Home</a><li><a href=b>About</a></ul></nav>x"), "Home · About\nx", "its list as a row")
eq(bare("<nav><p>no links here</nav>x"), "no links here\nx", "a small menu without links is laid out too")
eq(bare("<nav><p>" .. ("words without a link "):rep(300) .. "</nav>x"), "[+] Menu\nx", "a large one is a line")
eq(bare("<nav><a href=a>a</a><a href=b>b</a><a href=c>c</a><a href=d>d</a><a href=e>e</a>"), "[+] Menu (5 links)",
   "a menu never closed")
eq(bare("<nav><nav><a href=1>1</a><a href=2>2</a><a href=3>3</a><a href=4>4</a><a href=5>5</a></nav>in</nav>out", 40, {[1] = true}),
   "[-] Menu\n[+] Menu (5 links)\nin\nout", "a menu in a menu has its own number")
shown, links = bare("<nav><nav><a href=1>1</a><a href=2>2</a><a href=3>3</a><a href=4>4</a><a href=5>5</a></nav>in</nav>out")
ok(shown == "[+] Menu (5 links)\nout" and links[1] == "F1", "folded with what holds it")
shown = bare("<div role=navigation aria-labelledby=Linux-powered_devices6320>" .. items(5) .. "</div>")
eq(shown, "[+] Linux-powered devices (5 links)", "a menu named by the id of its name")
shown = bare("<nav aria-label='" .. ("long name "):rep(30) .. "'>" .. items(5) .. "</nav>")
ok(#shown < 70, "a long name is cut: " .. shown)
do                                      -- more menus than fold: the rest are laid out, none is lost
  local t = {}
  for i = 1, 230 do t[i] = "<nav>" .. items(5, "m" .. i .. "-") .. "</nav>" end
  local all, l = bare(table.concat(t))
  local _, folded = all:gsub("%[%+%]", "")
  ok(folded == 200 and all:find("m230-5", 1, true) and not all:find("m200-5", 1, true), "200 menus fold: " .. folded)
  shown = bare(("<nav>"):rep(3000) .. "<a href=x>deep</a>" .. ("</nav>"):rep(3000) .. "<p>after")
  ok(shown:find("after", 1, true), "menus 3000 deep")
end

-- a list of short links is a row
eq(bare("<ul><li><a href=a>Archive</a></li><li><a href=b>By email</a></li><li><a href=c>About</a></li></ul>"),
   "Archive · By email · About", "a list of short links runs inline")
eq(bare("<ul><li><a href=a>Archive</a><li><a href=b>By email</a><li><a href=c>About</a></ul>after"),
   "Archive · By email · About\nafter", "items that aren't closed")
eq(bare("<ul><li><a href=a>Archive</a></li><li>plain</li></ul>"), "* Archive\n* plain", "an item that is no link: a list")
eq(bare("<ul><li><a href=a>one</a> and <a href=b>two</a></li><li><a href=c>x</a></li></ul>"), "* one and two\n* x",
   "an item of two links: a list")
eq(bare("<ul><li><a href=a>" .. ("word "):rep(9) .. "</a></li><li><a href=c>x</a></li></ul>"),
   "* word word word word word word word\n  word word\n* x", "a long item: a list")
eq(bare("<ul><li><a href=a>one</a><ul><li><a href=b>in</a></li><li><a href=c>in2</a></ul></li></ul>"), "* one\n  in · in2",
   "a list in an item: a list, the inner one a row")
eq(bare("<ul><li><a href=a>only</a></li></ul>"), "* only", "one item is no row")
eq(bare("<ol><li><a href=a>a</a></li><li><a href=b>b</a></li></ol>"), " 1. a\n 2. b", "a numbered list stays one")
eq(bare("x<ul><li><a href=a>a</a><li><a href=b>b</a>"), "x\na · b", "a row never closed")
eq(bare("<ul><li><a href=a>a</a><li><a href=b>b</a><p>para"), "* a\n* b\n  para", "a list never closed")
shown, links, anchors = bare("<ul><li id=first><a href=a>a</a></li><li id=second><a href=b>b</a></li></ul><p id=p>x")
ok(anchors[1] == "first@1" and anchors[2] == "second@1" and anchors[3] == "p@3", "ids in a row: " .. table.concat(anchors, " "))
-- a long one folds like a menu, and doesn't wait for its end to do so
shown, links, anchors, rr = bare("top<ul>" .. items(300, "lang") .. "</ul><p>text")
eq(shown, "top\n[+] lang1, ... (300 links)\n\ntext", "a long row of links folds")
ok(#links == 1 and links[1] == "F1", "with none of its links kept")
shown, links = bare("top<ul>" .. items(30) .. "</ul><p>text", 40, {true})
ok(shown:find("^top\n%[%-%] it1, %.%.%.\nit1 · it2 · ") and shown:find("it29 · it30\n\ntext$") and #links == 31 and
   not shown:find("\n·", 1, true),
   "and opens: " .. shown)
shown = bare("<nav aria-label=N><ul>" .. items(30) .. "</ul></nav>", 40, {true})
ok(shown:find("^%[%-%] N\nit1 · it2") and not shown:find("[+]", 1, true), "inside a menu it is a row")
shown = bare("<ul>" .. items(25) .. "<li>and then <b>text</b></li><li><ul><li>deep</ul><li>last</ul>end", 40, true)
ok(shown:find("it23 · it24 · it25 · and then text ·\ndeep · last\nend", 1, true), "what follows in a long row is kept: " .. shown)
do                                      -- menus have the same numbers whatever is laid out
  local src = "<ul>" .. items(25) .. "<li><ul>" .. items(25, "in") .. "</ul><nav>" .. items(5, "n") .. "</nav></ul>" ..
              "<nav aria-label=Last>" .. items(5, "z") .. "</nav>"
  local function last(unfold)
    local t, l = bare(src, 40, unfold)
    for i, spec in ipairs(l) do
      if spec:find("^F") and (t:find("[+] Last", 1, true) or t:find("[-] Last", 1, true)) then
        local n = 0
        for line in t:gmatch("[^\n]+") do
          if line:find("^%[.%] ") then n = n + 1 end
          if line:find("^%[.%] Last") then break end
        end
        local seen = 0
        for _, s in ipairs(l) do
          if s:find("^F") then seen = seen + 1 if seen == n then return s end end
        end
      end
    end
  end
  ok(last(nil) == "F3" and last({true}) == "F3" and last({true, true}) == "F3" and last(true) == "F3",
     "the same menu numbers folded or not: " .. tostring(last(nil)) .. " " .. tostring(last({true})) .. " " .. tostring(last(true)))
end
eq(bare("<p>|<br>|<br>+--"), "|\n|\n+--", "a mark on a line the page broke itself")
do                                      -- a list that is never a row is held back only so far
  local before = kb()
  local t, n = {}, 0
  local sink = {line = function() n = n + 1 end, link = function() return 1 end, anchor = function() end}
  local r = render.new{width = 40, sink = sink}
  local p = html.parser(r)
  p:feed("<ul><li>")
  for _ = 1, 20000 do p:feed("<a href=x title='" .. ("t"):rep(200) .. "'><b></b></a>") end
  local held = kb() - before
  p:finish() r:finish()
  ok(held < 200, "an endless item holds back " .. math.floor(held) .. " KB")
end

-- what the review of the folding found (2026-12-24)
do
  local function fold_named(src, label, unfold)     -- the number of the menu whose line says so
    local t, _, _, r = bare(src, 40, unfold)
    local lines = {}
    for line in (t .. "\n"):gmatch("([^\n]*)\n") do lines[#lines + 1] = line end
    for n, f in pairs(r.folds) do
      if (lines[f.line] or ""):find("^%[.%] " .. label) then return n end
    end
  end
  local function same_number(src, label, what)
    local a, b = fold_named(src, label), fold_named(src, label, true)
    local c = a and fold_named(src, label, {[a] = true})
    local d = fold_named(src, label, {true})
    ok(a and a == b and a == c and a == d, what .. ": " .. tostring(a) .. " " .. tostring(b) .. " " .. tostring(c) .. " " .. tostring(d))
  end
  -- a list that is hidden, or a menu, or has an id, is still what it says
  eq(bare("a <ul hidden><li><a href=1>secret1</a><li><a href=2>secret2</a></ul>b"), "a b", "a hidden list of links stays hidden")
  eq(bare("a <ul style='display: none'><li><a href=1>s1</a><li><a href=2>s2</a></ul>b"), "a b", "one hidden by its style too")
  shown = bare("<ul>" .. items(22) .. "<li><ul hidden><li><a href=s>secret</a></ul><li><a href=z>last</a></ul>", 40, true)
  ok(not shown:find("secret", 1, true) and shown:find("it22 · last", 1, true), "and one inside a long row laid out: " .. shown:sub(-40))
  shown, links, anchors = bare("<p>x</p><ul id=menu><li><a href=1>one</a><li><a href=2>two</a></ul>")
  eq(shown .. " " .. table.concat(anchors, " "), "x\n\none · two menu@3", "a row's own id is a place")
  eq(bare("<ul role=navigation>" .. items(8) .. "</ul>x"), "[+] Menu (8 links)\nx", "a list that says it is a menu is one")
  -- a menu or a list never closed
  shown, links = bare("<p>top</p><nav><ul><li><a href=a>Home</a><li><a href=b>About</a>")
  ok(shown == "top\n\nHome · About" and #links == 2, "a menu and its list both left open: " .. shown)
  eq(bare("<p>top</p><nav><ul><li><a href=a>Home</a><li><a href=b>About</a></nav><p>after</p><ul><li>x<li>y</ul>"),
     "top\n\nHome · About\n\nafter\n\n* x\n* y", "a list left open in a menu ends with the menu")
  eq(bare("<div><ul>" .. items(25) .. "</div><h1>Article</h1><p>The article text"),
     "[+] it1, ... (25 links)\n\nArticle\n\nThe article text", "a long list left open ends where what it stands in ends")
  shown = bare("<div><ul>" .. items(25) .. "</div><h1>Article</h1><p>The article text<ul><li>a<li>b</ul>", 40, true)
  ok(shown:find("it25\n\nArticle\n\nThe article text\n\n* a\n* b", 1, true), "laid out too: " .. shown:sub(-60))
  eq(bare("<div><ul>" .. items(25) .. "<li><div><a href=q>in a div</a></div></ul></div><p>after"),
     "[+] it1, ... (26 links)\n\nafter", "what starts and ends inside the list doesn't end it")
  eq(bare("<div><ul><li><a href=1>one</a><li><a href=2>two</a></div><p>after"), "one · two\n\nafter", "a short one as well")
  -- menus with no links
  eq(bare("<nav><h2>Appearance</h2><button>hide</button></nav>x"), "x", "a title and a button that does nothing: no menu")
  -- a form's controls are the form's, folded or not
  shown, links, anchors, rr = bare("<nav><form action=/s><input name=q><input type=submit value=Search></form></nav><p>text")
  ok(#rr.controls == 2 and shown:find("[ Search ]", 1, true), "a search box in a menu is shown: " .. shown)
  shown, links, anchors, rr = bare("<form action=/s><nav><input type=hidden name=tok value=1></nav><input name=q></form>")
  ok(#rr.controls == 2 and rr.controls[1].name == "tok", "a hidden field in a menu goes with its form")
  -- what a form sends doesn't depend on what is folded: a menu in a form is laid out as it stands
  local function ctl(src, unfold)
    local t, _, _, r = bare(src, 40, unfold)
    local c = {}
    for i, k in ipairs(r.controls) do c[i] = tostring(k.kind) .. ":" .. tostring(k.name) .. "@" .. r.forms[k.form].action end
    return table.concat(c, " "), t
  end
  local function same_controls(src, want, what)
    local a, b, c = ctl(src), ctl(src, true), ctl(src, {true})
    ok(a == b and a == c and (not want or a == want), what .. ": " .. a .. " | " .. b .. " | " .. c)
  end
  do
    local src = "<form action=/a><nav>" .. items(6) .. "<input name=q value=nav>" .. items(3, "z") .. "</nav></form>" ..
                "<form action=/b><input name=q></form>"
    same_controls(src, "text:q@/a text:q@/b", "a menu in a form: the same controls, whatever is open")
    eq(bare(src), bare(src, 40, true), "and the same page")
    ok(not bare(src):find("[+]", 1, true), "with no line to fold it")
  end
  same_controls("<form action=/f><ul>" .. items(25) .. "<li><input name=late></ul><input name=q></form>", "text:late@/f text:q@/f",
                "a long row in a form isn't folded either")
  -- a form in a menu is folded with it, whole, and the line says so
  do
    local src = "<nav>" .. items(6) .. "<form action=/s><input name=q><input type=submit value=Go></form></nav>" ..
                "<form action=/b><input name=q></form>"
    local c, t = ctl(src)
    ok(c == "text:q@/b" and t:find("[+] Menu (6 links, a form)", 1, true), "a form in a large menu is in its fold: " .. t)
    c, t = ctl(src, true)
    ok(c == "text:q@/s submit:nil@/s text:q@/b" and t:find("[ Go ]", 1, true), "and there when the menu is open: " .. c)
    local _, _, _, r1 = bare(src)
    local _, _, _, r2 = bare(src, 40, true)
    ok(r1.controls[1].menu == nil and r2.controls[1].menu == 1 and r2.controls[3].menu == nil,
       "a control knows the open menu it is in")
  end
  same_controls("<nav>" .. items(6) .. "<form action=/s></nav><input name=q><nav>" .. items(6) .. "</nav>", "text:q@/s",
                "a form left open in a menu is open after it, folded or not")
  same_controls("a<form role=navigation action=/s><input name=q><input type=submit></form>b", "text:q@/s submit:nil@/s",
                "a form is never a menu")
  same_controls("<form action=/s><nav>" .. items(6) .. "<template><input name=q></template></nav></form>x", "",
                "what a page keeps out of sight in a menu stays out")
  shown, links, anchors, rr = bare("<nav>" .. items(6) .. "<input name=q><button>go</button></nav>x")
  ok(shown == "[+] Menu (6 links)\nx" and #rr.controls == 0, "controls outside any form open no menu: " .. shown)
  -- something hidden and left open ends with what it stands in
  eq(bare("<nav>" .. items(6) .. "<span aria-hidden=true>x</nav><h1>Article</h1>"), "[+] Menu (6 links)\n\nArticle",
     "hidden and never closed, in a folded menu")
  shown = bare("<nav>" .. items(6) .. "<span aria-hidden=true>x</nav><h1>Article</h1>", 40, true)
  ok(shown:find("it6\n\nArticle$"), "in one laid out: " .. shown:sub(-30))
  eq(bare("<nav><a href=1>one</a> <span hidden>x</nav><h1>Article</h1>"), "one\n\nArticle", "in a small one")
  eq(bare("<div><span hidden>x <div>y</div> z</div><p>after"), "after", "and in anything else")
  eq(bare("<div>a <div hidden>b <div>c</div> d</div> e</div>f"), "a e\nf", "what closes inside it doesn't end it")
  -- what is hidden ends at its end tag, whatever end tags a table in it left out
  for what, src in pairs{
    ["a dialog"] = "<p>before<dialog><table><tr><td>x</table></dialog><h1>Article</h1><p>The text",
    ["a hidden form"] = "<p>before<form hidden><table><tr><td><input name=a></table></form><h1>Article</h1><p>The text",
    ["hidden details"] = "<p>before<details hidden><table><tr><th>h<td>x</table></details><h1>Article</h1><p>The text",
    ["a hidden span"] = "<p>before<span hidden><table><tr><td>x<tr><td>y</table></span><h1>Article</h1><p>The text",
  } do
    eq(bare(src), "before\n\nArticle\n\nThe text", "a table with end tags left out in " .. what)
    eq(bare(src, 40, true), "before\n\nArticle\n\nThe text", "and with all laid out")
  end
  -- a menu is a block or a list
  eq(bare("<span role=navigation>" .. items(6) .. "</span>x"):sub(1, 5), "* it1", "a span that says it is a menu is none")
  eq(bare("<form action=/f><ul role=navigation>" .. items(3) .. "</ul></form>"), "it1 · it2 · it3", "a menu-list in a form is a row like any other")
  -- a list keeps its kind and its level
  eq(bare("<form action=/f><ol><li>one<ul role=navigation>" .. items(2) .. "<li><input name=a></ul><li>two</ol></form>"):match("%S[^\n]*$"),
     "2. two", "a numbered list goes on after a menu-list in it")
  eq(bare("<ul><li>outer<ul><li><a href=1>a</a></li></div><li><a href=2>b</a></li></ul><li>next</ul>"),
     "* outer\n  a · b\n* next", "an end tag for nothing open ends nothing")
  -- the same numbers, folded or open
  same_number("<ul>" .. items(25) .. "<li><ul role=navigation><li><a href=x>x</a></ul></ul><nav aria-label=Last>" ..
              items(5, "z") .. "</nav>", "Last", "a list that is a menu inside a long row")
  same_number("<ul role=navigation><li><ul>" .. items(25) .. "</ul></li><li><ul>" .. items(25, "b") .. "</ul></li><li>x</ul>" ..
              "<nav aria-label=Last>" .. items(5, "z") .. "</nav>", "Last", "long rows inside a list that is a menu")
  same_number("<ul>" .. items(25) .. "<li><form action=/f><nav aria-label=In>" .. items(6) .. "<nav>" .. items(5) ..
              "</nav><select name=s><option>a</select></nav></form></ul><div><nav aria-label=Last>" .. items(5, "z") .. "</nav></div>",
              "Last", "a form's control in a menu in a long row")
  same_number("<ul>" .. items(25) .. "<li><form action=/f><nav aria-label=In>" .. items(6) .. "<ul><li><select name=s><option>a</select></ul>" ..
              "</nav></form><ul>" .. items(25, "c") .. "</ul></ul><nav aria-label=Last>" .. items(5, "z") .. "</nav>",
              "Last", "a list around the control")
  same_number("<form><ul role=navigation><li><a href=x>x</a><ul><li><input name=a></li></ul></li></ul></form><ul>" .. items(25) ..
              "</ul><nav aria-label=Last>" .. items(5, "z") .. "</nav>", "Last", "a control in a list in a menu-list in a form")
  same_number("<form><div role=navigation><div role=navigation><div><a href=x>x</a><input name=a></div></div></div></form><ul>" ..
              items(25) .. "</ul><nav aria-label=Last>" .. items(5, "z") .. "</nav>", "Last", "menus in menus in a form")
  -- Where a menu, a long row or something hidden ends doesn't depend on what is folded, on pages
  -- with end tags missing too: the menus keep their numbers, and what stands outside them is
  -- the same.
  local function outside(src, unfold)
    local t, _, _, r = bare(src, 40, unfold)
    local c = {}
    for _, k in ipairs(r.controls) do
      if not k.menu then c[#c + 1] = tostring(k.kind) .. ":" .. tostring(k.name) end
    end
    local names = {}
    local lines = {}
    for line in (t .. "\n"):gmatch("([^\n]*)\n") do lines[#lines + 1] = line end
    for n, f in pairs(r.folds) do
      local name = (lines[f.line] or ""):match("%[.%] (L%d+)")
      if name then names[name] = n end
    end
    return table.concat(c, " "), names, t
  end
  local function differs(src)             -- nil, or how
    local c, names, shown = outside(src)
    local ways = {true}
    for _, n in pairs(names) do ways[#ways + 1] = {[n] = true} end
    for _, unfold in ipairs(ways) do
      local c2, names2, shown2 = outside(src, unfold)
      for word in shown:gmatch("w%d+w") do   -- what is shown folded is shown with more laid out
        if not shown2:find(word, 1, true) then return word .. " is shown folded, not with some open" end
      end
      if c2 ~= c then return "outside the menus [" .. c .. "] folded, [" .. c2 .. "] with some open" end
      for name, n in pairs(names) do
        if names2[name] and names2[name] ~= n then return name .. " is menu " .. n .. " folded, " .. names2[name] .. " with some open" end
      end
    end
  end
  local L1, L9 = "<nav aria-label=L1>", "<nav aria-label=L9>" .. items(5, "z") .. "</nav>"
  for what, src in pairs{
    ["hidden and left open in a long row"] = "<ul>" .. items(25) .. "<li><div hidden></ul><form action=/f><input name=q>" .. L9,
    ["a form in it, its end tag in what is hidden"] = "<ul>" .. items(25) .. "<li><form action=/f><div hidden></form></ul><button>go</button>" .. L9,
    ["a form hidden in it"] = "<ul>" .. items(25) .. "<li><div hidden><form action=/f></ul><button>go</button>" .. L9,
    ["a list hidden in it"] = "<ul>" .. items(25) .. "<li><div hidden><ol></div><form action=/f></ol><button>go</button>" .. L9,
    ["an end tag for no list in it"] = "<ul>" .. items(25) .. "<li>" .. L1 .. "</ol></ul><form action=/f><input name=h>" .. L9,
    ["a menu left open in a menu-list"] = "<ul role=navigation>" .. L1 .. "</ul><form action=/f><input name=h>" .. L9,
    ["a menu and a form left open in a row in a table"] = "<table><ul>" .. items(25) .. "<li>" .. L1 .. "<form action=/f></table><input name=i>" .. L9,
    ["a block in a small menu in a menu"] = "<div>" .. L1 .. "<nav aria-label=L2><div></div><a href=x>y</a></nav></nav><form action=/f><input name=i>" .. L9,
    ["a menu that is a span, a block left open in it"] = "<span role=navigation><div role=navigation></span><form action=/f><input name=i>" .. L9,
    ["a template left open in one"] = "<span role=navigation><template>text </span><form action=/f><textarea name=t>x</textarea>" .. L9,
    ["a button left open at a menu's end"] = L1 .. "<form action=/f><button>go</nav>" .. L9,
    ["and at the page's"] = L9 .. L1 .. "<form action=/f><button>go",
    ["a control in a list in a menu-list in a form"] = "<form><ul role=navigation><li><a href=x>x</a><ul><li><input name=a></li></ul></li></ul></form><ul>" ..
      items(25) .. "</ul>" .. L9,
    ["a row never closed, in a menu never closed"] = L1 .. "<ul>" .. items(25) .. "<li><form action=/f><input name=q>",
    ["something hidden in a menu, left open past its end"] = "<div role=navigation><dialog><div role=navigation></div></svg></div>w1w <h2>h</h2>" .. L9,
  } do
    local why = differs(src)
    ok(not why, what .. (why and (": " .. why) or ""))
  end
  -- and so for pages made at random, well formed and not (the seed is fixed: the same ones each run)
  do
    math.randomseed(20261225)
    local label
    local function link() return "<a href=x>l" .. math.random(99) .. "</a>" end
    local function many(n)
      local q = {}
      for i = 1, n do q[i] = "<li>" .. link() .. "</li>" end
      return table.concat(q)
    end
    local function nav() label = label + 1 return "<nav aria-label=L" .. label .. ">" end
    local words = 0
    local function word() words = words + 1 return "w" .. words .. "w " end
    local soup = {nav, "</nav>", "<ul>", "</ul>", function() return "<li>" .. link() end, function() return many(1) end,
      function() return many(2) end, "</li>", "<div>", "</div>", "<form action=/f>", "</form>",
      function() return "<input name=i" .. math.random(9) .. ">" end, "<input type=hidden name=h>",
      "<select name=s><option>a<option>b</select>", "<button>go</button>", "<button>go", word, word, link,
      "<ul role=navigation>", "<ul hidden>", "<div hidden>", "<h2>Head</h2>", "<p>",
      function() return "<ul>" .. many(22) end, "<ol>", "</ol>", "<td>", "</td>", "<table><tr>", "</table>",
      "<span hidden>", "<span>", "</span>", "<template>", "</template>", "<section>", "</section>",
      "<span role=navigation>", "<div role=navigation>", "<textarea name=t>x</textarea>",
      "<dialog>", "</dialog>", "<details hidden>", "</details>", "<form hidden>", "<td>x", "<tr><th>h",
      "<menu role=navigation>", "</menu>", "<svg>", "</svg>", "<a hidden>", "</a>"}
    local function node(depth)
      local k = math.random(depth > 4 and 6 or 17)
      if k == 1 then return word() elseif k == 2 then return link()
      elseif k == 3 then return "<input name=i" .. math.random(9) .. ">"
      elseif k == 4 then return "<h2>Head</h2>"
      elseif k == 5 then return "<input type=hidden name=h>"
      elseif k == 6 then return "<select name=s><option>a<option>b</select>" end
      local inner = {}
      for i = 1, math.random(0, 4) do inner[i] = node(depth + 1) end
      inner = table.concat(inner)
      if k == 7 then return nav() .. inner .. "</nav>"
      elseif k == 8 then return "<ul>" .. many(math.random(1, 30)) .. "<li>" .. inner .. "</li></ul>"
      elseif k == 9 then return "<ul>" .. many(math.random(1, 30)) .. "</ul>"
      elseif k == 10 then return "<div>" .. inner .. "</div>"
      elseif k == 11 then return "<form action=/f>" .. inner .. "</form>"
      elseif k == 12 then return "<ul role=navigation>" .. many(math.random(1, 8)) .. "<li>" .. inner .. "</li></ul>"
      elseif k == 13 then return "<div hidden>" .. inner .. "</div>"
      elseif k == 14 then return "<ul hidden>" .. many(3) .. "</ul>"
      elseif k == 15 then return "<table><tr><td>" .. inner .. (math.random(2) == 1 and "</td></tr>" or "") .. "</table>"
      elseif k == 16 then return (math.random(2) == 1 and "<dialog>" or "<span hidden>") .. inner .. (math.random(2) == 1 and "</dialog>" or "</span>")
      else return "<ol><li>" .. inner .. "</li></ol>" end
    end
    local bad, first = 0, nil
    local cases = tonumber(os.getenv("WEB_RANDOM_PAGES")) or 600    -- more, by hand
    for case = 1, cases do
      label, words = 0, 0
      local t = {}
      if case % 2 == 0 then
        for i = 1, math.random(1, 6) do t[i] = node(0) end
      else
        for i = 1, math.random(2, 30) do
          local part = soup[math.random(#soup)]
          t[i] = type(part) == "function" and part() or part
        end
      end
      local src = table.concat(t)
      local fine, why = pcall(differs, src)
      if not fine or why then
        bad = bad + 1
        first = first or (tostring(why) .. " in " .. src)
      end
    end
    ok(bad == 0, cases .. " pages made at random lay out alike folded and open" .. (first and (": " .. bad .. " don't, the first: " .. first) or ""))
  end

  same_number("<nav aria-label=A>" .. items(6) .. "<form action=/s><ul role=navigation><li><a href=a>a</a><li><a href=b>b</a></ul>" ..
              "<input name=q></form></nav><nav aria-label=Last>" .. items(5, "z") .. "</nav>", "Last", "a menu-list that is a row, in a form in a menu")
  -- places inside a folded menu find its line
  shown, links, anchors = bare("<p>x</p><nav><h2 id=sec>Contents</h2>" .. items(8) .. "</nav><p id=after>text")
  eq(table.concat(anchors, " "), "sec@3 after@5", "an id inside a folded menu is its line")
  -- a mark that starts a block keeps its place and its look
  eq(bare("<form action=/s><div>: <input name=q> go</div></form>"), ": [____________________] go", "a mark before a control stays before it")
  shown, links = lay("<div>.<a href=/x>net</a></div>")
  ok(shown:find("^%.{@1}net"), "a mark before a link is no part of the link: " .. shown)
end

-- a picture's text and its caption
eq(bare("<figure><a href=/f/Page5.JPG?w=200><img alt='Page 5 of the manuscript'></a><figcaption>Page 5 of the manuscript</figcaption></figure><p>Text"),
   "Page 5 of the manuscript\n\nText", "a picture's text isn't said twice")
-- a picture that is a link to a page: the link isn't lost with its line
shown, links = bare("<div><a href=/story><img alt='Big headline of the day'></a></div><h3>Big headline of the day</h3>")
ok(shown == "Big headline of the day\n\nBig headline of the day" and links[1] == "U/story", "a linked picture stays when the text is no link: " .. shown)
shown, links = bare("<div><a href=/story><img alt='Big headline of the day'></a></div><h3><a href=/story>Big headline of the day</a></h3>")
ok(shown == "Big headline of the day" and links[#links] == "U/story", "and goes when the text is a link too: " .. shown)
shown, links = bare("<a href=/home><img alt='Wikipedia'></a><p>Wikipedia is a free encyclopedia")
ok(shown == "Wikipedia\n\nWikipedia is a free encyclopedia" and links[1] == "U/home", "a logo before text that starts with its name: " .. shown)
eq(bare("<div><img alt='A cat on a mat'></div><div>A cat on a mat, looking out</div>"), "A cat on a mat, looking out",
   "nor when the caption starts with it")
eq(bare("<div><img alt='A cat'></div><div>A dog</div>"), "[A cat]\nA dog", "another caption: both")
eq(bare("<p><img alt='A cat'> A cat sat"), "[A cat] A cat sat", "a picture in a line of text stays")
eq(bare("<div><img alt='A cat'></div>"), "[A cat]", "a picture at the page's end")
shown, links, anchors, rr = bare("<h2>One</h2><div id=pic><img alt='The same words'></div><p id=cap>The same words</p><h2 id=three>Three</h2>")
eq(shown, "One\n\nThe same words\n\nThree", "with a blank line between them")
eq(table.concat(anchors, " "), "pic@3 cap@3 three@5", "the places after a line left out")
eq(table.concat(rr.heads, " "), "1 5", "and the headings")
shown, links, anchors, rr = bare("<h2>One</h2><div><img alt='The same words'></div><h2 id=two>Two</h2><p>The same words")
eq(shown, "One\n\n[The same words]\n\nTwo\n\nThe same words", "a heading between them: both")
eq(table.concat(anchors, " ") .. " " .. table.concat(rr.heads, " "), "two@5 1 5", "and its place")
do                                      -- many ids after a picture: none lost, the line kept
  local t = {"<div><img alt='pic'></div>"}
  for i = 1, 200 do t[#t + 1] = "<span id=i" .. i .. "></span>" end
  shown, links, anchors = bare(table.concat(t) .. "<div>pic</div>")
  ok(#anchors == 200 and anchors[200] == "i200@2" and shown == "[pic]\npic", "ids while a line is held back: " .. #anchors)
end

-- small things
eq(bare("<div><h1>Welcome</h1>,</div><div>the free one</div>"), "Welcome\n\nthe free one", "a comma between two blocks is no line")
eq(bare("<p>, and so on"), ", and so on", "a comma that starts a line of text stays")
eq(bare("<div><code>|</code>: bitwise OR</div>"), "|: bitwise OR", "an operator that starts a line stays")
eq(bare("<ul><li>.</li><li>|</li></ul>"), "* .\n* |", "and one that is a whole item")
eq(bare("<table><tr><td>.</td><td>dot</td></tr></table>"), ". dot", "or a cell")
eq(bare("one <a href=x> two</a> three"), "one two three", "one blank before a link")
eq(bare("a<span aria-hidden=true> | </span>b<span aria-hidden=false>c</span>"), "abc", "aria-hidden")
eq(bare("<h2>History<span class='mw-editsection'>[<a href=e>edit</a>]</span></h2>"), "History", "an editor's mark")
eq(bare("<a href=a><img src=/x/250px-A_long_file_name.jpg></a>"), "[image]", "a picture link with no text")
shown, links, anchors, rr = bare("<header>Site<p>menu</header><main><h1>Title</h1></main>")
eq(rr.main_line, 5, "where the main part starts: at its first text")
shown, links, anchors, rr = bare("<p>a<div role=main>Title</div>")
eq(rr.main_line, 2, "by its role")
shown, links, anchors, rr = bare("<p>no main part")
eq(rr.main_line, nil, "a page that doesn't say")
do                                      -- the tokenizer reads the attributes the layout needs
  local got = {}
  local h = {wants = {}, hints = {"mw-editsection"}, text = function() end, close = function() end,
             open = function(name, a) got[name] = a ~= nil end}
  local p = html.parser(h)
  p:feed("<div role=x><span aria-hidden=true><b class=mw-editsection><i class=plain><u title=other>")
  p:finish()
  ok(got.div and got.span and got.b and not got.i and not got.u, "attributes by hint")
end

-- SOS allows 20 nested levels of C calls, the compiler's nesting included (a chain of ".." over
-- many lines nests a level a line): on the board a file that needs more fails to load with "C
-- stack overflow". How many a file needs is found here by compiling it ever deeper inside pcalls.
local function compiles(src, extra)
  local function nest(n)
    if n == 0 then return load(src, "=x", "t") end
    local good, chunk = pcall(nest, n - 1)
    return good and chunk or nil
  end
  return type(nest(extra)) == "function"
end
local function room(src)                -- the most levels that can be taken away from it
  local lo, hi = -1, 400
  while hi - lo > 1 do
    local mid = (lo + hi) // 2
    if compiles(src, mid) then lo = mid else hi = mid end
  end
  return lo
end
local most = room("return 1")
for _, name in ipairs{"html", "text", "url", "store", "render", "page", "web"} do
  local fh = assert(io.open("web/" .. name .. ".lua"))
  local src = fh:read("a")
  fh:close()
  local needs = most - room(src)
  -- 12 leaves 8 of the 20 for the launcher, require and what calls it (geom/editor.lua and
  -- vlm/cli.lua, which load on a board, need 12 by this count; web's deepest needs 10)
  ok(needs <= 12, name .. ".lua nests the compiler " .. needs .. " levels deep, more than 12")
end

-- a site under a root SOS doesn't have: the message says what to do
do
  local download = sos.http.download
  sos.http.download = function() return nil, "the server's certificate isn't signed by a root this firmware trusts" end
  local r, why = page.fetch("https://other.example/x", "/c/10.htm")
  sos.http.download = download
  eq(why, "Not trusted. As root: tls roots add other.example (its root is missing)", "a root SOS lacks")
  ok(not r and why:find("other.example", 1, true) < 60, "the command comes first")

  -- the firmware's words (src/tls/tls_errtext.c) when the approved list wasn't used: not that advice
  for _, reason in ipairs{"no SD card", "changed since approval", "can't open it (in use?)"} do
    sos.http.download = function()
      return nil, "TLS handshake: the approved root list wasn't used (" .. reason .. "); see 'tls roots' (-188)"
    end
    r, why = page.fetch("https://other.example/x", "/c/10.htm")
    sos.http.download = download
    eq(why, "Root list not used; see 'tls roots': " .. reason, "an unused root list: " .. reason)
    -- the bottom row of a screen of 40 columns, cut as web.lua's draw() does
    local row = text.cut(why, 40 - 1)
    ok(not r and row:find("Root list not used; see 'tls roots'", 1, true), "what to do fits 40 columns: " .. row)
  end
end

print(("%d passed, %d failed"):format(passed, failed))
if failed > 0 then os.exit(1) end
