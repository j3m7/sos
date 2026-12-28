#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
"""Set a board up from this checkout: its configuration, then the files its card needs.

    tools/board/provision-board.py all [--preset P] [--serial S] [--conf FILE] [--host H]
                                       [--resume]
    tools/board/provision-board.py files [--conf FILE | --roots FILE] [--check]
                                         [--replace-roots] <host>

`files` (`just provision-files <host>`) brings a running board's card up to date over SSH, as root:
the trusted roots (the provisioning file's roots_file, to /var/conf/tls/roots.pem), the manual
pages (tools/man-install.sh) and the time zones (tools/tz-install.sh). It compares SHA-256s first
and sends only what differs, so running it again changes nothing. --check only compares. When the
board approves another roots file than the one named (one `tls roots add` made there, say), its
roots are left as they are unless --replace-roots is given.

`all` (`just provision-all`) is for a board on USB. It
  1. checks the provisioning file has what the rest needs, before anything is written: a network,
     a key for root and the console password;
  2. runs `just provision`, which shows what it would write and asks;
  3. waits on the USB console for the board to join the network, and reads its address and SSH
     host key fingerprint there. Provisioning gives the board a new host key: the one the network
     offers is taken into known_hosts only if it is the one the console showed, and after a yes;
  4. does what `files` does.
With --resume it skips step 2: for a board already provisioned from this file, when a later step
failed. What to run is printed then.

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
import shlex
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
KEYSCAN_S = 60                      # and its name leads to it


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


def pages_date():
    """When a page last changed, for tools/man-bundle.sh's archive. Its own choice is the checked
    out commit's date, which would make every commit's archive another file."""
    p = subprocess.run(["git", "log", "-1", "--format=%ct", "HEAD", "--", "man/*.txt"], cwd=ROOT,
                       capture_output=True, text=True)
    return p.stdout.strip()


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


def card_advice(card, again):
    """What to do about a card that isn't this configuration's, from what `sd` said."""
    if "'sd adopt'" in card:                # FS_OWNERS_OTHER_WHY (src/fs/fs.h)
        todo = ("The card is another configuration's (provisioning makes a new one). As root on the "
                "board:\n  sd adopt     keeps the card's files, and shuts former users' doors\n"
                "  sd format    erases the card")
    elif "There is no valid ext4 volume" in card or "isn't one SOS makes" in card:
        # A new card, or one from elsewhere (src/fs/fs_ext4.c, REFUSED_FMT in src/files/sdcard.c).
        todo = ("The card isn't formatted for SOS. If it holds anything you need, copy it off on a "
                "computer\nfirst. Then as root on the board:\n  sd format    erases the card")
    elif "made before owners" in card:      # FS_OWNERS_NONE_WHY
        todo = ("The card has no owner on it, so it can't be adopted. Copy off what you need, then as "
                "root on the board:\n  sd format    erases the card")
    else:
        todo = ("The card can't be used now: what `sd` says above is why. A card this board encrypted "
                "before\nit was provisioned stays locked: only a computer with the data key shown at "
                "its format still\nreads it (docs/files.md, Recovery), and `sd format` erases it. For "
                "anything else, fix that\nfirst (a card put in, `sd mount`): don't format")
    return f"{card}\n\n{todo}\nthen: {again}"


def card_state(host, wanted, again, connect=boardio.Ssh):
    """The files of `wanted` that differ on the board's card. Stops if the card isn't usable."""
    card, sums = ask_board(host, ["sd", "sha256sum " + " ".join(wanted)], connect)
    if not re.search(r"^owners: +this configuration's \(adopted\)", card, re.M):
        raise Stop(card_advice(card, again), 3)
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
    m = re.search(r"^roots: +\S+ approved, (\d+) certificate", text, re.M)
    if not m:
        raise Stop(f"{text}\n\nThe roots file is in place, but the board doesn't use it: it was not "
                   "provisioned\nwith this file. As root on the board: tls roots approve")
    say(f"roots: approved, {m[1]} certificate(s)")


def approves_another(host, wanted, connect=boardio.Ssh):
    """Whether the board's pinned roots hash is another file's (it shows the first 8 bytes)."""
    text = ask_board(host, ["tls roots"], connect)[0]
    m = re.search(r"^pinned: +([0-9A-F:]+)", text, re.M)
    return bool(m) and not wanted.startswith(m[1].replace(":", "").lower())


def files(host, roots, check=False, connect=boardio.Ssh, conf="", replace_roots=False):
    if '"' in (roots or "") or "\n" in (roots or ""):
        raise Stop(f"{roots}: sftp can't take a name like that", 2)
    again = shlex.join(["tools/board/provision-board.py", "files",
                        *(["--conf", conf] if conf else ["--roots", roots] if roots else []),
                        *(["--replace-roots"] if replace_roots else []), host])
    kept = ""
    env = dict(os.environ)
    if not env.get("SOURCE_DATE_EPOCH") and (date := pages_date()):
        env["SOURCE_DATE_EPOCH"] = date
    with tempfile.TemporaryDirectory() as tmp:
        pages = os.path.join(tmp, "man.tgz")
        if run(["tools/man-bundle.sh", "--out", pages], env=env):
            raise Stop("couldn't build the manual pages' archive (above)")
        wanted = {PAGES: sha256(pages), ZONES: sha256(os.path.join(ROOT, "tz/zones.bundle"))}
    if roots and not replace_roots and approves_another(host, sha256(roots), connect):
        say(f"roots: the board approves another file than {roots} (roots added there?), so they are\n"
            "       left as they are; --replace-roots puts this file in their place")
        roots, kept = None, "; its roots are its own"
    elif roots:
        wanted[ROOTS] = sha256(roots)
    else:
        say("roots: no roots_file, so the board's own are left as they are")
    differ = card_state(host, wanted, again, connect)
    for p in wanted:
        say(f"{p}: {'differs or missing' if p in differ else 'current'}")
    if not check:
        if ROOTS in differ:
            send_roots(host, roots)
        if PAGES in differ and run(["tools/man-install.sh", f"root@{host}"], env=env):
            raise Stop("the manual pages weren't installed (above)")
        if ZONES in differ and run(["tools/tz-install.sh", f"root@{host}"]):
            raise Stop("the time zones weren't installed (above)")
        if differ:
            differ = card_state(host, wanted, again, connect)
    if differ:
        raise Stop("not this checkout's: " + ", ".join(differ))
    if roots:
        check_roots(host, connect)
    say(f"{host}: the card has this checkout's files{kept}")


# --- a board on USB ------------------------------------------------------------------------------

def find_board(serial):
    """The board's serial, console port and boards.conf entry (or None). The serial goes to
    `just provision` too, so that what is written and what is talked to are one board."""
    if not serial:
        ports = glob.glob(boardio.console_port({"serial": "*"}))
        found = re.search(r"Pico_([0-9A-F]{16})-", ports[0]) if len(ports) == 1 else None
        if not found:
            raise Stop(f"{len(ports)} boards with a console on USB: name one with its serial "
                       "(just show-connected-boards)", 2)
        serial = found[1]
    serial = serial.upper()
    if not re.fullmatch("[0-9A-F]{16}", serial):
        raise Stop(f"not a board serial (16 hex digits): {serial}", 2)
    listed = next((b for b in boardio.boards() if serial == b["serial"]), None)
    return serial, boardio.console_port({"serial": serial}), listed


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
    """The console, logged in. Waits for the port and for the first prompt, which a first boot
    may be slow to show; a password that was sent and refused isn't tried again."""
    end = clock() + CONSOLE_S
    while True:
        ch = None
        try:
            ch = console(port, password)
            ch.login()
            return ch
        except (boardio.Error, OSError) as e:
            if ch:
                os.close(ch.fd)             # not close(): its "logout" would answer "Password:"
            unanswered = isinstance(e, OSError) or "waiting for 'Password" in str(e)
            if not unanswered or clock() >= end:
                raise Stop(f"the console login failed: {port}: {e}")
            sleep(1)


