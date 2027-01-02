#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
"""Makes the apps' packages, signs them, and writes the index of a repository (docs/design/packages.md).

    apps/pack.py [--key <file>] [--out <directory>] [<app>...]

Each app's PKG.in says what its package is. The first lines are PKG's own (name, version, about, needs, board); then
    files: <pattern>...       of the app's directory, into apps/<name>/; its bin/, tab/, man/ and include/ go there too,
                              as they are (tab/<program>: what Tab offers after that program's name)
    not: <pattern>...         left out: what is for a workstation only
    bin: <name> <file>        a program built before (sdk/README.md), from the repository's top; or up to five: bin: <name> <file> <name> <file> ...
    lib: <name> <file>        a shared library built before, for /var/lib (shared-code.md §11), and with a second pair what -l reads for
                              it, as libz.so. A package has one exactly when its
                              name begins with "lib": so a need says that root has to install it
    include: <directory>      all of it, built too, for /var/include. What git has in the app's own include/ goes there without this line
    sys-man: <directory>      the pages of SOS's own manual that git has there, for /sys/man: root alone installs such a package. index.txt
                              isn't one: docs/commands.md is made by it
    build-needs: <needs>      what has to be installed to build it on a board, as `needs` has it: 'pkg build' reads it, PKG hasn't it
    tree: <directory>         all of it, built too, into apps/<name>/
    source: <path>...         packed beside the package as <name>-<version>-source.tgz, to build the program from;
                              <path>=<place>: at another place there (. is its top); a path that ends in / is made
                              by the build, and all of it is taken
    source-with: <app>        the rest of its source is in that app's source package, which has to be there too
A source package has a README.md at its top; a line is added there with its name, and the other source package's.
Of the rest only what git has is taken: a file of yours that lies there stays out.

With no app named, all of them; one whose program isn't built is then left out, and said.
--key: the key that signs, an Ed25519 one of ssh-keygen's: the private key, or the public one if the agent has the
other half; <file>.pub has to be there. Every file taken must be committed then (--uncommitted: it needn't be).
Without a key the packages aren't signed. --out: apps/out if not given; the index there lists the newest
package of each name. A package that is there already is kept as it is: the same version with other contents is
refused, as it may have been installed (raise the version)."""

import argparse
import base64
import fnmatch
import gzip
import hashlib
import io
import os
import re
import subprocess
import sys
import tarfile
import tempfile

TOP = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OWN = ("name", "version", "about", "needs", "board")
ALL = OWN + ("files", "not", "bin", "lib", "include", "sys-man", "build-needs", "tree", "source", "source-with")
NAMESPACE = "sos-package"
DATE = 1766620800           # every entry's: the same contents give the same archive


class Bad(Exception):
    pass


class NotBuilt(Exception):
    pass


def version_ok(text):
    return re.fullmatch(r"(0|[1-9]\d*)(\.(0|[1-9]\d*)){0,2}", text, re.A) and all(int(n) < 65536 for n in text.split("."))


def recipe(app):
    path = os.path.join(TOP, "apps", app, "PKG.in")
    try:
        with open(path, encoding="utf-8") as f:
            lines = f.read().splitlines()
    except OSError as e:
        raise Bad(f"{path}: {e.strerror}") from e
    r = {}
    if not re.fullmatch(r"[a-z][a-z0-9-]{0,31}", app):
        raise Bad(f"{app}: not a name a package can have")
    for n, line in enumerate(lines, 1):
        key, colon, value = line.partition(": ")
        if not colon or key not in ALL or key in r or not value.strip():
            raise Bad(f"{path}:{n}: bad line")
        r[key] = value
    if r.get("name") != app or not version_ok(r.get("version", "")):
        raise Bad(f"{path}: its name isn't the directory's, or its version isn't one")
    # What apps/base/pkg/pkgfile.c refuses: one such block in the index and boards refuse all of it.
    if len(r.get("about", "").encode()) > 80 or re.search(r"[\x00-\x1f\x7f]", "".join(r[k] for k in OWN if k in r)):
        raise Bad(f"{path}: about has over 80 bytes, or a line a control character")
    for kind in ("needs", "build-needs"):
        needs = r[kind].split(", ") if kind in r else []
        if len(needs) > 8 or len({n.split(" ")[0] for n in needs}) < len(needs) or any(
                not re.fullmatch(r"[a-z][a-z0-9-]{0,31}( >= .+)?", n) or n.split(" ")[0] == app
                or " >= " in n and not version_ok(n.split(" >= ")[1]) for n in needs):
            raise Bad(f"{path}: bad {kind}")
    if "source-with" in r and ("source" not in r or r["source-with"] == app):
        raise Bad(f"{path}: bad source-with")
    for kind, most in (("bin", 5), ("lib", 2)):
        words = r.get(kind, "").split()
        names = words[::2]
        if len(words) % 2 or len(names) > most or len(set(names)) < len(names):
            raise Bad(f"{path}: bad {kind}")
    if r.get("board", "psram") != "psram":
        raise Bad(f"{path}: unknown board")
    return r


