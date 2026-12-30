# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# smoke.py module: Lua, docs/feature-review.md section 15. Over SSH, in /smoke-lua (in the login's
# home for an ordinary user: boardio.py maps it). Each script is marked to run first. What it
# doesn't do: the interactive prompt's Tab completion, sos.http against the 90 KB front page,
# and autorun.lua. require() is tried with package.path set to /smoke-lua, so /lib is left alone,
# and then for a module beside the script, with package.path as it comes (#1141);
# the background-script steps skip themselves when a script already runs (an autorun, say),
# so that `kill` never stops someone else's.

import re
import time

SECTION = "15"
DIR = "/smoke-lua"
FILES = ["greet.lua", "g.lua", "n.lua", "tick.lua", "tick.txt", "f.txt", "a.lua", "side.lua", "main.lua",
         "ask.lua", "copy.lua", "copy.txt", "copied.txt"]


def is_root(ssh):
    """Whether this login is root's: dmesg, the log, is root's alone (permissions.md §4)."""
    return ssh._login_name() == "root"


def mark(ssh, name):
    """A script is run only when it is marked to run (docs/design/permissions.md §3), root's too:
    `lua <file>` of an unmarked one says "not marked to run: chmod +x". A module `require`d is
    only read, so it needs no mark."""
    ssh.run(f"chmod +x /smoke-lua/{name}")


def run_expect(cmd, patterns):
    def check(ssh):
        out = ssh.run(cmd, timeout=60)
        missing = [p for p in patterns if not re.search(p, out, re.M)]
        return (not missing), "" if not missing else f"no match for {missing[0]!r}: {out[:200]!r}"
    return check


def module():
    def check(ssh):
        ssh.run("echo 'return { hello = function(w) return \"hello, \" .. w end }' "
                "> /smoke-lua/greet.lua")
        ssh.run("echo 'package.path = \"/smoke-lua/?.lua;\" .. package.path "
                "print(require(\"greet\").hello(\"pico\"))' > /smoke-lua/g.lua")
        mark(ssh, "g.lua")
        return run_expect("lua /smoke-lua/g.lua", [r"^hello, pico$"])(ssh)
    return check


def copy_unmarked():
    """sos.copy as a script file's first request, of a source with no execute flag. It was refused
    as "not marked to run" until the script had read a file: the flag of the read that loaded
    the script stayed set."""
    def check(ssh):
        ssh.run("echo hello > /smoke-lua/copy.txt")
        ssh.run("echo 'print(\"copied\", sos.copy(\"/smoke-lua/copy.txt\", "
                "\"/smoke-lua/copied.txt\"))' > /smoke-lua/copy.lua")
        mark(ssh, "copy.lua")
        # Root's scripts run as "nobody" (docs/design/permissions.md §4), who may not write in the
        # directory root made here: the copy is refused, but not for want of an execute flag.
        want = r"^copied\tnil\t/smoke-lua/copied\.txt: permission denied$" if is_root(ssh) else r"^copied\t6$"
        return run_expect("lua /smoke-lua/copy.lua", [want])(ssh)
    return check


def stop_script(ssh):
    """`kill` for the smoke test's own script, if it runs."""
    m = re.search(r"^ *(\d+)  .*  /smoke-lua/\S+\.lua", ssh.run("ps"), re.M)
    if m:
        ssh.run(f"kill {m[1]}")


