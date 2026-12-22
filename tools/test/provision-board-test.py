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
OTHER = "card: x\nowners: not adopted, root's alone, nothing runs from it: another configuration's"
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
                    ("approved, 22 certificate(s)" if good else "none approved"))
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
        for card in (OTHER, "no card", "card: locked"):
            b = Board(card)
            text = self.stops(3, "sd adopt", self.go, b, self.roots)
            self.assertIn("sd format", text)
            self.assertEqual(b.ran, [])

    def test_roots_the_board_wasnt_provisioned_with(self):
        self.stops(1, "tls roots approve", self.go, Board(pinned="0" * 64), self.roots)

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
            pb.trust_host_key("board", pb.key_fingerprint("board " + shown), lambda q: answer)

    def read(self):
        with open(self.known, encoding="utf-8") as f:
            return f.read()

    def test_the_consoles_key_replaces_the_old_one(self):
        old, new = self.keys
        self.go(new, new, "y")
        self.assertEqual(self.read(), f"other {old}\nboard {new}\n")

    def test_another_key_or_a_no_changes_nothing(self):
        old, new = self.keys
        before = self.read()
        self.stops(1, "Nothing trusted", self.go, new, old, "y")
        self.stops(1, "not changed", self.go, new, new, "")
        self.assertEqual(self.read(), before)


if __name__ == "__main__":
    unittest.main()
