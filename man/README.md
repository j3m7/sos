# man: the manual pages

One plain-text page per command, `man/<topic>.txt`, read on the board with `man <topic>`
(`man` alone lists them), and rendered into [`docs/commands.md`](../docs/commands.md) as the
command reference, so each command is documented once. The firmware holds no page: they live on the SD card in `/sys/man`,
from the package `man-pages`, or copied there over SFTP on a Pico 2 W ([manual pages](../docs/editor.md#manual-pages)).

## Writing a page

```
NAME
    wifi - Wi-Fi networks, state and radio settings

SYNOPSIS
    wifi
    wifi set | add | remove <n> | prefer <n> | connect

DESCRIPTION
    ...

ROOT ONLY
    ...

SEE ALSO
    net, setup, config
```

- The topic is the command's name: lower-case letters, digits, `-` and `_`. The file starts
  with `NAME` and then `    <topic> - <one-line description>`; the listing prints that line.
- Plain text, UTF-8 if needed, indented 4 spaces under section headings in capitals, at most 80
  columns, and no tabs. The pager shows
  the page as it is: no markup is interpreted.
- Say what the command does, its forms, which need root or are console only, what it changes and where that
  is saved, and the pitfalls; point to related pages under SEE ALSO. The pages are the one place
  a command is documented: `docs/commands.md` is generated from them.
- SYNOPSIS lists the command's forms, one per line, each marked `(root)`, `(console only)` or `(change:
  root)` where that applies (a form with no mark is open to every shell); `docs/commands.md` takes its *Where* column from the marks.
- A page about something that isn't a command (`intro`, `led`) has no SYNOPSIS; its row in
  `docs/commands.md` reads `man <topic>`.
- A new page goes into `man/index.txt`, under the section of `docs/commands.md` it belongs to.
- Every line below a heading is indented four spaces; a line that isn't is a heading, in
  capitals (the generator stops on anything else).
- After adding or changing a page, run `tools/man-docs.py`: it checks the
  pages and rebuilds `docs/commands.md`, which is committed. The host tests
  (`just test`) fail while it is out of date or a page breaks a rule above.

## On the board

`man <topic>` shows the file in the pager of the shared library `libscreen`, so a page can't send
the terminal a sequence. See `apps/base/man.c`.