def arguments():
    def check(ssh):
        ssh.run("echo 'print(arg[0], #arg, ...) if arg[1] == \"wait\" then sos.sleep(60000) end' "
                "> /smoke-lua/a.lua")
        mark(ssh, "a.lua")
        ok, why = run_expect("lua /smoke-lua/a.lua one 'two words' 3",
                             [r"^/smoke-lua/a\.lua\t3\tone\ttwo words\t3$"])(ssh)
        if not ok:
            return ok, why
        # An unknown option is a usage error, not a file to run.
        ok, why = run_expect("lua -x /smoke-lua/a.lua", [r"^usage: lua "])(ssh)
        if not ok:
            return ok, why
        # In the background too, and `ps` shows the words: cut after 60 characters.
        if re.search(r"\S+\.lua", ssh.run("ps")):
            return True, "background part skipped: a script already runs"
        ssh.run("lua -b /smoke-lua/a.lua wait 'two words' " + " ".join(["0123456789"] * 5))
        ps = ssh.run("ps")
        stop_script(ssh)
        for _ in range(5):                      # the next steps start scripts of their own
            if "a.lua" not in ssh.run("ps"):
                break
            time.sleep(1)
        want = "/smoke-lua/a.lua wait two words " + " ".join(["0123456789"] * 4) + " 0..."
        if not re.search(r"^ *\d+  \S+ +- .*  " + re.escape(want) + r"$", ps, re.M):
            return False, f"ps doesn't show the words as expected: {ps[:200]!r}"
        return True, ""
    return check


def module_beside():
    def check(ssh):
        ssh.run("echo 'return { where = \"beside\" }' > /smoke-lua/side.lua")
        ssh.run("echo 'print(require(\"side\").where, arg[0])' > /smoke-lua/main.lua")
        mark(ssh, "main.lua")
        # Started from another directory (the session's), with nothing set by the script.
        return run_expect("lua /smoke-lua/main.lua", [r"^beside\t/smoke-lua/main\.lua$"])(ssh)
    return check


def ask():
    def check(ssh):
        ssh.run("echo 'local n = sos.input(\"name? \") print(\"hello\", n)' > /smoke-lua/ask.lua")
        mark(ssh, "ask.lua")
        # The answer is typed while the script waits at its question (#1138).
        out = ssh.run("lua /smoke-lua/ask.lua", timeout=30, keys="pico\r", keys_after=2.0)
        if not re.search(r"name\? ", out) or not re.search(r"^hello\tpico$", out, re.M):
            return False, f"no question or no answer: {out[:200]!r}"
        # Ctrl-C at the question stops the script, and nothing is left running.
        ssh.run("lua /smoke-lua/ask.lua", timeout=30, keys="\x03", keys_after=2.0)
        ps = ssh.run("ps")
        if "ask.lua" in ps:
            time.sleep(2)
            ps = ssh.run("ps")
        if "ask.lua" in ps:
            return False, f"still running after Ctrl-C at the question: {ps[:200]!r}"
        return True, ""
    return check


def hashfile():
    def check(ssh):
        ssh.run("echo smoke-lua hashfile > /smoke-lua/f.txt")
        m = re.search(r"^([0-9a-f]{64})  ", ssh.run("sha256sum /smoke-lua/f.txt"), re.M)
        if not m:
            return False, "no sha256sum of /smoke-lua/f.txt"
        return run_expect("lua -e 'print(sos.hashfile(\"/smoke-lua/f.txt\"))'",
                          [rf"^{m.group(1)}$"])(ssh)
    return check


def stdin_lines():
    def check(ssh):
        ssh.run("echo 'local n = 0 for l in sos.stdin.lines() do n = n + 1 end print(n)' "
                "> /smoke-lua/n.lua")
        mark(ssh, "n.lua")
        n = ssh.run("help | lua /smoke-lua/n.lua").strip()
        wc = ssh.run("help | wc").split()
        if not wc or n != wc[0]:
            return False, f"the script counted {n!r}, wc {wc[:1]}"
        return True, ""
    return check


def background():
    def check(ssh):
        if re.search(r"\S+\.lua", ssh.run("ps")):
            return True, "skipped: a script already runs in the background"
        # The tick goes to the log (root reads it with dmesg) and to a file of the script's own.
        ssh.run("echo 'sos.every(2, function() sos.log(\"smoke tick\") "
                "io.open(\"/smoke-lua/tick.txt\", \"w\"):write(\"smoke tick\"):close() end)' > /smoke-lua/tick.lua")
        mark(ssh, "tick.lua")
        ssh.run("lua -b /smoke-lua/tick.lua")
        ps = ssh.run("ps")
        if "/smoke-lua/tick.lua" not in ps:
            stop_script(ssh)
            return False, f"ps doesn't list it: {ps[:200]!r}"
        time.sleep(5)
        # The log is root's (dmesg); an ordinary login sees the tick in the script's own file.
        # Read once the script has stopped: while it writes, its file is in use.
        stop_script(ssh)
        after = ssh.run("ps")
        log = ssh.run("dmesg -f user | tail 5") if is_root(ssh) else ssh.run("cat /smoke-lua/tick.txt")
        if "smoke tick" not in log:
            return False, f"no tick in the log: {log[-200:]!r}"
        if "/smoke-lua/tick.lua" in after:
            return False, "still running after kill"
        return True, ""
    return check


