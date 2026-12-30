#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
"""An app that differs from what is published under its number needs a new one (apps/README.md, "Version numbers").

    tools/lint-app-versions.py [<ref>]

Published is what the branch of packages has: <ref>, or else origin/packages. Without that ref nothing is, and the
check passes. No network: fetch the branch first (`git fetch origin +refs/heads/packages:refs/remotes/origin/packages`).

Packages are published from main. A release branch keeps the numbers it was cut with, under which main may have
published more since, so nothing is compared there, nor for a pull request into one.

A package of Lua and other files is compared as pack.py would make it: PKG, with every file's hash. A program in C
isn't built here: its PKG's first lines, and its sources against the published source packages, its own and the one
its README names for the rest. Of those, tests and their emulator, sdk/examples and documents don't count."""

import gzip
import hashlib
import importlib.util
import io
import os
import re
import subprocess
import sys
import tarfile

TOP = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.dont_write_bytecode = True
spec = importlib.util.spec_from_file_location("pack", os.path.join(TOP, "apps", "pack.py"))
pack = importlib.util.module_from_spec(spec)
spec.loader.exec_module(pack)

DEFAULT = "refs/remotes/origin/packages"


def git(*args):
    p = subprocess.run(["git", "-C", TOP, *args], check=False, capture_output=True)
    if p.returncode != 0:
        raise pack.Bad("git " + args[0] + ": " + p.stderr.decode().strip())
    return p.stdout


def have(ref):
    return subprocess.run(["git", "-C", TOP, "rev-parse", "--verify", "-q", ref + "^{commit}"], check=False,
                          capture_output=True).returncode == 0


def release_branch():
    """The release branch this is, or that the pull request goes into; else None."""
    head = subprocess.run(["git", "-C", TOP, "symbolic-ref", "-q", "--short", "HEAD"], check=False,
                          capture_output=True).stdout.decode().strip()
    names = (os.environ.get("GITHUB_BASE_REF", ""), os.environ.get("GITHUB_REF_NAME", ""), head)
    return next((n for n in names if n.startswith("release/")), None)


def number(version):
    return tuple(([int(n) for n in version.split(".")] + [0, 0])[:3])


def published(ref):
    """{app: {number: archive's name}} of the packages there."""
    apps = {}
    for name in git("ls-tree", "-z", "--name-only", ref).decode().split("\0"):
        if not name.endswith(".tgz") or name.endswith("-source.tgz"):
            continue
        m = re.fullmatch(r"([a-z][a-z0-9-]*)-([0-9][^-]*)\.tgz", name)
        if not m or not pack.version_ok(m[2]):
            raise pack.Bad(f"{ref}: {name}: not a name with a version this knows")
        apps.setdefault(m[1], {})[number(m[2])] = name
    return apps


def entries(ref, archive):
    """{path: bytes} of an archive there."""
    try:
        data = gzip.decompress(git("cat-file", "blob", f"{ref}:{archive}"))
        with tarfile.open(fileobj=io.BytesIO(data)) as t:
            return {i.name: t.extractfile(i).read() for i in t if i.isfile()}
    except (tarfile.TarError, EOFError, OSError) as e:
        raise pack.Bad(f"{ref}: {archive}: not an archive that can be read") from e


def counts(path):
    """Whether a source file, at its place in a source package, can change a package."""
    parts = path.split("/")
    if "tests" in parts[:-1] or path.startswith("sdk/examples/") or path == "sdk/tools/run.py":     # the tests' emulator
        return False
    return not path.endswith(".md") or parts[-1] == "LICENCES.md"


def source_of(ref, name):
    """The published source package <name>: {path under its top: bytes}, and its README.md."""
    got = {path.partition("/")[2]: data for path, data in entries(ref, name + ".tgz").items()}
    return got, got.get("README.md", b"").decode(errors="replace")


def made_places(r):
    return tuple(os.path.normpath(place) + "/" for path, place in pack.source_paths(r) if path[-1] == "/")


def differences(here, there):
    return sorted(p for p in here.keys() | there.keys() if here.get(p) != there.get(p))


