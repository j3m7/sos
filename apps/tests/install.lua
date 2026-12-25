-- install.sh with stand-ins for sftp and ssh, from the repository's top directory: lua tests/install.lua
local passed, failed = 0, 0
local function ok(cond, what)
  if cond then passed = passed + 1 else failed = failed + 1 print("FAIL  " .. what) end
end
local dir = os.tmpname()
os.remove(dir)
assert(os.execute("mkdir '" .. dir .. "'"))
local function put(name, text)
  local f = assert(io.open(dir .. "/" .. name, "w"))
  f:write(text)
  f:close()
  os.execute("chmod 755 '" .. dir .. "/" .. name .. "'")
end
-- sftp -q -b <batch> <target>: where the login lands; what it was told is kept
put("sftp", '#!/bin/sh\ncat "$3" >> ' .. dir .. '/told\necho "Remote working directory: /home/ana"\n')

-- Runs install.sh against a board whose ssh does `answer`; what it said, whether it was happy, sftp's commands.
local function run(answer)
  put("ssh", "#!/bin/sh\ncat > " .. dir .. "/asked\n" .. answer .. "\n")
  put("told", "")
  local p = io.popen(("SFTP='%s/sftp' SSH='%s/ssh' ./install.sh ana@board 2>&1"):format(dir, dir))
  local said = p:read("a")
  local good = p:close()
  local f = assert(io.open(dir .. "/told"))
  local told = f:read("a")
  f:close()
  return said, good, told
end

local said, good, told = run([[echo "ana@board> lua -e ..."; echo "false	module 'lfs' not found:"]])
ok(not good and said:find("older one; nothing installed", 1, true) and not told:find("\nput ") and not told:find("mkdir"),
  "a board without lfs is left as it is: " .. said)
local f = assert(io.open(dir .. "/asked"))
ok(f:read("a") == "lua -e 'print(pcall(require, \"lfs\"))'\nexit\n", "what it is asked")
f:close()
said, good, told = run([[echo "true	table: 0x20001234"]])
ok(good and said:find("need an SOS with lfs", 1, true) and said:find("installed in /home/ana: ", 1, true), "one with lfs: " .. said)
ok(told:find("\nput files/fs.lua apps/files/fs.lua\n", 1, true) and not told:find("hostlfs", 1, true) and not told:find("host.lua", 1, true),
  "the shared module goes up, the workstation's don't")
ok(told:find("\n-rm apps/foil/files.lua\n-rm apps/vlm/files.lua\n", 1, true), "an earlier install's modules go")
said, good, told = run("exit 255")
ok(good and told:find("\nput ", 1, true), "no answer (a password login): installed: " .. said)

os.execute("rm -r '" .. dir .. "'")
print(("%d passed, %d failed"):format(passed, failed))
os.exit(failed == 0)
