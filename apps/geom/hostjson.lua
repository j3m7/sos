-- JSON for the workstation only (tests, trying the editor without a board): the board uses
-- sos.json and never loads this file. It follows sos.json's rules: a table whose keys are 1 to
-- n is an array, any other an object with sorted keys, an empty table is {}.
local M = {}
M.null = setmetatable({}, {__tostring = function() return "null" end})

local ESC = {['"'] = '\\"', ["\\"] = "\\\\", ["\n"] = "\\n", ["\r"] = "\\r", ["\t"] = "\\t"}

local function str(s)
  return '"' .. s:gsub('[%c"\\]', function(c) return ESC[c] or ("\\u%04x"):format(c:byte()) end) .. '"'
end

local function enc(v, depth)
  local tv = type(v)
  if v == nil or v == M.null then return "null" end
  if tv == "boolean" then return tostring(v) end
  if tv == "number" then
    assert(v == v and v ~= math.huge and v ~= -math.huge, "not a finite number")
    return tostring(v)
  end
  if tv == "string" then return str(v) end
  assert(tv == "table", "can't encode a " .. tv)
  assert(depth < 32, "nested too deep")
  local n = 0
  for _ in pairs(v) do n = n + 1 end
  local out = {}
  if n > 0 and n == #v then
    for i = 1, n do out[i] = enc(v[i], depth + 1) end
    return "[" .. table.concat(out, ",") .. "]"
  end
  local keys = {}
  for k in pairs(v) do
    assert(type(k) == "string" or math.type(k) == "integer", "bad key")
    keys[#keys + 1] = tostring(k)
  end
  table.sort(keys)
  for i, k in ipairs(keys) do
    local val = v[k]
    if val == nil then val = v[math.tointeger(tonumber(k))] end
    out[i] = str(k) .. ":" .. enc(val, depth + 1)
  end
  return "{" .. table.concat(out, ",") .. "}"
end

function M.encode(v) return enc(v, 0) end

function M.decode(s)
  local pos = 1
  local value
  local function fail(what) error({what .. " at byte " .. pos}) end
  local function ws() pos = s:find("[^ \t\r\n]", pos) or #s + 1 end
  local function string_()
    local out, i = {}, pos + 1
    while true do
      local c = s:sub(i, i)
      if c == "" then pos = i fail("unterminated string") end
      if c == '"' then pos = i + 1 return table.concat(out) end
      if c == "\\" then
        local e = s:sub(i + 1, i + 1)
        if e == "u" then
          out[#out + 1] = utf8.char(tonumber(s:sub(i + 2, i + 5), 16) or fail("bad \\u"))
          i = i + 6
        else
          out[#out + 1] = ({n = "\n", r = "\r", t = "\t", b = "\b", f = "\f"})[e] or e
          i = i + 2
        end
      else
        out[#out + 1] = c
        i = i + 1
      end
    end
  end
  function value()
    ws()
    local c = s:sub(pos, pos)
    if c == "{" then
      local t = {}
      pos = pos + 1
      ws()
      if s:sub(pos, pos) == "}" then pos = pos + 1 return t end
      while true do
        ws()
        if s:sub(pos, pos) ~= '"' then fail("expected a string") end
        local k = string_()
        ws()
        if s:sub(pos, pos) ~= ":" then fail("expected ':'") end
        pos = pos + 1
        t[k] = value()
        ws()
        local d = s:sub(pos, pos)
        pos = pos + 1
        if d == "}" then return t end
        if d ~= "," then pos = pos - 1 fail("expected ',' or '}'") end
      end
    elseif c == "[" then
      local t, n = {}, 0
      pos = pos + 1
      ws()
      if s:sub(pos, pos) == "]" then pos = pos + 1 return t end
      while true do
        n = n + 1
        t[n] = value()
        ws()
        local d = s:sub(pos, pos)
        pos = pos + 1
        if d == "]" then return t end
        if d ~= "," then pos = pos - 1 fail("expected ',' or ']'") end
      end
    elseif c == '"' then
      return string_()
    elseif s:sub(pos, pos + 3) == "true" then pos = pos + 4 return true
    elseif s:sub(pos, pos + 4) == "false" then pos = pos + 5 return false
    elseif s:sub(pos, pos + 3) == "null" then pos = pos + 4 return M.null
    end
    local num = s:match("^-?%d+%.?%d*[eE]?[+-]?%d*", pos)
    local n = num and tonumber(num)
    if not n then fail("unexpected text") end
    pos = pos + #num
    return n
  end
  local ok, v = pcall(function()
    local r = value()
    ws()
    if pos <= #s then fail("text after the value") end
    return r
  end)
  if ok then return v end
  return nil, type(v) == "table" and v[1] or tostring(v)
end

return M