def wait_network(ch, clock=time.monotonic, sleep=time.sleep):
    """The board's address and host key fingerprint, as its console shows them."""
    end = clock() + NETWORK_S
    while True:
        net, ssh = ch.run("net"), ch.run("ssh")
        ip = re.search(r"^ip: +(\d+\.\d+\.\d+\.\d+)", net, re.M)
        key = re.search(r"^host key: +\S+ (" + FINGERPRINT.pattern + ")", ssh, re.M)
        if ip and ip[1] != "0.0.0.0" and key:
            return ip[1], key[1]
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


def known_hosts_file(cfg):
    """The file ssh adds keys to: the first of userknownhostsfile, which `ssh -G` prints with
    nothing around a name that has spaces."""
    value = cfg.get("userknownhostsfile", "~/.ssh/known_hosts")
    if value == "none":
        raise Stop("ssh is set to keep no known_hosts (UserKnownHostsFile none): nothing to add to")
    names = value.split()
    if not os.path.exists(os.path.expanduser(value)) and all(n[0] in "/~" for n in names):
        value = names[0]
    path = os.path.expanduser(value)
    if not os.path.isabs(path):
        raise Stop(f"can't tell which known_hosts ssh uses: {value}")
    return path


def replace_known(known, name, line):
    """`line` in place of the file's lines for `name`, the old file kept as <known>.old. ssh-keygen
    finds them (hashed names too), but its -R isn't used: it refuses a file with any line it can't
    read, which ssh itself passes over. Lines that speak for more than this host stay: @revoked,
    @cert-authority and names with wildcards."""
    known = os.path.realpath(known)
    if os.path.exists(known) and not os.path.isfile(known):
        return                              # /dev/null: ssh keeps no keys
    old, found = b"", ""
    os.makedirs(os.path.dirname(known), mode=0o700, exist_ok=True)
    if os.path.exists(known):
        with open(known, "rb") as f:
            old = f.read()
        with tempfile.NamedTemporaryFile() as copy:     # the numbers are for the bytes read here
            copy.write(old)
            copy.flush()
            p = subprocess.run(["ssh-keygen", "-F", name, "-f", copy.name], capture_output=True,
                               text=True, errors="replace")
        if p.returncode not in (0, 1):      # 1: not found
            raise Stop(f"ssh-keygen couldn't search {known}: {p.stderr.strip()}")
        found = p.stdout
    drop = {int(n) for n in re.findall(r"^# Host .* found: line (\d+) *$", found, re.M)}
    lines = [ln for n, ln in enumerate(old.split(b"\n"), 1)
             if n not in drop or re.match(rb"\s*(@|[^\s]*[*?])", ln)]
    if not lines or lines[-1]:              # no newline after the last: ours would join it
        lines.append(b"")
    if old:
        with open(os.open(known + ".old", os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600), "wb") as f:
            f.write(old)
            f.flush()
            os.fsync(f.fileno())
    fd, tmp = tempfile.mkstemp(dir=os.path.dirname(known), prefix=".known_hosts.")
    try:
        with open(fd, "wb") as f:           # made 0600
            f.write(b"\n".join(lines) + line)
            f.flush()
            os.fsync(f.fileno())
        if old:
            os.chmod(tmp, os.stat(known).st_mode & 0o777)
        os.replace(tmp, known)
    except OSError:
        os.unlink(tmp)
        raise


