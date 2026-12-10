#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# Print a CMakePresets.json configure preset's build directory, relative to the source tree
# (`build-plus2w-release`), following `inherits`: `just build` builds each preset where
# `cmake --preset` puts it, from the one list in CMakePresets.json. Exit 1 naming the presets
# for an unknown one, or for a binaryDir outside ${sourceDir}.
#
#   tools/preset-dir.py <preset>
#   tools/preset-dir.py --or-dir <preset-or-dir>
#
# With --or-dir a name that is no preset but a configured build directory (one with a
# build.ninja, as `just build-in` makes) is printed as it is: `just flash build-reduced`.

import json
import os
import sys


def main():
    args = sys.argv[1:]
    or_dir = args[:1] == ["--or-dir"]
    if or_dir:
        args = args[1:]
    if len(args) != 1:
        print("usage: tools/preset-dir.py [--or-dir] <preset>", file=sys.stderr)
        return 2
    root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    with open(os.path.join(root, "CMakePresets.json")) as f:
        presets = {p["name"]: p for p in json.load(f)["configurePresets"]}
    name, seen = args[0], set()
    if name not in presets:
        if or_dir and os.path.isfile(os.path.join(root, name, "build.ninja")):
            print(name)
            return 0
        where = " and no configured build directory of that name" if or_dir else ""
        print(f"preset-dir: no configure preset '{name}' in CMakePresets.json{where} "
              f"(the presets: {', '.join(presets)})", file=sys.stderr)
        return 1
    while name and name not in seen:
        seen.add(name)
        p = presets.get(name, {})
        if "binaryDir" in p:
            d = p["binaryDir"]
            prefix = "${sourceDir}/"
            if not d.startswith(prefix) or "$" in d[len(prefix):] or ".." in d.split("/"):
                print(f"preset-dir: preset '{args[0]}': binaryDir {d} isn't a plain "
                      "directory under ${sourceDir}", file=sys.stderr)
                return 1
            print(d[len(prefix):])
            return 0
        inh = p.get("inherits")
        name = inh[0] if isinstance(inh, list) else inh
    print(f"preset-dir: preset '{args[0]}' has no binaryDir", file=sys.stderr)
    return 1


if __name__ == "__main__":
    sys.exit(main())
