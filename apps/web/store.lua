-- store: a page's lines on the card. A rendered page is far larger than a script's memory on a
-- board without PSRAM, so its lines go to a file as they are made, 32 to a block, and come back
-- a block at a time; in memory are only each block's place in the file, the blocks not yet
-- written and the last few read. The same holds a page's links. The files are opened for each
-- piece: a page may stay half laid out for long.
local fs = require("fs")
local store = {}

local PER = 32                          -- lines to a block
local FLUSH = 4096                      -- bytes waiting before they are written
local KEPT = 4                          -- blocks read and kept

local L = {}
L.__index = L

-- A new, empty file of lines at `path`.
function store.new(path)
  local ok, why = fs.write(path, "")
  if not ok then return nil, why end
  return setmetatable({path = path, n = 0, nb = 0, offs = {0}, tags = {}, tag = 0, cur = {},
                       pend = {}, pbytes = 0, kept = {}, age = {}, tick = 0}, L)
end

function L:count() return self.n end

-- One more line (no "\n" in it). `self.tag` at a block's first line is kept with the block.
function L:add(line)
  local cur = self.cur
  local k = #cur + 1
  if k == 1 then self.tags[self.nb + 1] = self.tag end
  cur[k] = line
  self.n = self.n + 1
  if k == PER then self:close_block() end
end

function L:close_block()
  local cur, b = self.cur, self.nb
  local size = #cur                     -- the block's bytes: its lines and a "\n" each
  for i = 1, #cur do size = size + #cur[i] end
  self.pend[b] = cur
  if not self.pfirst then self.pfirst = b end
  self.pbytes = self.pbytes + size
  self.offs[b + 2] = self.offs[b + 1] + size
  self.nb, self.cur = b + 1, {}
  if self.pbytes >= FLUSH then self:flush() end
end

-- Write what waits. An error (the card is full, or gone) is raised.
function L:flush()
  if self.pbytes == 0 then return end
  local out = {}
  for b = self.pfirst, self.nb - 1 do
    out[#out + 1] = table.concat(self.pend[b], "\n")
    out[#out + 1] = "\n"
  end
  local ok, why = fs.append(self.path, table.concat(out))
  if not ok then error("writing the page: " .. tostring(why), 0) end
  self.pend, self.pfirst, self.pbytes = {}, nil, 0
end

-- No more lines: the last, short block is closed and everything written.
function L:finish()
  if #self.cur > 0 then self:close_block() end
  self:flush()
end

-- Block b (from 0) as a table of lines.
function L:block(b)
  if b == self.nb then return self.cur end
  local blk = self.pend[b] or self.kept[b]
  self.tick = self.tick + 1
  if blk then
    self.age[b] = self.tick
    return blk
  end
  local off, len = self.offs[b + 1], self.offs[b + 2] - self.offs[b + 1]
  local parts = {}
  while len > 0 do
    local s, why = fs.read(self.path, off, math.min(len, 16384))
    if not s or s == "" then error("reading the page: " .. tostring(why or "it is shorter"), 0) end
    parts[#parts + 1] = s
    off, len = off + #s, len - #s
  end
  blk = {}
  for line in table.concat(parts):gmatch("([^\n]*)\n") do blk[#blk + 1] = line end
  local count, oldest = 0, nil
  for kb in pairs(self.kept) do
    count = count + 1
    if not oldest or self.age[kb] < self.age[oldest] then oldest = kb end
  end
  if count >= KEPT then self.kept[oldest], self.age[oldest] = nil, nil end
  self.kept[b], self.age[b] = blk, self.tick
  return blk
end

-- Line i (from 1), or nil past the end.
function L:get(i)
  if i < 1 or i > self.n then return nil end
  return self:block((i - 1) // PER)[(i - 1) % PER + 1]
end

-- The first line of the last block whose tag is below `tag`: where to start looking for what
-- the tag counts (a link's number).
function L:line_before_tag(tag)
  local lo, hi = 0, #self.tags - 1      -- blocks lo..hi; the answer is the last with tags < tag
  local best = 0
  while lo <= hi do
    local mid = (lo + hi) // 2
    if self.tags[mid + 1] < tag then best, lo = mid, mid + 1 else hi = mid - 1 end
  end
  return best * PER + 1
end

-- Drop the file.
function L:remove()
  os.remove(self.path)
end

store.PER = PER
return store
