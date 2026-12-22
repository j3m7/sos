#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
"""Set a board up from this checkout: its configuration, then the files its card needs.

    tools/board/provision-board.py all [--preset P] [--serial S] [--conf FILE] [--host H]
    tools/board/provision-board.py files [--conf FILE | --roots FILE] [--check] <host>

`files` (`just provision-files <host>`) brings a running board's card up to date over SSH, as root:
the trusted roots (the provisioning file's roots_file, to /var/conf/tls/roots.pem), the manual
pages (tools/man-install.sh) and the time zones (tools/tz-install.sh). It compares SHA-256s first
and sends only what differs, so running it again changes nothing. --check only compares.

`all` (`just provision-all`) is for a board on USB. It
  1. checks the provisioning file has what the rest needs, before anything is written: a network,
     a key for root and the console password;
  2. runs `just provision`, which shows what it would write and asks;
  3. waits on the USB console for the board to join the network, and reads its address and SSH
     host key fingerprint there. Provisioning gives the board a new host key: the one the network
     offers is taken into known_hosts only if it is the one the console showed, and after a yes;
  4. does what `files` does.

Neither formats or adopts a card: a card that isn't this configuration's stops the run, with what
to do. After `all` that is every card used before, since provisioning makes the board a new owner.
Then `files` finishes the work.

Exit status: 0 everything is in place, 1 something isn't or a step failed, 2 usage or a check
before the start, 3 the card needs you.
"""

import argparse
import glob
import hashlib
import os
import re
import subprocess
import sys
import tempfile
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import boardio  # noqa: E402

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
ROOTS, PAGES, ZONES = "/var/conf/tls/roots.pem", "/sys/man.tgz", "/sys/tz/zones.bundle"
FINGERPRINT = re.compile(r"SHA256:[A-Za-z0-9+/]{43}")
CONSOLE_S = 60                      # the board is back on USB after the load
NETWORK_S = 120                     # and on the network


class Stop(Exception):
    """Ends the run: what to print, and the exit status."""

    def __init__(self, text, status=1):
        super().__init__(text)
        self.status = status


def say(text):
    print(text, flush=True)


# --- the provisioning file -----------------------------------------------------------------------

def read_conf(path):
    """The file's (name, value) lines, split as tools/host/mkconfig.c does."""
    try:
        with open(path, encoding="utf-8") as f:
            lines = f.read().split("\n")
    except (OSError, UnicodeDecodeError) as e:
        raise Stop(f"{path}: {e}", 2)
    out = []
    for line in lines:
        line = line.strip(" \t\r")
        if line and not line.startswith("#") and "=" in line:
            name, value = line.split("=", 1)
            out.append((name.strip(" \t\r"), value.strip(" \t\r")))
    return out


def values(conf, name):
    return [v for n, v in conf if n == name]


def roots_path(conf, path):
    """roots_file as mkconfig finds it: a relative one is beside the provisioning file."""
    named = values(conf, "roots_file")
    return os.path.join(os.path.dirname(path), named[-1]) if named else None


def check_conf(conf, path):
    """What `all` needs from the file after the board restarts, said before it is written."""
    missing = []
    if not any(values(conf, "wifi_ssid")):
        missing.append("a wifi_ssid: the files go over the network")
    if not any("root" in v.split(None, 1)[0].split(",") for v in values(conf, "ssh_key") if v):
        missing.append("an ssh_key line for root: the files are root's to install")
    if not values(conf, "console_password"):
        missing.append("a console_password: without one the board asks for a new password on its "
                       "console, and nothing else can be done there")
    if missing:
        raise Stop(f"{path} needs\n  " + "\n  ".join(missing), 2)


# --- the card's files ----------------------------------------------------------------------------

def sha256(path):
    try:
        with open(path, "rb") as f:
            return hashlib.sha256(f.read()).hexdigest()
    except OSError as e:
        raise Stop(f"{path}: {e.strerror}", 2)


def ask_board(host, lines, connect=boardio.Ssh):
    """Each line's output, from one root login."""
    ch = connect(host, "root")
    try:
        ch.login()
        return [boardio.clean(ch.run(line, 60)) for line in lines]
    except (boardio.Error, OSError) as e:
        raise Stop(f"{host}: {e}")
    finally:
        ch.close()


def board_hashes(text):
    """`sha256sum`'s lines as {path: hash}; a file it couldn't read isn't there."""
    return {m[2]: m[1] for m in re.finditer(r"^([0-9a-f]{64})  (/\S+)$", text, re.M)}


def card_state(host, wanted, connect=boardio.Ssh):
    """The files of `wanted` that differ on the board's card. Stops if the card isn't usable."""
    card, sums = ask_board(host, ["sd", "sha256sum " + " ".join(wanted)], connect)
    if not re.search(r"^owners: +this configuration's \(adopted\)", card, re.M):
        raise Stop(f"{card}\n\nThe card isn't ready for this configuration. As root on the board:\n"
                   "  sd adopt     keeps a plain card's files, and shuts former users' doors\n"
                   "  sd format    erases it (a new card, or an encrypted one that is locked)\n"
                   f"then: just provision-files {host}", 3)
    have = board_hashes(sums)
    return [p for p in wanted if have.get(p) != wanted[p]]