def read(path):
    with open(path, "rb") as f:
        return f.read()


def under(directory):
    for at, dirs, names in os.walk(directory):
        dirs.sort()
        for name in sorted(names):
            full = os.path.join(at, name)
            yield os.path.relpath(full, directory), full


def git(*args):
    p = subprocess.run(["git", "-C", TOP, *args], check=False, capture_output=True)
    if p.returncode != 0:
        raise Bad("git: " + p.stderr.decode().strip())
    return [n.decode() for n in p.stdout.split(b"\0") if n]


def tracked(path):
    """The files git has there, from the repository's top. Never one that was only left lying."""
    names = git("ls-files", "-z", "--", path)
    if not names:
        raise Bad(f"git has nothing at {path}")
    return sorted(n for n in names if os.path.isfile(os.path.join(TOP, n)))


def source_paths(r):
    """Its source's paths, each with its place in the source package."""
    for what in r.get("source", "").split():
        path, _, place = what.partition("=")
        yield path, place or path


def committed_paths(r):
    """What git has of its source, the part in another app's source package too."""
    also = recipe(r["source-with"]) if "source-with" in r else {}
    return [path for path, _ in [*source_paths(r), *source_paths(also)] if path[-1] != "/"]


def source_name(r):
    return f"{r['name']}-{r['version']}-source"


def source_files(r, made=True):
    """The files of its source package: where each is there, under its top, and its bytes. made=False: without
    what the build makes (the paths that end in /)."""
    entries = {}
    for path, place in source_paths(r):
        if path[-1] == "/" and not made:
            continue
        names = [path + rel for rel, _ in under(os.path.join(TOP, path))] if path[-1] == "/" else tracked(path)
        if not names:
            raise NotBuilt(f"{path} isn't made")
        for n in names:
            rel = os.path.relpath(n, path)
            to = os.path.normpath(os.path.join(place, "" if rel == "." else rel))
            if to in entries:
                raise Bad(f"{source_name(r)}: two files for {to}")
            entries[to] = read(os.path.join(TOP, n))
    return entries


def source_entries(r):
    """Every file of its source package: its path there, and its bytes."""
    top = source_name(r)
    entries = {f"{top}/{to}": data for to, data in source_files(r).items()}
    readme = f"{top}/README.md"
    if readme not in entries:
        raise Bad(f"{top}: no README.md at its top")
    line = f"\nThis is {top}."
    if "source-with" in r:
        line += f" The rest of its source is in {source_name(recipe(r['source-with']))}.tgz, published beside it."
    entries[readme] += line.encode() + b"\n"
    tell_nothing(top, entries.items())
    return list(entries.items())


def check_with(r, out):
    """The other app's source package, there and with what this program was built from."""
    other = recipe(r["source-with"])
    path = os.path.join(out, source_name(other) + ".tgz")
    if not os.path.exists(path):
        raise Bad(f"{r['name']}: {path} has the rest of its source and isn't there: pack {other['name']} first")
    if gzip.decompress(read(path)) != gzip.decompress(tgz(source_entries(other))):
        raise Bad(f"{r['name']}: {path} isn't the source it was built from: raise the version in "
                  f"apps/{other['name']}/PKG.in, or, if nobody has it yet, remove it")


def leans(app):
    """Whether its source is partly in another app's source package, which is then made before it."""
    try:
        return "source-with" in recipe(app)
    except Bad:
        return False                    # pack() says what is wrong with it


