#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
"""tools/board/provision-board.py against a board in memory: no network, USB or board. What it
refuses before the start, what it sends and what it leaves, a card that isn't ready, and that
only the host key the console showed gets into known_hosts."""

import contextlib
import hashlib
import importlib.util
import io
import os
import re
import subprocess
import sys
import tempfile
import types
import unittest
from unittest import mock

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
spec = importlib.util.spec_from_file_location(
    "provision_board", os.path.join(ROOT, "tools/board/provision-board.py"))
pb = importlib.util.module_from_spec(spec)
spec.loader.exec_module(pb)

ADOPTED = "card: x\nowners: this configuration's (adopted)\nfree:   1 GB"
with open(os.path.join(ROOT, "src/fs/fs.h"), encoding="utf-8") as header:
    WHY = dict(re.findall(r'#define FS_OWNERS_(NONE|OTHER)_WHY +"(.*)"', header.read()))
OTHER, NONE = ("card: x\nowners: not adopted, root's alone, nothing runs from it: " + WHY[k]
               for k in ("OTHER", "NONE"))
CONF = ("wifi_ssid = net\nwifi_password = secret-one\nconsole_password = secret-two\n"
        "ssh_key = alice,root ssh-ed25519 AAAA me\n")


def digest(data):
    return hashlib.sha256(data).hexdigest()


class Board:
    """The card's files by path, and the commands the script runs on it or for it."""

    def __init__(self, card=ADOPTED, pinned=None):
        self.card, self.files, self.pinned, self.ran = card, {}, pinned, []
        self.pages = b"pages"
        self.broken = ()                    # tools that say they worked and change nothing

    def connect(self, host, user):
        assert user == "root"
        return types.SimpleNamespace(login=lambda: None, close=lambda: None, run=self.line)

    def line(self, text, timeout=30):
        if text == "sd":
            return self.card
        if text.startswith("sha256sum "):
            return "\n".join(f"{digest(self.files[p])}  {p}" if p in self.files else
                             f"sha256sum: {p}: no such file" for p in text.split()[1:])
        if text == "tls roots":
            data = self.files.get(pb.ROOTS)
            good = data is not None and digest(data) == self.pinned
            return ("built-in: A, B\nsd:       /var/conf/tls/roots.pem " +
                    ("approved, 22 certificate(s)" if good else "none approved") +
                    ("\npinned:   " + ":".join(re.findall("..", self.pinned[:16].upper())) + "..."
                     if self.pinned else ""))
        raise AssertionError(text)

    def run(self, cmd, **kw):
        tool = os.path.basename(cmd[0])
        if tool == "man-bundle.sh":
            with open(cmd[2], "wb") as f:
                f.write(self.pages)
            return 0
        self.ran.append(tool)
        if tool in self.broken:
            return 0
        if tool == "man-install.sh":
            self.files[pb.PAGES] = self.pages
        elif tool == "tz-install.sh":
            with open(os.path.join(ROOT, "tz/zones.bundle"), "rb") as f:
                self.files[pb.ZONES] = f.read()
        elif tool == "sftp":
            with open(kw["input"].split('"')[1], "rb") as f:
                self.files[pb.ROOTS] = f.read()
        else:
            raise AssertionError(cmd)
        return 0


