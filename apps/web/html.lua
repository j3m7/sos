-- html: an HTML tokenizer for web. Text, tags and their attributes come out as they complete,
-- whatever pieces the page arrives in; nothing is refused: broken HTML degrades to text.
-- Plain Lua.
--
--   local p = html.parser(h)      h.text(s), h.open(name, attrs or nil, selfclosed), h.close(name);
--                                 h.wants[name] = true for the tags whose attributes matter
--   p:feed(piece) ... p:finish()
--
-- Text is given decoded (entities), as UTF-8. Attributes come as a table (lower-case names, the
-- first of a repeated one, values decoded) for the tags in h.wants and for any tag that may have
-- an id, a role or an aria- attribute or be hidden (its text has "id", "role", "aria-" or
-- "display" in it, or one of the words in h.hints, if the handler has that list); for the others
-- attrs is nil. selfclosed: the tag ended in "/>". The contents of
-- script and style are dropped; those of title and textarea come as one text, then the close.
local html = {}

local find, sub, byte = string.find, string.sub, string.byte

-- --- entities ------------------------------------------------------------------------------------

-- HTML 4's 252 named entities and apos; a name not here stays as written.
-- One literal: a chain of ".." nests the parser a level a line, and SOS allows 20 (docs/lua.md).
local NAMED = " \z
  quot=34 amp=38 apos=39 lt=60 gt=62 nbsp=160 iexcl=161 cent=162 pound=163 curren=164 yen=165 brvbar=166 \z
  sect=167 uml=168 copy=169 ordf=170 laquo=171 not=172 shy=173 reg=174 macr=175 deg=176 plusmn=177 \z
  sup2=178 sup3=179 acute=180 micro=181 para=182 middot=183 cedil=184 sup1=185 ordm=186 raquo=187 \z
  frac14=188 frac12=189 frac34=190 iquest=191 Agrave=192 Aacute=193 Acirc=194 Atilde=195 Auml=196 \z
  Aring=197 AElig=198 Ccedil=199 Egrave=200 Eacute=201 Ecirc=202 Euml=203 Igrave=204 Iacute=205 \z
  Icirc=206 Iuml=207 ETH=208 Ntilde=209 Ograve=210 Oacute=211 Ocirc=212 Otilde=213 Ouml=214 \z
  times=215 Oslash=216 Ugrave=217 Uacute=218 Ucirc=219 Uuml=220 Yacute=221 THORN=222 szlig=223 \z
  agrave=224 aacute=225 acirc=226 atilde=227 auml=228 aring=229 aelig=230 ccedil=231 egrave=232 \z
  eacute=233 ecirc=234 euml=235 igrave=236 iacute=237 icirc=238 iuml=239 eth=240 ntilde=241 \z
  ograve=242 oacute=243 ocirc=244 otilde=245 ouml=246 divide=247 oslash=248 ugrave=249 uacute=250 \z
  ucirc=251 uuml=252 yacute=253 thorn=254 yuml=255 OElig=338 oelig=339 Scaron=352 scaron=353 \z
  Yuml=376 fnof=402 circ=710 tilde=732 Alpha=913 Beta=914 Gamma=915 Delta=916 Epsilon=917 Zeta=918 \z
  Eta=919 Theta=920 Iota=921 Kappa=922 Lambda=923 Mu=924 Nu=925 Xi=926 Omicron=927 Pi=928 Rho=929 \z
  Sigma=931 Tau=932 Upsilon=933 Phi=934 Chi=935 Psi=936 Omega=937 alpha=945 beta=946 gamma=947 \z
  delta=948 epsilon=949 zeta=950 eta=951 theta=952 iota=953 kappa=954 lambda=955 mu=956 nu=957 \z
  xi=958 omicron=959 pi=960 rho=961 sigmaf=962 sigma=963 tau=964 upsilon=965 phi=966 chi=967 \z
  psi=968 omega=969 thetasym=977 upsih=978 piv=982 ensp=8194 emsp=8195 thinsp=8201 zwnj=8204 \z
  zwj=8205 lrm=8206 rlm=8207 ndash=8211 mdash=8212 lsquo=8216 rsquo=8217 sbquo=8218 ldquo=8220 \z
  rdquo=8221 bdquo=8222 dagger=8224 Dagger=8225 bull=8226 hellip=8230 permil=8240 prime=8242 \z
  Prime=8243 lsaquo=8249 rsaquo=8250 oline=8254 frasl=8260 euro=8364 image=8465 weierp=8472 \z
  real=8476 trade=8482 alefsym=8501 larr=8592 uarr=8593 rarr=8594 darr=8595 harr=8596 crarr=8629 \z
  lArr=8656 uArr=8657 rArr=8658 dArr=8659 hArr=8660 forall=8704 part=8706 exist=8707 empty=8709 \z
  nabla=8711 isin=8712 notin=8713 ni=8715 prod=8719 sum=8721 minus=8722 lowast=8727 radic=8730 \z
  prop=8733 infin=8734 ang=8736 and=8743 or=8744 cap=8745 cup=8746 int=8747 there4=8756 sim=8764 \z
  cong=8773 asymp=8776 ne=8800 equiv=8801 le=8804 ge=8805 sub=8834 sup=8835 nsub=8836 sube=8838 \z
  supe=8839 oplus=8853 otimes=8855 perp=8869 sdot=8901 lceil=8968 rceil=8969 lfloor=8970 \z
  rfloor=8971 lang=9001 rang=9002 loz=9674 spades=9824 clubs=9827 hearts=9829 diams=9830 "