def own_files(app, r):
    """The package's files that are taken from the app's directory: its path there, and its bytes."""
    here = [(os.path.relpath(n, f"apps/{app}"), os.path.join(TOP, n)) for n in tracked(f"apps/{app}")]
    got = {}
    left_out = r.get("not", "").split()
    for pattern in left_out + r.get("files", "").split():
        if not any(fnmatch.fnmatchcase(rel, pattern) for rel, _ in here):
            raise Bad(f"{app}: PKG.in: nothing is called {pattern}")
    for rel, full in here:
        parts = rel.split(os.sep)
        # fnmatch's * passes a '/', so the directories are compared too.
        if any(fnmatch.fnmatchcase(rel, p) and p.count("/") == rel.count("/") for p in r.get("files", "").split()):
            if rel not in left_out:
                got[f"apps/{app}/{rel}"] = read(full)
        elif len(parts) == 2 and parts[0] in ("bin", "tab", "man") or len(parts) > 1 and parts[0] == "include" and not any(x.startswith(".") for x in parts):
            got[rel] = read(full)
    return got


def numbers(version):
    return tuple(map(int, version.split("."))) if version else (0,)


# Our shared libraries, each with the list of what it offers. All use the C library.
OFFERS = {"libc": "sdk/libc/offers.txt", "libcompress": "sdk/compress/offers.txt", "libscreen": "sdk/view/offers.txt"}


def offered_since(package, program):
    """The newest version, in the list of what this library offers, of the names in this program."""
    lines = [line.split() for line in read(os.path.join(TOP, OFFERS[package])).decode().splitlines() if line[:1] != "#"]
    return max((numbers(since) for name, since in lines if b"\0" + name.encode() + b"\0" in program), default=(0,))


def contents(app, r):
    """Every file of the package but PKG and PKG.sig: its path there, and its bytes."""
    got = own_files(app, r)
    if ("lib" in r) != r["name"].startswith("lib"):
        raise Bad(f"{app}: a package's name begins with 'lib' exactly when it has a shared library")
    for kind in ("bin", "lib"):
        if kind not in r:
            continue
        words = r[kind].split()
        for name, path in zip(words[::2], words[1::2]):
            if not os.path.exists(os.path.join(TOP, path)):
                raise NotBuilt(f"{path} isn't built")
            built = os.path.getmtime(os.path.join(TOP, path))
            for what in committed_paths(r):
                for n in tracked(what):
                    if n.endswith((".c", ".h", ".S", ".sh", ".patch")) and os.path.getmtime(os.path.join(TOP, n)) > built:
                        raise NotBuilt(f"{path} is older than {n}: build it again")
            got[f"{kind}/{name}"] = read(os.path.join(TOP, path))
            # a shared library that the program names, libfoo.so.1 or libfoo.so.2, is in the package libfoo or libfoo2
            needs = {n.split(" ")[0]: numbers(n.partition(" >= ")[2]) for n in r.get("needs", "").split(", ")}
            libs = re.findall(rb"\0(lib[a-z0-9_-]*)\.so\.([1-9][0-9]*)(?=\0)", got[f"{kind}/{name}"])
            if libs and (b"libc", b"1") not in libs and any(lib.decode() in OFFERS for lib, _ in libs):
                raise Bad(f"{app}: {path} uses a shared library and not libc.so.1: it would have two heaps")
            for lib, number in libs:
                package = lib.decode() + ("" if number == b"1" else number.decode())
                if package not in {*needs, app}:
                    raise Bad(f"{app}: {path} uses {lib.decode()}.so.{number.decode()}: the package needs {package}")
                if package in OFFERS and package != app and (least := offered_since(package, got[f"{kind}/{name}"])) > needs[package]:
                    raise Bad(f"{app}: {path} uses a function that came with {package} {'.'.join(map(str, least))}: the package needs {package} >= that")
    if "include" in r:
        made = os.path.join(TOP, r["include"])
        if not os.path.isdir(made):
            raise NotBuilt(f"{r['include']} isn't made")
        got.update((f"include/{rel}", read(full)) for rel, full in under(made))
    if "sys-man" in r:
        for n in tracked(r["sys-man"]):
            name = os.path.relpath(n, r["sys-man"])
            if name.endswith(".txt") and name != "index.txt":
                got[f"sys/man/{name}"] = read(os.path.join(TOP, n))
    if "tree" in r:
        tree = os.path.join(TOP, r["tree"])
        if not os.path.isdir(tree):
            raise NotBuilt(f"{r['tree']} isn't made")
        got.update((f"apps/{app}/{rel}", read(full)) for rel, full in under(tree))
    if not got:
        raise Bad(f"{app}: the package would be empty")
    for path in got:
        if len(path.encode()) > 200 or path.startswith("bin/") and not re.fullmatch(r"bin/[A-Za-z0-9_][\w.-]{0,31}", path, re.A):
            raise Bad(f"{app}: {path}: too long, or not a name that can be typed")
        if path.startswith("tab/") and f"bin/{path[4:]}" not in got:
            raise Bad(f"{app}: {path}: the package has no program of that name")
        if path.startswith("sys/man/") and not re.fullmatch(r"sys/man/[a-z0-9][a-z0-9_-]{0,31}\.txt", path, re.A):
            raise Bad(f"{app}: {path}: not a manual page's name")
        if path.startswith("include/") and not re.fullmatch(r"include(/[A-Za-z0-9_][A-Za-z0-9_.+-]*)+", path, re.A):
            raise Bad(f"{app}: {path}: not a header's name")
        if path.startswith("lib/") and not (re.fullmatch(r"lib/[a-z][a-z0-9_-]*\.so(\.[1-9][0-9]*)?", path, re.A) and len(path) <= 4 + 31):
            raise Bad(f"{app}: {path}: not a shared library's name")
    return got