class Case(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.dir = tmp.name
        self.roots = self.write("roots.pem", "certificates")
        out = contextlib.redirect_stdout(io.StringIO())
        out.__enter__()
        self.addCleanup(out.__exit__, None, None, None)

    def write(self, name, text):
        path = os.path.join(self.dir, name)
        with open(path, "w", encoding="utf-8") as f:
            f.write(text)
        return path

    def stops(self, status, text, fn, *args, **kw):
        with self.assertRaises(pb.Stop) as e:
            fn(*args, **kw)
        self.assertEqual(e.exception.status, status)
        self.assertIn(text, str(e.exception))
        return str(e.exception)


class Files(Case):
    def go(self, board, roots=None, check=False):
        with mock.patch.object(pb, "run", board.run):
            pb.files("h", roots, check, board.connect)

    def test_an_empty_card_gets_everything_and_a_second_run_nothing(self):
        b = Board(pinned=digest(b"certificates"))
        self.go(b, self.roots)
        self.assertEqual(b.ran, ["sftp", "man-install.sh", "tz-install.sh"])
        b.ran.clear()
        self.go(b, self.roots)
        self.assertEqual(b.ran, [])

    def test_only_what_differs_is_sent(self):
        b = Board()
        self.go(b)
        b.ran.clear()
        b.pages = b"newer pages"
        self.go(b)
        self.assertEqual(b.ran, ["man-install.sh"])

    def test_check_sends_nothing(self):
        b = Board()
        self.stops(1, pb.PAGES, self.go, b, None, True)
        self.assertEqual(b.ran, [])

    def test_a_card_that_isnt_ready_is_left_alone(self):
        unmounted = "card:   unmounted by hand ('sd mount' mounts it again)"
        # The firmware's own words: a change there has to come here.
        for source, words in (("src/fs/fs_ext4.c", "There is no valid ext4 volume"),
                              ("src/files/sdcard.c", "the card's ext4 volume isn't one SOS makes")):
            with open(os.path.join(ROOT, source), encoding="utf-8") as f:
                self.assertIn(words, f.read())
        new = "mount failed: There is no valid ext4 volume"
        refused = "sd: the card's ext4 volume isn't one SOS makes (x): 'sd format' on the console"
        for card, said, unsaid in ((new, "  sd format ", "don't format"),
                                   (refused, "on a computer", "no owner"),
                                   (OTHER, "  sd adopt ", "Copy off"), (NONE, "  sd format ", "  sd adopt "),
                                   (unmounted, "don't format", "  sd adopt "),
                                   ("no card", "don't format", "  sd adopt ")):
            b = Board(card)
            text = self.stops(3, said, self.go, b, self.roots)
            self.assertNotIn(unsaid, text)
            self.assertIn(f"--roots {self.roots} h", text)
            self.assertEqual(b.ran, [])

    def test_roots_nobody_approved(self):
        self.stops(1, "tls roots approve", self.go, Board(), self.roots)

    def test_a_board_that_approves_another_file_keeps_it(self):
        b = Board(pinned=digest(b"added on the board"))
        b.files[pb.ROOTS] = b"added on the board"
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            self.go(b, self.roots)
        self.assertIn("its roots are its own", out.getvalue().splitlines()[-1])
        self.assertEqual(b.files[pb.ROOTS], b"added on the board")
        self.assertNotIn("sftp", b.ran)
        with mock.patch.object(pb, "run", b.run):
            self.stops(1, "tls roots approve", pb.files, "h", self.roots, False, b.connect,
                       replace_roots=True)
        self.assertEqual(b.files[pb.ROOTS], b"certificates")
        with mock.patch.object(pb, "run", b.run):
            b.card = OTHER
            self.stops(3, "--replace-roots h", pb.files, "h", self.roots, False, b.connect,
                       replace_roots=True)

    def test_the_archive_is_dated_by_the_pages_not_the_commit(self):
        seen = []
        b = Board()

        def run(cmd, **kw):
            if "man-" in cmd[0]:
                seen.append(kw["env"]["SOURCE_DATE_EPOCH"])
            return b.run(cmd, **kw)
        with mock.patch.object(pb, "run", run), mock.patch.object(pb, "pages_date", lambda: "77"), \
                mock.patch.dict(os.environ):
            os.environ.pop("SOURCE_DATE_EPOCH", None)
            pb.files("h", None, False, b.connect)
        self.assertEqual(seen, ["77", "77"])

    def test_an_install_that_changed_nothing_is_a_failure(self):
        b = Board()
        b.broken = ("tz-install.sh",)
        self.stops(1, pb.ZONES, self.go, b)


class Conf(Case):
    def test_a_file_missing_something(self):
        for gone, said in (("wifi_ssid", "wifi_ssid"), ("console_password", "console_password"),
                           ("ssh_key", "for root")):
            text = "".join(ln + "\n" for ln in CONF.splitlines() if not ln.startswith(gone))
            path = self.write("p.conf", text)
            told = self.stops(2, said, pb.check_conf, pb.read_conf(path), path)
            self.assertNotIn("secret", told)
        path = self.write("p.conf", CONF.replace("alice,root", "alice"))
        self.stops(2, "for root", pb.check_conf, pb.read_conf(path), path)
        path = self.write("p.conf", "# a board\n\n" + CONF)
        pb.check_conf(pb.read_conf(path), path)

    def test_roots_file_is_beside_the_provisioning_file(self):
        path = self.write("p.conf", CONF + " roots_file =  roots.pem \r\n")
        self.assertEqual(pb.roots_path(pb.read_conf(path), path), self.roots)
        self.assertEqual(pb.roots_path([("roots_file", "/a/b")], path), "/a/b")
        self.assertIsNone(pb.roots_path([], path))

    def test_all_writes_nothing_after_a_bad_start(self):
        path = self.write("p.conf", CONF + "roots_file = gone.pem\n")
        args = types.SimpleNamespace(conf=path, serial="", preset="debug", host="")
        with mock.patch.object(pb, "run", side_effect=AssertionError("ran something")):
            self.stops(2, "gone.pem", pb.everything, args)

    def test_all_writes_and_talks_to_one_board(self):
        path = self.write("p.conf", CONF + "roots_file = roots.pem\n")
        serial = "0123456789ABCDEF"
        port = pb.boardio.console_port({"serial": serial})
        for resume in (False, True):
            args = types.SimpleNamespace(conf=path, serial="", preset="debug", host="", resume=resume)
            ran, sent = [], []
            with mock.patch.object(pb, "run", lambda cmd, **kw: ran.append(cmd) or 0), \
                    mock.patch.object(pb.glob, "glob", return_value=[port]), \
                    mock.patch.object(pb.boardio, "boards", return_value=[]), \
                    mock.patch.object(pb, "wait_console", side_effect=lambda p, w: sent.append((p, w))
                                      or types.SimpleNamespace(close=lambda: None)), \
                    mock.patch.object(pb, "wait_network", return_value=("10.0.0.7", "k")), \
                    mock.patch.object(pb, "trust_host_key") as trust, \
                    mock.patch.object(pb, "files") as files:
                pb.everything(args)
                self.assertEqual(ran, [] if resume else [["just", "provision", "debug", serial, path]])
                self.assertEqual(sent, [(port, "secret-two")])
                files.assert_called_once_with("10.0.0.7", self.roots, conf=path)
                files.side_effect = pb.Stop("the time zones weren't installed")
                self.stops(1, f"files --conf {path} 10.0.0.7", pb.everything, args)
                files.side_effect = pb.Stop("then: this", 3)
                self.assertTrue(self.stops(3, "this", pb.everything, args).endswith("this"))
                for error in (EOFError, FileNotFoundError(2, "gone", "ssh-keyscan")):
                    trust.side_effect = error
                    told = self.stops(1, f"--resume --serial {serial} --conf {path}", pb.everything,
                                      args)
                    self.assertNotIn("secret", told)

    def test_which_board(self):
        two = [pb.boardio.console_port({"serial": c * 16}) for c in "AB"]
        with mock.patch.object(pb.boardio, "boards", return_value=[{"serial": "B" * 16}]):
            for ports in ([], two):
                with mock.patch.object(pb.glob, "glob", return_value=ports):
                    self.stops(2, "name one", pb.find_board, "")
            self.assertEqual(pb.find_board("b" * 16), ("B" * 16, two[1], {"serial": "B" * 16}))
            self.stops(2, "not a board serial", pb.find_board, "bench")

    def test_the_command_line(self):
        with mock.patch.object(pb, "files") as files, \
                mock.patch.object(pb.boardio, "boards", return_value=[]), \
                contextlib.redirect_stderr(io.StringIO()):
            for host in ("alice@h", "-x", "root@"):
                self.assertEqual(pb.main(["files", "--roots", self.roots, "--", host]), 2)
            files.assert_not_called()
            self.assertEqual(pb.main(["files", "--roots", self.roots, "--check", "root@h"]), 0)
            files.assert_called_once_with("h", self.roots, True, conf="", replace_roots=False)

    def test_a_shared_board_needs_its_slot(self):
        listed = {"name": "bench", "shared": True}
        with mock.patch.dict(os.environ):
            os.environ.pop("SOS_BOARD_WHO", None)
            self.stops(2, "slot", pb.check_slot, listed)
            os.environ["SOS_BOARD_WHO"] = "me"
            with mock.patch.object(pb.boardio, "slot_holder_check", return_value="held by you"):
                self.stops(2, "held by you", pb.check_slot, listed)
            with mock.patch.object(pb.boardio, "slot_holder_check", return_value=None):
                pb.check_slot(listed)
        pb.check_slot(None)


class Network(Case):
    KEY = "SHA256:" + "a" * 43

    def test_waits_for_an_address_and_a_key(self):
        answers = iter(["ip:    0.0.0.0", "", "ip:    10.0.0.7 (DHCP)", "host key:  x " + self.KEY])
        ch = types.SimpleNamespace(run=lambda line: next(answers))
        self.assertEqual(pb.wait_network(ch, lambda: 0, lambda s: None), ("10.0.0.7", self.KEY))
        now = iter([0, 1, pb.NETWORK_S + 1])
        ch = types.SimpleNamespace(run=lambda line: "wifi:  joining")
        self.stops(1, "joining", pb.wait_network, ch, lambda: next(now), lambda s: None)
        # A login's key in a log line isn't the host's.
        other = "SHA256:" + "b" * 43
        ch = types.SimpleNamespace(run=lambda line: "ip:    10.0.0.7" if line == "net" else
                                   f"sshd: alice ({other} laptop)\nhost key:  ssh-ed25519 {self.KEY}")
        self.assertEqual(pb.wait_network(ch)[1], self.KEY)

    def test_the_console_is_waited_for_but_a_password_isnt_repeated(self):
        results = [OSError(2, "gone"), pb.boardio.Error("timed out waiting for 'Password: ?$|x'"), None]
        opened = []

        def console(port, password):
            result = results[len(opened)]
            opened.append(password)
            if isinstance(result, OSError):
                raise result
            return types.SimpleNamespace(fd=os.dup(1), login=mock.Mock(side_effect=result),
                                         close=self.fail)
        pb.wait_console("p", "w", console, lambda: 0, lambda s: None)
        self.assertEqual(len(opened), 3)
        opened.clear()
        results[:] = [pb.boardio.Error("timed out waiting for 'sos'")]
        self.stops(1, "login failed", pb.wait_console, "p", "w", console, lambda: 0, lambda s: None)
        self.assertEqual(len(opened), 1)


class HostKey(Case):
    def setUp(self):
        super().setUp()
        self.keys = []
        for name in ("old", "new"):
            path = os.path.join(self.dir, name)
            subprocess.run(["ssh-keygen", "-q", "-t", "ed25519", "-N", "", "-C", "", "-f", path],
                           check=True)
            with open(path + ".pub", encoding="utf-8") as f:
                self.keys.append(f.read().strip())
        self.known = self.write("known hosts".replace(" ", "_"),
                                f"board {self.keys[0]}\nother {self.keys[0]}\n")
        self.cfg = {"hostname": "board", "port": "22", "userknownhostsfile": self.known}

    def go(self, shown, offered, answer):
        real = subprocess.run

        def fake(cmd, **kw):
            if cmd[0] == "ssh-keyscan":
                return subprocess.CompletedProcess(cmd, 0, f"# board\nboard {offered}\n", "")
            return real(cmd, **kw)
        with mock.patch.object(pb, "ssh_settings", return_value=self.cfg), \
                mock.patch.object(pb.subprocess, "run", fake):
            pb.trust_host_key("board", pb.key_fingerprint("board " + shown), lambda q: answer,
                              sleep=lambda s: None)

    def read(self):
        with open(self.known, encoding="utf-8") as f:
            return f.read()

    def test_the_consoles_key_replaces_the_old_one(self):
        old, new = self.keys
        self.go(new, new, "y")
        self.assertEqual(self.read(), f"other {old}\nboard {new}\n")

    def finds(self, name):
        p = subprocess.run(["ssh-keygen", "-F", name, "-f", self.known], capture_output=True, text=True)
        return [ln.split(" ", 1)[1] for ln in p.stdout.splitlines() if not ln.startswith("#")]

    def test_a_file_without_a_final_newline(self):
        old, new = self.keys
        self.write("known_hosts", f"github.com {old}")
        self.go(new, new, "y")
        self.assertEqual((self.finds("github.com"), self.finds("board")), ([old], [new]))

    def test_no_file_yet_and_another_port(self):
        new = self.keys[1]
        self.known = self.cfg["userknownhostsfile"] = os.path.join(self.dir, "new dir", "known")
        self.cfg["port"] = "2222"
        os.mkdir(os.path.dirname(self.known))
        self.write("new dir/known", "")
        self.go(new, new, "y")
        self.assertEqual(self.finds("[board]:2222"), [new])
        self.known = self.cfg["userknownhostsfile"] = os.path.join(self.dir, "none", "known")
        self.go(new, new, "y")
        self.assertEqual(self.finds("[board]:2222"), [new])

    def test_a_key_known_already_asks_nothing(self):
        with open(self.path_of("new.pub"), encoding="utf-8") as f:
            new = " ".join(f.read().split()[:2])
        with open(self.path_of("old.pub"), encoding="utf-8") as f:
            old = " ".join(f.read().split()[:2])
        self.cfg["userknownhostsfile"] = self.known
        for text, asks in ((f"board {new} a comment\n", False), (f"board {new}\nboard {old}\n", True),
                           (f"@revoked board {new}\n", True), (f"other {new}\n", True)):
            self.write("known_hosts", text)
            if asks:
                self.stops(1, "not changed", self.go, new, new, "n")
            else:
                self.go(new, new, "n")
            self.assertEqual(self.read(), text)

    def path_of(self, name):
        return os.path.join(self.dir, name)

    def test_what_stays_in_known_hosts(self):
        with open(os.path.join(self.dir, "old.pub"), encoding="utf-8") as f:
            key = " ".join(f.read().split()[:2])
        keep = "".join(f"{who} {key}\n" for who in ("@cert-authority *.lan", "@revoked *",
                                                     "@revoked b.lan", "*.lan", "b.la?"))
        os.unlink(self.known)
        pb.replace_known(self.known, "b.lan", b"b.lan new\n")
        self.assertEqual(self.read(), "b.lan new\n")
        for before, after in ((keep + f"b.lan {key}\n", keep), (f"b.lan {key}", ""), ("", ""),
                              (f"x {key}", f"x {key}\n")):
            self.write("known_hosts", before)
            pb.replace_known(self.known, "b.lan", b"b.lan new\n")
            self.assertEqual(self.read(), after + "b.lan new\n")
        with open(self.known, "wb") as f:
            f.write(f"b.lan {key} caf".encode() + b"\xe9\n")
        pb.replace_known(self.known, "b.lan", b"b.lan new\n")
        self.assertEqual(self.read(), "b.lan new\n")
        pb.replace_known("/dev/null", "b.lan", b"b.lan new\n")
        self.assertFalse(os.path.isfile("/dev/null"))

    def test_hashed_names_and_a_line_ssh_keygen_cant_read(self):
        old, new = self.keys
        subprocess.run(["ssh-keygen", "-H", "-f", self.known], check=True, capture_output=True)
        self.go(new, new, "y")
        self.assertEqual((self.finds("board"), self.finds("other")), ([new], [old]))
        self.cfg["userknownhostsfile"] = "none"
        self.stops(1, "UserKnownHostsFile", self.go, new, new, "y")
        stray = "x,10.0.0.1 10.0.0.1:22 SSH-2.0-picoSSH\n"      # ssh-keygen -R refuses this file
        before = f"other {old}\n{stray}board {old}\nlast {old}\nboard {old}\n"
        self.write("known_hosts", before)
        os.chmod(self.known, 0o644)
        self.cfg["userknownhostsfile"] = self.known
        self.go(new, new, "y")
        self.assertEqual(self.read(), f"other {old}\n{stray}last {old}\nboard {new}\n")
        self.assertEqual(os.stat(self.known).st_mode & 0o777, 0o644)
        with open(self.known + ".old", encoding="utf-8") as f:
            self.assertEqual(f.read(), before)
        self.assertEqual(sorted(os.listdir(self.dir)),
                         sorted(["known_hosts", "known_hosts.old", "new", "new.pub", "old", "old.pub",
                                 "roots.pem"]))

    def test_another_key_or_a_no_changes_nothing(self):
        old, new = self.keys
        before = self.read()
        self.stops(1, "Nothing trusted", self.go, new, old, "y")
        self.stops(1, "not changed", self.go, new, new, "")
        self.assertEqual(self.read(), before)


if __name__ == "__main__":
    unittest.main()
