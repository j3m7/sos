#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
"""Makes the apps' packages, signs them, and writes the index of a repository (docs/design/packages.md).

    apps/pack.py [--key <file>] [--out <directory>] [<app>...]

Each app's PKG.in says what its package is. The first lines are PKG's own (name, version, about, needs, board); then
    files: <pattern>...       of the app's directory, into apps/<name>/; its bin/ and man/ go to bin/ and man/
    not: <pattern>...         left out: what is for a workstation only
    bin: <name> <file>        a program built before (sdk/README.md), from the repository's top
    needs-inside: <text>      it must have this in it
    tree: <directory>         all of it, into apps/<name>/
    source: <path>...         packed beside the package as <name>-<version>-source.tgz, for a licence that asks for it

With no app named, all of them; one whose program isn't built is then left out, and said.
--key: the key that signs, an Ed25519 one of ssh-keygen's: the private key, or the public one if the agent has the
other half. Without it the packages aren't signed. --out: apps/out if not given; the index there lists the newest
package of each name. A package that is there already is kept as it is: the same version with other contents is
refused, as it may have been installed (raise the version)."""

import argparse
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
ALL = OWN + ("files", "not", "bin", "needs-inside", "tree", "source")
NAMESPACE = "sos-package"
DATE = 1766620800           # every entry's: the same contents give the same archive


class Bad(Exception):
    pass


class NotBuilt(Exception):
    pass


def recipe(app):
    path = os.path.join(TOP, "apps", app, "PKG.in")
    try:
        with open(path, encoding="utf-8") as f:
            lines = f.read().splitlines()
    except OSError as e:
        raise Bad(f"{path}: {e.strerror}") from e
    r = {}
    for n, line in enumerate(lines, 1):
        key, colon, value = line.partition(": ")
        if not colon or key not in ALL or key in r or not value.strip():
            raise Bad(f"{path}:{n}: bad line")
        r[key] = value
    if r.get("name") != app or not re.fullmatch(r"(0|[1-9]\d*)(\.(0|[1-9]\d*)){0,2}", r.get("version", "")):
        raise Bad(f"{path}: its name isn't the directory's, or it has no version")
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


def contents(app, r):
    """Every file of the package but PKG and PKG.sig: its path there, and its bytes."""
    here = os.path.join(TOP, "apps", app)
    got = {}
    left_out = r.get("not", "").split()
    for pattern in left_out + r.get("files", "").split():
        if not any(fnmatch.fnmatchcase(rel, pattern) for rel, _ in under(here)):
            raise Bad(f"{app}: PKG.in: nothing is called {pattern}")
    for rel, full in under(here):
        parts = rel.split(os.sep)
        # fnmatch's * passes a '/', so the directories are compared too.
        if any(fnmatch.fnmatchcase(rel, p) and p.count("/") == rel.count("/") for p in r.get("files", "").split()):
            if rel not in left_out:
                got[f"apps/{app}/{rel}"] = read(full)
        elif len(parts) == 2 and parts[0] in ("bin", "man"):
            got[rel] = read(full)
    if "bin" in r:
        name, path = r["bin"].split()
        if not os.path.exists(os.path.join(TOP, path)):
            raise NotBuilt(f"{path} isn't built")
        got[f"bin/{name}"] = read(os.path.join(TOP, path))
        inside = r.get("needs-inside", "")
        if inside.encode() not in got[f"bin/{name}"]:
            raise NotBuilt(f"{path} isn't built for this: it has no {inside} in it")
    if "tree" in r:
        tree = os.path.join(TOP, r["tree"])
        if not os.path.isdir(tree):
            raise NotBuilt(f"{r['tree']} isn't made")
        got.update((f"apps/{app}/{rel}", read(full)) for rel, full in under(tree))
    if not got:
        raise Bad(f"{app}: the package would be empty")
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
            info.mode = 0o755 if path.startswith("bin/") else 0o644
            info.mtime = DATE
            t.addfile(info, io.BytesIO(data))
    return gzip.compress(raw.getvalue(), 9, mtime=0)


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


def pack(app, key, out):
    r = recipe(app)
    files = contents(app, r)
    text = pkg_text(r, files)
    if len(text) > 32 * 1024:
        raise Bad(f"{app}: its PKG would be over 32 KB")
    name = f"{app}-{r['version']}"
    path = os.path.join(out, name + ".tgz")
    if os.path.exists(path):
        there, signed = first_entries(path)
        if there != text:
            raise Bad(f"{path} is there with other contents: raise the version in apps/{app}/PKG.in, or, if nobody "
                      "has it yet, remove it")
        if signed or not key:
            print(f"{name}: there already")
            return
    entries = [(f"apps/{app}/PKG", text)]
    if key:
        entries.append((f"apps/{app}/PKG.sig", signature(text, key)))
    entries += [(p, files[p]) for p in sorted(files)]
    if "source" in r:
        source = []
        for what in r["source"].split():
            full = os.path.join(TOP, what)
            if not os.path.exists(full):
                raise NotBuilt(f"{what} isn't there")
            source += [(os.path.join(name + "-source", what, rel), read(f)) for rel, f in under(full)] \
                if os.path.isdir(full) else [(os.path.join(name + "-source", what), read(full))]
        write(os.path.join(out, name + "-source.tgz"), tgz(source))
    write(path, tgz(entries))
    print(f"{name}: {os.path.getsize(path)} bytes, {len(files)} files, {'signed' if key else 'not signed'}")


def index(out):
    """The newest package of each name there, as docs/design/packages.md §6 has it."""
    newest = {}
    for archive in sorted(os.listdir(out)):
        if not archive.endswith(".tgz") or archive.endswith("-source.tgz"):
            continue
        text = first_entries(os.path.join(out, archive))[0].decode()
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
    p.add_argument("--out", default=os.path.join(TOP, "apps", "out"))
    p.add_argument("app", nargs="*")
    a = p.parse_args()
    apps = a.app or sorted(d for d in os.listdir(os.path.join(TOP, "apps"))
                           if os.path.exists(os.path.join(TOP, "apps", d, "PKG.in")))
    try:
        os.makedirs(a.out, exist_ok=True)
        for app in apps:
            try:
                pack(app, a.key, a.out)
            except NotBuilt as e:
                if a.app:
                    raise Bad(f"{app}: {e}") from e
                print(f"{app}: left out: {e}")
        index(a.out)
    except (Bad, OSError) as e:
        sys.exit(f"pack.py: {e}")


if __name__ == "__main__":
    main()
