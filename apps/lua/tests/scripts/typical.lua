-- typical.lua words|whole|records: three everyday jobs, for how much memory they use (README.md, "Memory"). The first two work on a text of 200 KB, text.txt.
local job = ...
if job ~= "records" then
    local out, i = assert(io.open("text.txt", "w")), 0
    while out:seek() < 200000 do
        i = i + 1
        out:write(("Line %d has word%d and word%d, as many a line of a text has.\n"):format(i, i * 7919 % 3000, i % 1000))
    end
    out:close()
end
if job == "words" then                  -- counted line by line, the most common first
    local count, words = {}, {}
    for line in io.lines("text.txt") do
        for w in line:gmatch("%w+") do count[w] = (count[w] or 0) + 1 end
    end
    for w in pairs(count) do words[#words + 1] = w end
    table.sort(words, function(a, b) return count[a] > count[b] or count[a] == count[b] and a < b end)
    print(#words > 3000, words[1])
elseif job == "whole" then              -- read at once, changed, written
    local f = assert(io.open("text.txt"))
    local s = f:read("a"):gsub("%a+", string.upper)
    f:close()
    f = assert(io.open("text.txt", "w"))
    f:write(s)
    f:close()
    print(#s >= 200000, s:sub(1, 10))
else                                    -- 2,000 records of 6 fields, sorted, as CSV
    local all, lines = {}, {}
    for i = 1, 2000 do all[i] = {id = i, name = "name" .. i, x = i * 0.37, y = i * 7919 % 1000, day = "2027-01-01", ok = i % 3 == 0} end
    table.sort(all, function(a, b) return a.y < b.y or a.y == b.y and a.id < b.id end)
    for i, r in ipairs(all) do lines[i] = table.concat({r.id, r.name, r.x, r.y, r.day, tostring(r.ok)}, ",") end
    print(#table.concat(lines, "\n") > 80000, lines[1])
end
