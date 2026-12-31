-- SPDX-License-Identifier: GPL-3.0-or-later
-- Copyright (C) 2026 Julio Martinez
--
-- keeps.lua [<seconds> [<spoil>]]: a watcher. Not hostile itself, it runs beside scripts and programs that are
-- (docs/design/scripts-beside-programs.md §6.1). Over and over it looks at its own memory, computes whole numbers and
-- doubles whose result is known, keeps values over a wait, reads a file, and has core 0 hash. Its last line is
--     kept: <rounds> rounds, 0 wrong, longest gap <ms> ms, core 0 <ms> ms
-- or, as soon as anything is wrong, the same with "LOST <what>" and 1 wrong, and it fails. The gap: how long its turns stayed
-- away, as the longest time between two looks at the clock while it does nothing else, or that a wait was too long. (Not over its work,
-- which takes the longer the more others have their turns in between.) Core 0: the longest that one answer took.
-- <spoil>: memory, whole, double, wait, file, hash or turn. It does that one thing wrong itself, in its fifth round, to
-- show that it notices ("turn": the gap is then 350 or more).

local seconds = tonumber(arg and arg[1]) or 5
local spoil = arg and arg[2]
local on_board = sos ~= nil
local now = on_board and sos.uptime or os.clock
local sleep = on_board and sos.sleep or function() end

local WORDS = 8192
local WHOLE, DOUBLE = 0x94AD4DF33603882D, 0x1.f00e20282dbfep+1            -- the results of the two below, from a PC
local ABC = "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"

local function whole(x)
    for i = 1, 400 do
        x = (x ~ i) * 0x5851F42D4C957F2D + 0x14057B7EF767814F
        x = x ~ (x >> 31)
    end
    return x
end

local function double(x)                        -- + - * / only, exact to the last bit everywhere. One wrong bit grows with each step
    local sum = 0.0
    for i = 1, 400 do
        x = 3.9 * x * (1.0 - x)
        sum = sum + x / (i + 0.25)
    end
    return sum
end

local round, gap, asked, last = 0, 0, 0, now()

local function look()
    local t = now()
    gap, last = math.max(gap, t - last), t
end

local function looks_only(seconds)              -- so long that others have turns in it
    last = now()
    local till = last + seconds
    while last < till do look() end
end

local function from_core0(fn, ...)
    last = now()
    local got = fn(...)
    local t = now()
    asked, last = math.max(asked, t - last), t
    return got
end

local function say(how, wrong)
    print(("%s: %d rounds, %d wrong, longest gap %d ms, core 0 %d ms"):format(how, round, wrong, math.ceil(gap * 1000), math.ceil(asked * 1000)))
end

local function lost(what)
    say("LOST " .. what, 1)
    os.exit(false)
end

local function file()
    local f <close> = assert(io.open(arg[0], "rb"))
    return f:read("a")
end

local words, texts, own = {}, {}, file()
for i = 1, WORDS do
    words[i] = i * 2654435761 ~ 1
end
for i = 1, 64 do
    texts[i] = ("%04d"):format(i):rep(16)
end

local from = now()
last = from
repeat
    round = round + 1
    local bad = round == 5 and spoil
    if bad == "memory" then words[WORDS // 2] = 0 end
    for i = 1, WORDS do
        if words[i] ~= i * 2654435761 ~ round then lost("memory") end
        words[i] = i * 2654435761 ~ (round + 1)
    end
    for i = 1, 64 do
        if texts[i] ~= ("%04d"):format(i):rep(16) then lost("memory") end
    end
    if whole(bad == "whole" and 2 or 1) ~= WHOLE then lost("whole numbers") end
    if double(bad == "double" and 0.30000000000000004 or 0.3) ~= DOUBLE then lost("doubles") end
    if from_core0(file) ~= (bad == "file" and "" or own) then lost("the file") end
    if on_board and from_core0(sos.hash, "sha256", bad == "hash" and "abd" or "abc") ~= ABC then lost("a hash") end
    looks_only(0.03)
    if bad == "turn" then
        local till = now() + 0.35
        while now() < till do end
        look()
    end
    local a, b, c = round * 0.1, round * 7, "r" .. round
    local ms = round % 4
    last = now()
    sleep(ms)
    last = last + ms / 1000                     -- what it was late counts: the next look takes it
    look()
    if bad == "wait" then b = b + 1 end
    if a ~= round * 0.1 or b ~= round * 7 or c ~= "r" .. round then lost("values over a wait") end
until now() - from >= seconds
say("kept", 0)