def source_differences(ref, r, version):
    """The sources of a program in C that aren't as they were published with `version` of it."""
    if "source" not in r:
        raise pack.Bad(f"{r['name']}: a program and no source: line in PKG.in: nothing to compare it with")
    there, readme = source_of(ref, f"{r['name']}-{version}-source")
    parts = [(r, there, ())]
    if "source-with" in r:
        other = pack.recipe(r["source-with"])
        m = re.search(rf"The rest of its source is in ({re.escape(other['name'])}-[0-9.]+-source)\.tgz", readme)
        if not m:
            raise pack.Bad(f"{r['name']}: its published source doesn't say where the rest of it is")
        # What is the other program's alone isn't in this one.
        parts.append((other, source_of(ref, m[1])[0], (f"apps/{other['name']}/",)))
    changed = []
    for recipe, old, not_ours in parts:
        def ours(files, skip=made_places(recipe) + not_ours):
            return {p: d for p, d in files.items() if counts(p) and not p.startswith(skip)}
        changed += differences(ours(pack.source_files(recipe, made=False)), ours(old))
    return sorted(set(changed))     # a file can be in both


def app_differences(ref, app, r, archive):
    """What of the app isn't as in the published `archive`; nothing when it is all the same."""
    text = entries(ref, archive).get(f"apps/{app}/PKG")
    if text is None:
        raise pack.Bad(f"{ref}: {archive} has no PKG")
    keys, files = {}, {}
    for line in text.decode(errors="replace").splitlines():
        key, _, value = line.partition(": ")
        if key == "file":
            digest, _, path = value.partition(" ")
            files[path] = digest
        else:
            keys[key] = value
    if not pack.version_ok(keys.get("version", "")):
        raise pack.Bad(f"{ref}: {archive}: its PKG has a version this doesn't know")
    changed = [f"PKG.in's {k}" for k in pack.OWN if k != "version" and keys.get(k) != r.get(k)]
    program = "bin" in r or "tree" in r
    here = {path: hashlib.sha256(data).hexdigest()
            for path, data in (pack.own_files(app, r) if program else pack.contents(app, r)).items()}
    if not program:
        return changed + differences(here, files)
    # The published one has the program and what the build made as well.
    changed += sorted(p for p in here if here[p] != files.get(p))
    return changed + source_differences(ref, r, keys["version"])


def main():
    if len(sys.argv) > 2 or sys.argv[1:] and sys.argv[1].startswith("-"):
        sys.exit(__doc__)
    ref = sys.argv[1] if sys.argv[1:] else DEFAULT
    if not have(ref):
        if sys.argv[1:]:
            sys.exit(f"lint-app-versions: no {ref} here")
        print("lint-app-versions: no origin/packages here: nothing published to compare with")
        return
    if release_branch():
        print(f"lint-app-versions: {release_branch()}: packages are published from main, nothing compared here")
        return
    try:
        there = published(ref)
    except pack.Bad as e:
        sys.exit(f"lint-app-versions: {e}")
    apps = sorted(d for d in os.listdir(os.path.join(TOP, "apps"))
                  if os.path.exists(os.path.join(TOP, "apps", d, "PKG.in")))
    bad, new = [], []
    for app in apps:
        try:
            r = pack.recipe(app)
            versions = there.get(app)
            if not versions:
                new.append(app)
                continue
            last = max(versions)
            now = number(r["version"])
            if now in versions:
                changed = app_differences(ref, app, r, versions[now])
                if changed:
                    more = f" and {len(changed) - 3} more" if len(changed) > 3 else ""
                    say = f"{app}: {r['version']} is published, and this differs from it: {', '.join(changed[:3])}{more}."
                    if now != last:
                        say += f" The newest published is {'.'.join(map(str, last))}."
                    bad.append(say + f" Give it a new number in apps/{app}/PKG.in (apps/README.md, \"Version numbers\")")
            elif now < last:
                bad.append(f"{app}: {r['version']} is lower than the published {'.'.join(map(str, last))}")
        except (pack.Bad, pack.NotBuilt, OSError) as e:
            bad.append(str(e))
    for line in bad:
        print(f"lint-app-versions: {line}", file=sys.stderr)
    if bad:
        sys.exit(1)
    print(f"lint-app-versions: {len(apps) - len(new)} apps as published or with a new number"
          + (f"; not published yet: {', '.join(new)}" if new else ""))


if __name__ == "__main__":
    main()