def trust_host_key(host, fingerprint, ask=input, clock=time.monotonic, sleep=time.sleep):
    """known_hosts gets the key `host` offers, only if it is the console's, and after a yes."""
    cfg = ssh_settings(host)
    known = known_hosts_file(cfg)
    name, port = cfg["hostname"], cfg.get("port", "22")
    end = clock() + KEYSCAN_S
    while True:                             # a name may take a while to lead to the board again
        p = subprocess.run(["ssh-keyscan", "-T", "10", "-p", port, "-t", "ed25519", name],
                           capture_output=True, text=True)
        offered = [ln for ln in p.stdout.splitlines() if ln and not ln.startswith("#")]
        if offered:
            break
        if clock() >= end:
            raise Stop(f"{name} port {port} offers no SSH host key: {p.stderr.strip()[-200:]}")
        sleep(5)
    if key_fingerprint(offered[0]) != fingerprint:
        raise Stop(f"{name} offers another host key than the board's console shows\n"
                   f"  console: {fingerprint}\n  {name}: {key_fingerprint(offered[0])}\n"
                   "Another machine has that address, or the name is another board's. Nothing trusted.")
    as_known = cfg.get("hostkeyalias") or (name if port == "22" else f"[{name}]:{port}")
    say(f"{as_known} offers the host key the board's console shows: {fingerprint}")
    p = subprocess.run(["ssh-keygen", "-F", as_known, "-f", known], capture_output=True, text=True,
                       errors="replace")
    has = [ln.split()[1:3] for ln in p.stdout.splitlines() if ln.strip() and ln[0] != "#"]
    if has and all(key == offered[0].split()[1:3] for key in has):
        say(f"{known} has it already")
        return
    answer = ask(f"Replace what {known} has for {as_known} with it? [y/N] ")
    if answer.strip().lower() not in ("y", "yes"):
        raise Stop("known_hosts not changed, and ssh needs the board's key there")
    replace_known(known, as_known, f"{as_known} {offered[0].split(' ', 1)[1]}\n".encode())