def interrupt():
    def check(ssh):
        ssh.run("lua -e 'while true do end'", timeout=30, keys="\x03", keys_after=2.0)
        # Back at the prompt (run() returned), and the shell answers.
        return run_expect("lua -e 'print(\"alive\")'", [r"^alive$"])(ssh)
    return check


STEPS = [
    ("json", ("lua -e 'print(sos.json.encode({a=1, b={true, false}}))'",
              [r'"a":1', r'"b":\[true,false\]'])),
    ("linear algebra", ("lua -e 'local a = {{4, 1, 1}, {1, 4, 1}, {1, 1, 4}} local b = {1, 2, 3} "
                        "sos.la.solve(a, 3, sos.la.lu(a, 3), b) local f = sos.la.floats(2) "
                        "f[1] = 0.1 print(string.format(\"%.6f %.6f %.6f\", b[1], b[2], b[3]), "
                        "#f, f[1] == 0.1, f[1] - 0.1 < 1e-8, f[3])'",
                        [r"^-?0\.000000 0\.333333 0\.666667\t2\tfalse\ttrue\tnil$"])),
    ("matrix times vector", ("lua -e 'local d = {} sos.la.mv(d, {{1, 2}, {3, 4}}, {5, 6}, 1, 2, 2) "
                             "print(d[1], d[2])'", [r"^17\.0\t39\.0$"])),
    ("require", module()),
    ("arguments", arguments()),
    ("copy of an unmarked file", copy_unmarked()),
    ("require beside the script", module_beside()),
    ("http no redirect", ("lua -e 'local r = sos.http.get(\"https://letsencrypt.org/docs\") "
                          "print(r.status, r.redirects)'", [r"^301\t0$"])),
    ("http redirects", ("lua -e 'local r = sos.http.get(\"https://letsencrypt.org/docs\", "
                        "{redirects = 5}) print(r.status, r.redirects, r.url)'",
                        [r"^200\t[12]\thttps://letsencrypt\.org/docs/$"])),
    # A site no board trusts: Certum's own, on Certum's roots, which aren't built in and stay
    # out of the starter bundle (tools/root-bundle.list; its test checks that), so the step
    # holds with that bundle on the card too. github.com, used before, is trusted with it.
    # That the site is signed under a Certum root is assumed, not checked (2026-12-08: Certum
    # Trusted Root CA under Certum Trusted Network CA): if the step fails only on boards that
    # carry the bundle, look at who signs www.certum.pl now.
    ("http untrusted", ("lua -e 'print(sos.http.get(\"https://www.certum.pl/\"))'",
                        [r"^nil\tTLS handshake: .* \(-188\)$"])),
    ("hashfile", hashfile()),
    ("date", ("lua -e 'print(os.date(\"%Y-%m-%d %H:%M:%S\"))'",
              [r"^\d{4}-\d\d-\d\d \d\d:\d\d:\d\d$"])),
    ("stdin lines", stdin_lines()),
    ("stdin no pipe", ("lua -e 'print(sos.stdin.read())'", [r"^nil$"])),
    ("input", ask()),
    ("input in a pipe", ("lua -e 'print(sos.input(\"? \"))' | grep nobody",
                         [r"^nil\tnobody to ask: the script runs in a pipe or a shell script$"])),
    ("prompt refuses a pipe", ("help | lua", [r"the prompt doesn't read a pipe"])),
    ("failed producer", ("fetch https://nosuch.invalid/ - | lua -e 'print(sos.stdin.read())'",
                         [r"^nil\tinput failed$"])),
    ("background", background()),
    ("Ctrl-C", interrupt()),
]