-- Windows-1252's 0x80-0x9f, which pages mean by &#128;-&#159; and by those bytes.
local CP1252 = {
  [128] = 0x20ac, [130] = 0x201a, [131] = 0x192, [132] = 0x201e, [133] = 0x2026, [134] = 0x2020,
  [135] = 0x2021, [136] = 0x2c6, [137] = 0x2030, [138] = 0x160, [139] = 0x2039, [140] = 0x152,
  [142] = 0x17d, [145] = 0x2018, [146] = 0x2019, [147] = 0x201c, [148] = 0x201d, [149] = 0x2022,
  [150] = 0x2013, [151] = 0x2014, [152] = 0x2dc, [153] = 0x2122, [154] = 0x161, [155] = 0x203a,
  [156] = 0x153, [158] = 0x17e, [159] = 0x178,
}
html.CP1252 = CP1252

-- A numeric entity's character: Windows-1252 for 128-159, U+FFFD for what isn't a character,
-- nothing for the other controls but tab and the line ends.
local function numeric(cp)
  if not cp or cp == 0 or cp > 0x10ffff or (cp >= 0xd800 and cp <= 0xdfff) then return "\u{fffd}" end
  if cp < 32 then return (cp == 9 or cp == 10 or cp == 13) and string.char(cp) or "" end
  if cp >= 127 and cp <= 159 then
    cp = CP1252[cp]
    if not cp then return "" end
  end
  return utf8.char(cp)
end

local named = {}                        -- the names seen that are entities: their text
local function by_name(name)
  local v = named[name]
  if v == nil and #name <= 8 then
    local cp = NAMED:match(" " .. name .. "=(%d+) ")
    if cp then
      v = utf8.char(tonumber(cp))
      named[name] = v                   -- only what is in the list: a page can't fill this
    end
  end
  return v                              -- nil: stays as written
end