def pkg_text(r, files):
    lines = [f"{key}: {r[key]}" for key in OWN if key in r]
    for path in sorted(files, key=lambda p: p.encode()):
        lines.append(f"file: {hashlib.sha256(files[path]).hexdigest()} {path}")
    return ("\n".join(lines) + "\n").encode()


def tgz(entries):
    """A .tgz with nothing in it but names and contents: pkg sets owners and modes itself."""
    raw = io.BytesIO()
    with tarfile.open(fileobj=raw, mode="w", format=tarfile.GNU_FORMAT) as t:
        for path, data in entries:
            info = tarfile.TarInfo(path)
            info.size = len(data)
            info.mode = 0o755 if path.startswith("bin/") or data.startswith(b"#!") else 0o644
            info.mtime = DATE
            t.addfile(info, io.BytesIO(data))
    return gzip.compress(raw.getvalue(), 9, mtime=0)


def tell_nothing(what, files):
    """The repository is public: no file may say where on this computer it was built, and so by whom."""
    places = [p.encode() for p in (TOP, os.path.expanduser("~")) if p not in ("/", "/root")]
    for path, data in files:
        if any(p in data for p in places):
            raise Bad(f"{what}: {path} has a path of this computer in it")


def signed_by(sig, key):
    """Whether `key` made this signature: it names its public key."""
    path = key if key.endswith(".pub") else key + ".pub"
    try:
        public = base64.b64decode(read(path).split()[1])
        body = b"".join(line for line in sig.split(b"\n") if not line.startswith(b"-----"))
        return public in base64.b64decode(body)
    except (IndexError, ValueError) as e:
        raise Bad(f"{path} isn't a public key") from e


def signature(text, key):
    with tempfile.TemporaryDirectory() as d:
        path = os.path.join(d, "PKG")
        with open(path, "wb") as f:
            f.write(text)
        if subprocess.run(["ssh-keygen", "-q", "-Y", "sign", "-f", key, "-n", NAMESPACE, path], check=False,
                          stdout=subprocess.DEVNULL).returncode != 0:
            raise Bad("ssh-keygen didn't sign it")
        sig = read(path + ".sig")
    if not re.search(rb"SSH SIGNATURE", sig) or len(sig) > 1024:
        raise Bad("the key isn't an Ed25519 one: its signature is too long")
    return sig


def first_entries(archive):
    """PKG and PKG.sig of an archive made here; b"" for a signature it hasn't."""
    with tarfile.open(archive, "r:gz") as t:
        first, second = t.next(), t.next()
        text = t.extractfile(first).read()
        sig = t.extractfile(second).read() if second and second.name == first.name + ".sig" else b""
    return text, sig


def write(path, data):
    with open(path + ".part", "wb") as f:
        f.write(data)
    os.replace(path + ".part", path)


