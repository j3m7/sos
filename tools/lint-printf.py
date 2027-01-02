#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# shell_printf() and shell_eprintf() format into 256 bytes (src/shell/shell_core.c): a longer
# message is cut (#650). This flags a format literal over LIMIT bytes in a call to either, so a
# message is split into one call a line before it gets near that. A format is the call's second
# argument; adjacent string literals are joined and string macros (#define NAME "...") expanded,
# and each branch of a `cond ? "a" : "b"` format is measured on its own. Bytes are counted after
# C escapes, as the board sees them; conversions such as %s count as written.
#
#   tools/lint-printf.py            check src/ and pkg's sources under the repository (`just lint`, CI)
#   tools/lint-printf.py <root>     check src/ under <root> (the test)
#
# Exits 0 when clean, 1 naming each call.

import os
import re
import sys

LIMIT = 200
CALL = re.compile(r'\bshell_e?printf\s*\(')
LITERAL = re.compile(r'"(?:[^"\\\n]|\\.)*"')
MACRO_DEF = re.compile(r'^\s*#\s*define\s+([A-Z_][A-Z0-9_]*)\s+((?:"(?:[^"\\\n]|\\.)*"\s*)+)$', re.M)


def strip_comments(src):
    """Comments become spaces (newlines kept, so line numbers hold); strings are left alone."""
    out, i, n = [], 0, len(src)
    while i < n:
        c = src[i]
        if c == '"' or c == "'":
            j = i + 1
            while j < n and src[j] != c:
                j += 2 if src[j] == '\\' else 1
            out.append(src[i:j + 1])
            i = j + 1
        elif src.startswith('//', i):
            j = src.find('\n', i)
            j = n if j < 0 else j
            out.append(' ' * (j - i))
            i = j
        elif src.startswith('/*', i):
            j = src.find('*/', i + 2)
            j = n if j < 0 else j + 2
            out.append(re.sub(r'[^\n]', ' ', src[i:j]))
            i = j
        else:
            out.append(c)
            i += 1
    return ''.join(out)


def c_bytes(body):
    """The bytes a C string literal's body (between the quotes) stands for."""
    n, i = 0, 0
    while i < len(body):
        if body[i] != '\\':
            n += len(body[i].encode())
            i += 1
            continue
        i += 1
        if body[i] == 'x':
            i += 1
            while i < len(body) and body[i] in '0123456789abcdefABCDEF':
                i += 1
        elif body[i] in '01234567':
            k = 0
            while i < len(body) and k < 3 and body[i] in '01234567':
                i += 1
                k += 1
        else:
            i += 1
        n += 1
    return n


def second_argument(src, start):
    """The text of the call's second argument; `start` is just past its '('."""
    depth, i, comma = 0, start, None
    while i < len(src):
        c = src[i]
        if c == '"' or c == "'":
            j = i + 1
            while j < len(src) and src[j] != c:
                j += 2 if src[j] == '\\' else 1
            i = j + 1
            continue
        if c in '([{':
            depth += 1
        elif c in ')]}':
            if depth == 0:
                return src[comma + 1:i] if comma is not None else None
            depth -= 1
        elif c == ',' and depth == 0:
            if comma is not None:
                return src[comma + 1:i]
            comma = i
        i += 1
    return None


def runs(arg, macros):
    """Each run of adjacent literals and string macros in `arg`, as its byte count."""
    tokens = re.finditer(r'"(?:[^"\\\n]|\\.)*"|[A-Za-z_][A-Za-z0-9_]*|\S', arg)
    total, out = None, []
    for t in tokens:
        s = t.group(0)
        if s.startswith('"'):
            n = c_bytes(s[1:-1])
        elif s in macros:
            n = macros[s]
        else:
            if total is not None:
                out.append(total)
            total = None
            continue
        total = n if total is None else total + n
    if total is not None:
        out.append(total)
    return out


def main():
    root = sys.argv[1] if len(sys.argv) > 1 else os.path.join(os.path.dirname(__file__), '..')
    files = []
    for tree in ('src', 'apps/base/pkg'):
        for d, _, names in os.walk(os.path.join(root, tree)):
            files += [os.path.join(d, f) for f in names if f.endswith(('.c', '.h'))]
    texts = {f: strip_comments(open(f, encoding='utf-8', errors='replace').read()) for f in files}
    macros = {}
    for text in texts.values():
        for m in MACRO_DEF.finditer(text):
            macros[m.group(1)] = sum(c_bytes(b[1:-1]) for b in LITERAL.findall(m.group(2)))
    bad = []
    for f in sorted(files):
        if not f.endswith('.c'):
            continue
        text = texts[f]
        for m in CALL.finditer(text):
            arg = second_argument(text, m.end())
            if arg is None:
                continue
            longest = max(runs(arg, macros), default=0)
            if longest > LIMIT:
                line = text.count('\n', 0, m.start()) + 1
                bad.append(f'{os.path.relpath(f, root)}:{line}: a {longest}-byte format '
                           f'(over {LIMIT}): one call a line')
    for b in bad:
        print(f'lint-printf: {b}', file=sys.stderr)
    if bad:
        print('lint-printf: shell_printf() and shell_eprintf() cut output past 255 bytes '
              '(#650); split the message into one call per line.', file=sys.stderr)
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main())