def run(cmd, **kw):
    return subprocess.run(cmd, cwd=ROOT, **kw).returncode


def send_roots(host, path):
    """Beside the file and renamed into place, so a copy cut short is never the roots file."""
    batch = (f'put "{path}" {ROOTS}.part\n-rm {ROOTS}\nrename {ROOTS}.part {ROOTS}\n')
    if run(["sftp", "-b", "-", f"root@{host}"], input=batch, text=True):
        raise Stop(f"{host}: couldn't put the roots in {ROOTS}")


def check_roots(host, connect=boardio.Ssh):
    text = ask_board(host, ["tls roots"], connect)[0]
    m = re.search(r"^sd: +\S+ approved, (\d+) certificate", text, re.M)
    if not m:
        raise Stop(f"{text}\n\nThe roots file is in place, but the board doesn't use it: it was not "
                   "provisioned\nwith this file. As root on the board: tls roots approve")
    say(f"roots: approved, {m[1]} certificate(s)")


def files(host, roots, check=False, connect=boardio.Ssh):
    if '"' in (roots or "") or "\n" in (roots or ""):
        raise Stop(f"{roots}: sftp can't take a name like that", 2)
    with tempfile.TemporaryDirectory() as tmp:
        pages = os.path.join(tmp, "man.tgz")
        if run(["tools/man-bundle.sh", "--out", pages]):
            raise Stop("couldn't build the manual pages' archive (above)")
        wanted = {PAGES: sha256(pages), ZONES: sha256(os.path.join(ROOT, "tz/zones.bundle"))}
    if roots:
        wanted[ROOTS] = sha256(roots)
    else:
        say("roots: no roots_file, so the board's own are left as they are")
    differ = card_state(host, wanted, connect)
    for p in wanted:
        say(f"{p}: {'differs or missing' if p in differ else 'current'}")
    if not check:
        if ROOTS in differ:
            send_roots(host, roots)
        if PAGES in differ and run(["tools/man-install.sh", f"root@{host}"]):
            raise Stop("the manual pages weren't installed (above)")
        if ZONES in differ and run(["tools/tz-install.sh", f"root@{host}"]):
            raise Stop("the time zones weren't installed (above)")
        if differ:
            differ = card_state(host, wanted, connect)
    if differ:
        raise Stop("not this checkout's: " + ", ".join(differ))
    if roots:
        check_roots(host, connect)
    say(f"{host}: the card has this checkout's files")


# --- a board on USB ------------------------------------------------------------------------------

def find_board(serial):
    """The board's console port and its boards.conf entry (or None)."""
    listed = None
    if serial:
        listed = next((b for b in boardio.boards() if serial.upper() == b["serial"]), None)
        return boardio.console_port({"serial": serial.upper()}), listed
    ports = glob.glob(boardio.console_port({"serial": "*"}))
    if len(ports) != 1:
        raise Stop(f"{len(ports)} boards with a console on USB: name one with its serial "
                   "(just show-connected-boards)", 2)
    found = re.search(r"Pico_([0-9A-F]{16})-", ports[0])
    if found:
        listed = next((b for b in boardio.boards() if found[1] == b["serial"]), None)
    return ports[0], listed


def check_slot(listed):
    """A shared board's slot is held for the whole run: provision.sh's own take ends with it."""
    if not listed or not listed["shared"]:
        return
    who = os.environ.get("SOS_BOARD_WHO")
    if not who:
        raise Stop(f"{listed['name']} is shared: take its slot (tools/board/lock.sh take) and set "
                   "SOS_BOARD_WHO to the name you took it under", 2)
    why = boardio.slot_holder_check(who, listed["name"])
    if why:
        raise Stop(why, 2)


def wait_console(port, password, console=boardio.Console, clock=time.monotonic, sleep=time.sleep):
    """The console, logged in. Waits for the port; a refused login isn't tried again."""
    end = clock() + CONSOLE_S
    while True:
        try:
            ch = console(port, password)
            break
        except OSError as e:
            if clock() >= end:
                raise Stop(f"the board didn't come back on USB: {port}: {e.strerror}")
            sleep(1)
    try:
        ch.login()
    except (boardio.Error, OSError) as e:
        ch.close()
        raise Stop(f"the console login failed: {e}")
    return ch


def wait_network(ch, clock=time.monotonic, sleep=time.sleep):
    """The board's address and host key fingerprint, as its console shows them."""
    end = clock() + NETWORK_S
    while True:
        net, ssh = ch.run("net"), ch.run("ssh")
        ip = re.search(r"^ip: +(\d+\.\d+\.\d+\.\d+)", net, re.M)
        key = FINGERPRINT.search(ssh)
        if ip and ip[1] != "0.0.0.0" and key:
            return ip[1], key[0]
        if clock() >= end:
            raise Stop(f"the board isn't on the network after {NETWORK_S} s:\n{net}\n{ssh}")
        sleep(3)