-- Text with its entities decoded. A named one needs its ';' ("&copy=2" in an address is not ©),
-- a numeric one doesn't.
local function decode(s)
  if not find(s, "&", 1, true) then return s end
  s = s:gsub("&#(%d+);?", function(d) return numeric(tonumber(d)) end)
  s = s:gsub("&#[xX](%x+);?", function(x) return numeric(#x <= 8 and tonumber(x, 16) or nil) end)
  return (s:gsub("&(%a%w*);", by_name))
end
html.decode = decode

-- --- the tokenizer -------------------------------------------------------------------------------

local MAX_TAG = 16384                   -- a tag longer than this is dropped
local MAX_RAW = 16384                   -- a title's or a textarea's text at most

-- Elements whose content isn't markup: dropped (false) or given as one text (true).
local RAW = {script = false, style = false, iframe = false, noembed = false, noframes = false,
             xmp = true, title = true, textarea = true}

local P = {}
P.__index = P

function html.parser(h)
  return setmetatable({h = h, buf = "", mode = nil}, P)
end

-- A tag's attributes from s[j] on: the index of its '>' or nil if the tag isn't whole yet.
-- With `attrs`, they are collected there.
local function scan(s, j, attrs)
  while true do
    j = find(s, "[^%s/]", j)
    if not j then return nil end
    local c = byte(s, j)
    if c == 62 then return j end
    local e = find(s, "[%s=/>]", j + 1)
    if not e then return nil end
    local name = attrs and sub(s, j, e - 1):lower()
    j = find(s, "%S", e)
    if not j then return nil end
    local value = ""
    if byte(s, j) == 61 then
      j = find(s, "%S", j + 1)
      if not j then return nil end
      c = byte(s, j)
      if c == 34 or c == 39 then
        local q = find(s, c == 34 and '"' or "'", j + 1, true)
        if not q then return nil end
        if attrs then value = sub(s, j + 1, q - 1) end
        j = q + 1
      elseif c ~= 62 then
        local e2 = find(s, "[%s>]", j)
        if not e2 then return nil end
        if attrs then value = sub(s, j, e2 - 1) end
        j = e2
      end
    end
    if attrs and attrs[name] == nil then attrs[name] = decode(value) end
  end
end

local rawpats = {}
local function rawpat(name)             -- the close tag of a raw element, in either case
  local p = rawpats[name]
  if not p then
    p = "</" .. name:gsub("%a", function(c) return "[" .. c .. c:upper() .. "]" end) .. "[%s/>]"
    rawpats[name] = p
  end
  return p
end

-- The open tag at buf[lt]: the index after it, or nil if it isn't whole yet.
function P:tag(buf, lt, n)
  local _, b, name = find(buf, "^<(%a[^%s/>]*)", lt)
  if b == n then return nil end
  name = name:lower()
  local gt = scan(buf, b + 1)
  if not gt then return nil end
  local h, attrs = self.h, nil
  if gt > b + 1 then
    local want = h.wants[name]
    if not want then
      local text = sub(buf, b + 1, gt - 1):lower()
      want = find(text, "id", 1, true) or find(text, "display", 1, true) or   -- id=, hidden
             find(text, "role", 1, true) or find(text, "aria-", 1, true)
      local hints = h.hints             -- and what else the handler looks for in a tag
      if not want and hints then
        for i = 1, #hints do
          if find(text, hints[i], 1, true) then want = true break end
        end
      end
    end
    if want then
      attrs = {}
      scan(buf, b + 1, attrs)
    end
  end
  h.open(name, attrs, byte(buf, gt - 1) == 47)
  local raw = RAW[name]
  if raw ~= nil then
    self.mode, self.rawname, self.rawtext, self.rawlen = "raw", name, raw and {} or nil, 0
  end
  return gt + 1
end

function P:run(eof)
  local buf, h = self.buf, self.h
  local i, n = 1, #buf
  while i <= n do
    local mode = self.mode
    if mode == "comment" then
      local _, b = find(buf, "-->", i, true)
      if not b then i = math.max(i, n - 1) break end
      i, self.mode = b + 1, nil
    elseif mode == "skip" then
      local a = find(buf, ">", i, true)
      if not a then i = n + 1 break end
      i, self.mode = a + 1, nil
    elseif mode == "raw" then
      local name, text = self.rawname, self.rawtext
      local a, b = find(buf, rawpat(name), i)
      local stop = a or (eof and n + 1) or math.max(i, n - #name - 1)
      if text and stop > i and self.rawlen < MAX_RAW then
        text[#text + 1] = sub(buf, i, stop - 1)
        self.rawlen = self.rawlen + stop - i
      end
      if not a then i = stop break end
      if text then h.text(decode(table.concat(text))) end
      self.rawtext = nil
      h.close(name)
      i, self.mode = b, "skip"
    else
      local lt = find(buf, "<", i, true)
      if not lt then
        local e = n
        if not eof then                 -- an entity cut by the end of the piece waits
          local amp = find(buf, "&[#%w]*$", math.max(i, n - 12))
          if amp then e = amp - 1 end
        end
        if e >= i then h.text(decode(sub(buf, i, e))) end
        i = e + 1
        break
      end
      if lt > i then h.text(decode(sub(buf, i, lt - 1))) end
      i = lt
      local c = byte(buf, lt + 1)
      if not c then
        if eof then h.text("<") i = n + 1 end
        break
      elseif c == 33 then                               -- "<!"
        if n < lt + 3 and not eof then break end
        if sub(buf, lt + 2, lt + 3) == "--" then
          if n < lt + 6 and not eof then break end
          if byte(buf, lt + 4) == 62 then               -- "<!-->" and "<!--->" are whole comments
            i = lt + 5
          elseif sub(buf, lt + 4, lt + 5) == "->" then
            i = lt + 6
          else
            i, self.mode = lt + 4, "comment"
          end
        else
          i, self.mode = lt + 2, "skip"
        end
      elseif c == 63 then                               -- "<?"
        i, self.mode = lt + 2, "skip"
      elseif c == 47 then                               -- "</"
        local _, b, name = find(buf, "^</(%a[^%s/>]*)", lt)
        if b then
          if b == n and not eof then break end
          i, self.mode = b + 1, "skip"
          h.close(name:lower())
        elseif n < lt + 2 and not eof then
          break
        else
          i, self.mode = lt + 2, "skip"
        end
      elseif (c >= 65 and c <= 90) or (c >= 97 and c <= 122) then
        local nxt = self:tag(buf, lt, n)
        if nxt then
          i = nxt
        elseif eof or n - lt > MAX_TAG then
          i, self.mode = lt + 1, "skip"
        else
          break
        end
      else
        h.text("<")
        i = lt + 1
      end
    end
  end
  if eof and self.mode == "raw" and self.rawtext then
    h.text(decode(table.concat(self.rawtext)))
    h.close(self.rawname)
  end
  self.buf = sub(buf, i)
end

function P:feed(piece)
  self.buf = self.buf .. piece
  self:run(false)
end

function P:finish()
  self:run(true)
  self.buf = ""
end

return html