def everything(args):
    path = os.path.abspath(args.conf)
    conf = read_conf(path)
    check_conf(conf, path)
    roots = roots_path(conf, path)
    if roots:
        sha256(roots)                       # readable, before anything is written
    serial, port, listed = find_board(args.serial)
    check_slot(listed)
    if not args.resume and run(["just", "provision", args.preset, serial, path]):
        raise Stop("not provisioned (above)")
    resume = shlex.join(["tools/board/provision-board.py", "all", "--resume", "--serial", serial,
                         "--conf", path, *(["--host", args.host] if args.host else [])])
    try:
        host = join(args, conf, port, listed)
    except (Stop, OSError, KeyboardInterrupt, EOFError) as e:
        why = str(e) or "stopped"
        raise Stop(f"{why}\n\nThe configuration is on the board. To go on from here, without writing it "
                   f"again:\n  {resume}", getattr(e, "status", 1))
    try:
        files(host, roots, conf=path)
    except Stop as e:
        if e.status == 3:                   # the card's advice ends with what to run
            raise
        raise Stop(f"{e}\n\nThe configuration is on the board and ssh reaches it. To send the files "
                   f"again:\n  " + shlex.join(["tools/board/provision-board.py", "files", "--conf",
                                              path, host]), e.status)


def join(args, conf, port, listed):
    """The provisioned board on the network and in known_hosts: the host to reach it by."""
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
    return host


def main(argv):
    p = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    sub = p.add_subparsers(dest="what", required=True)
    default = os.environ.get("SOS_PROVISION_FILE") or os.path.join(ROOT, "provision.conf")
    a = sub.add_parser("all", help="a board on USB: configuration, then files")
    a.add_argument("--preset", default="debug")
    a.add_argument("--serial", default=os.environ.get("SOS_FLASH_SERIAL", ""))
    a.add_argument("--conf", default=default)
    a.add_argument("--host", default="")
    a.add_argument("--resume", action="store_true")
    f = sub.add_parser("files", help="a running board: the card's files")
    f.add_argument("--conf", default="")
    f.add_argument("--roots", default="")
    f.add_argument("--check", action="store_true")
    f.add_argument("--replace-roots", action="store_true")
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
            if not args.check:              # comparing disturbs nobody's test
                check_slot(next((b for b in boardio.boards() if b["host"] == host), None))
            files(host, os.path.abspath(roots) if roots else None, args.check,
                  conf="" if args.roots else path, replace_roots=args.replace_roots)
    except Stop as e:
        print(f"provision-board: {e}", file=sys.stderr)
        return e.status
    except (RuntimeError, OSError) as e:
        print(f"provision-board: {e}", file=sys.stderr)
        return 1
    except (KeyboardInterrupt, EOFError):
        print("\nprovision-board: stopped", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