def ssh_settings(host):
    p = subprocess.run(["ssh", "-G", f"root@{host}"], capture_output=True, text=True)
    if p.returncode:
        raise Stop(f"ssh -G {host}: {p.stderr.strip()}")
    return dict(line.split(" ", 1) for line in p.stdout.splitlines() if " " in line)


def key_fingerprint(line):
    """A known_hosts line's fingerprint, as `ssh-keygen -l` prints it."""
    p = subprocess.run(["ssh-keygen", "-lf", "-"], input=line, capture_output=True, text=True)
    found = FINGERPRINT.search(p.stdout)
    return found[0] if found else None


def trust_host_key(host, fingerprint, ask=input):
    """known_hosts gets the key `host` offers, only if it is the console's, and after a yes."""
    cfg = ssh_settings(host)
    name, port = cfg["hostname"], cfg.get("port", "22")
    p = subprocess.run(["ssh-keyscan", "-T", "10", "-p", port, "-t", "ed25519", name],
                       capture_output=True, text=True)
    offered = [ln for ln in p.stdout.splitlines() if ln and not ln.startswith("#")]
    if not offered:
        raise Stop(f"{name} port {port} offers no SSH host key: {p.stderr.strip()[-200:]}")
    if key_fingerprint(offered[0]) != fingerprint:
        raise Stop(f"{name} offers another host key than the board's console shows\n"
                   f"  console: {fingerprint}\n  {name}: {key_fingerprint(offered[0])}\n"
                   "Another machine has that address, or the name is another board's. Nothing trusted.")
    known = os.path.expanduser(cfg.get("userknownhostsfile", "~/.ssh/known_hosts").split()[0])
    as_known = cfg.get("hostkeyalias") or (name if port == "22" else f"[{name}]:{port}")
    say(f"{as_known} offers the host key the board's console shows: {fingerprint}")
    answer = ask(f"Replace what {known} has for {as_known} with it? [y/N] ")
    if answer.strip().lower() not in ("y", "yes"):
        raise Stop("known_hosts not changed, so ssh won't connect. The configuration is on the "
                   f"board; next: just provision-files {host}")
    if os.path.exists(known):
        subprocess.run(["ssh-keygen", "-R", as_known, "-f", known], check=True,
                       capture_output=True)
    os.makedirs(os.path.dirname(known) or ".", mode=0o700, exist_ok=True)
    with open(known, "a", encoding="utf-8") as f:
        f.write(f"{as_known} {offered[0].split(' ', 1)[1]}\n")


def everything(args):
    path = os.path.abspath(args.conf)
    conf = read_conf(path)
    check_conf(conf, path)
    roots = roots_path(conf, path)
    if roots:
        sha256(roots)                       # readable, before anything is written
    port, listed = find_board(args.serial)
    check_slot(listed)
    if run(["just", "provision", args.preset, args.serial or "", path]):
        raise Stop("not provisioned (above)")
    say("waiting for the board on USB, then on the network")
    # The file's own password: it is the one the board has now.
    ch = wait_console(port, values(conf, "console_password")[-1])
    try:
        ip, fingerprint = wait_network(ch)
    except (boardio.Error, OSError) as e:
        raise Stop(f"the console stopped answering: {e}")
    finally:
        ch.close()
    host = args.host or (listed or {}).get("host") or ip
    say(f"the board is at {ip}" + (f", reached as {host}" if host != ip else ""))
    trust_host_key(host, fingerprint)
    files(host, roots)


def main(argv):
    p = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    sub = p.add_subparsers(dest="what", required=True)
    default = os.environ.get("SOS_PROVISION_FILE") or os.path.join(ROOT, "provision.conf")
    a = sub.add_parser("all", help="a board on USB: configuration, then files")
    a.add_argument("--preset", default="debug")
    a.add_argument("--serial", default=os.environ.get("SOS_FLASH_SERIAL", ""))
    a.add_argument("--conf", default=default)
    a.add_argument("--host", default="")
    f = sub.add_parser("files", help="a running board: the card's files")
    f.add_argument("--conf", default="")
    f.add_argument("--roots", default="")
    f.add_argument("--check", action="store_true")
    f.add_argument("host")
    args = p.parse_args(argv)
    try:
        if args.what == "all":
            everything(args)
        else:
            host = args.host.removeprefix("root@")
            if not host or "@" in host or host.startswith("-"):
                raise Stop("files: the host alone, or root@<host>: only root may install them", 2)
            conf = args.conf or ("" if args.roots or not os.path.exists(default) else default)
            path = os.path.abspath(conf) if conf else ""
            roots = args.roots or (roots_path(read_conf(path), path) if path else None)
            files(host, os.path.abspath(roots) if roots else None, args.check)
    except Stop as e:
        print(f"provision-board: {e}", file=sys.stderr)
        return e.status
    except (RuntimeError, subprocess.CalledProcessError) as e:
        print(f"provision-board: {e}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