def pack(app, key, out, uncommitted):
    r = recipe(app)
    if key and not uncommitted:
        taken = [f"apps/{app}", *committed_paths(r), *([r["sys-man"]] if "sys-man" in r else [])]
        changed = git("status", "--porcelain", "-z", "--untracked-files=no", "--", *taken)
        if changed:
            raise Bad(f"{app}: not committed: {changed[0][3:]}")
    files = contents(app, r)
    text = pkg_text(r, files)
    if len(text) > 32 * 1024:
        raise Bad(f"{app}: its PKG would be over 32 KB")
    name = f"{app}-{r['version']}"
    path = os.path.join(out, name + ".tgz")
    signed = b""
    if os.path.exists(path):
        try:
            there, signed = first_entries(path)
        except (tarfile.TarError, EOFError, AttributeError, OSError) as e:
            raise Bad(f"{path} isn't a package: remove it") from e
        if there != text:
            raise Bad(f"{path} is there with other contents: raise the version in apps/{app}/PKG.in, or, if nobody "
                      "has it yet, remove it")
        if signed and key and not signed_by(signed, key):
            raise Bad(f"{path} is there, signed with another key: if nobody has it yet, remove it")
        beside = os.path.join(out, source_name(r) + ".tgz")
        if (signed or not key) and ("source" not in r or os.path.exists(beside)):
            print(f"{name}: there already")
            return
    tell_nothing(name, files.items())
    entries = [(f"apps/{app}/PKG", text)]
    if signed or key:                           # signed: only its source was missing
        entries.append((f"apps/{app}/PKG.sig", signed or signature(text, key)))
    entries += [(p, files[p]) for p in sorted(files)]
    if "source" in r:
        source = source_entries(r)
        if "source-with" in r:
            check_with(r, out)
        write(os.path.join(out, source_name(r) + ".tgz"), tgz(source))
    write(path, tgz(entries))
    print(f"{name}: {os.path.getsize(path)} bytes, {len(files)} files, {'signed' if signed or key else 'not signed'}")


def index(out):
    """The newest package of each name there, as docs/design/packages.md §6 has it."""
    newest = {}
    for archive in sorted(os.listdir(out)):
        if not archive.endswith(".tgz") or archive.endswith("-source.tgz"):
            continue
        try:
            text = first_entries(os.path.join(out, archive))[0].decode()
        except (tarfile.TarError, EOFError, AttributeError, ValueError, OSError) as e:
            raise Bad(f"{archive}, in {out}, isn't a package") from e
        keys = dict(line.split(": ", 1) for line in text.splitlines() if not line.startswith("file: "))
        order = tuple(int(n) for n in keys["version"].split(".")) + (0, 0)
        if keys["name"] not in newest or order[:3] > newest[keys["name"]][0]:
            size = os.path.getsize(os.path.join(out, archive))
            block = [f"{k}: {keys[k]}" for k in OWN if k in keys] + [f"archive: {archive}", f"size: {size}"]
            newest[keys["name"]] = (order[:3], "\n".join(block) + "\n")
    text = "\n".join(newest[name][1] for name in sorted(newest))
    if len(text) > 64 * 1024:
        raise Bad("the index would be over 64 KB")
    write(os.path.join(out, "index"), text.encode())
    print(f"index: {len(newest)} packages")


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--key")
    p.add_argument("--uncommitted", action="store_true")
    p.add_argument("--out", default=os.path.join(TOP, "apps", "out"))
    p.add_argument("app", nargs="*")
    a = p.parse_args()
    apps = a.app or sorted(d for d in os.listdir(os.path.join(TOP, "apps"))
                           if os.path.exists(os.path.join(TOP, "apps", d, "PKG.in")))
    failed = False
    try:
        os.makedirs(a.out, exist_ok=True)
        for app in sorted(apps, key=leans):
            try:
                pack(app, a.key, a.out, a.uncommitted)
            except NotBuilt as e:
                failed = failed or bool(a.app)
                print(f"{app}: left out: {e}", file=sys.stderr)
            except Bad as e:                    # the others are packed all the same
                failed = True
                print(f"pack.py: {e}", file=sys.stderr)
        index(a.out)
    except (Bad, OSError) as e:
        sys.exit(f"pack.py: {e}")
    sys.exit(failed)


if __name__ == "__main__":
    main()
