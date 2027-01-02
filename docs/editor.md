# Editor, pager and manual pages

`edit`, `less` and `man` are programs of a Pico Plus 2 W, from the package `base`
([commands that are programs](files.md#commands-that-are-programs)). `more` is in every image.

## Editor

`edit <file>` opens a file of up to 128 KB in a full-screen editor,
on the console or over SSH (a VT100/xterm-compatible terminal; it uses the alternate screen, so
the shell's output is back afterwards). Ctrl-S saves, Ctrl-Q quits (twice with unsaved changes),
Ctrl-F finds, Ctrl-R replaces, Ctrl-L redraws and asks the terminal for its size again. Over SSH
the screen follows the window when it is resized (`edit` and `less` ask the size again once a
burst of window changes stops); the console has no such signal, so there resize and press
Ctrl-L. UTF-8 is fine, wide characters take two columns, and CRLF line ends are kept.

- **Select, copy, cut, paste** (#748, nano's keys): Shift+arrows (and Shift+Home/End,
  Shift+PgUp/PgDn, Shift+Ctrl-Left/Right) select from the cursor, shown in reverse video; a
  move without Shift ends the selection. Ctrl-^ or Ctrl-Space sets a mark instead, for a
  terminal that sends no Shift codes: any move then selects. Ctrl-G unselects. Ctrl-C copies,
  Ctrl-K cuts the selection (or the whole line when nothing is selected), Ctrl-U pastes. The
  clipboard holds up to 32 KB (taken at the first copy); a paste that doesn't fit is refused whole. A selection never splits
  a character: both ends move by character, as the cursor does.
- **Delete a selection** (#2100): Backspace, Delete and Ctrl-D remove it, of any size, and leave the
  clipboard as it is. Without a selection they delete one character.
- **Find and replace** (#959): Ctrl-R asks for the text to find (the last search offered,
  Enter keeps it) and the text to put in its place (empty deletes the matches). Each match from
  the cursor on is highlighted with a question on the message line: Y replaces it, N skips it,
  A replaces it and all that are left (after one more Y/N, since replace-all can't be undone),
  Ctrl-C stops. It runs to the end of the text, then from the start to where it began, once;
  what it put in is never searched again. Replace-all is checked against the file's room first
  and refused whole if it wouldn't fit; a single replacement that doesn't fit ends the replace.
  The status line says how many were replaced and skipped.
- **Undo** (#749): Ctrl-Z undoes the last cut, paste, single replacement or deleted selection
  and a second Ctrl-Z redoes it. One step only, kept until the next edit or copy (the cut's text
  is the clipboard's, so a copy ends it). A deleted selection's text stays in the editor's
  buffer until the next edit: its undo takes no memory, always fits, and a copy doesn't end it.
  In the editor Ctrl-Z is its key: the shell's job control doesn't see it (a full-screen program
  isn't stopped by Ctrl-Z).
- **Keys:** the terminal's Shift+movement codes (xterm `ESC [ 1 ; 2 C` and the like, rxvt
  `ESC [ c`) are decoded as `KEY_SHIFT_*` (shell/keys.h); the shell's line editor and the pager
  take them as the plain key (`keys_unshift()`), so Shift+Up still recalls history.

- **Saving** writes a `<file>.~save`, renames it to `<file>.~edit` once whole and then replaces
  the file, so an interrupted save never leaves half a file; after a power cut, `edit <file>` picks
  the text up from the `.~edit` copy if the save got that far.
- While the editor runs on the console, log messages wait and appear
  when it quits; `wall` and `chat` messages wait too.
- It opens what its user may read and saves what they may write: most files under `/sys` and `/var/conf` only as root.

The keys and details are in the manual page [man/edit.txt](../man/edit.txt) and
[`src/edit/`](../src/edit/README.md).

## Pager

`more <file>` prints a file of any size and stops at each screenful: Space shows the next one, Enter a
line, q quits. It prints below what is there and through the filter every command's output goes through,
so a file can't send the terminal a sequence. It has no way back and no search: that is `less`, which
reads with less-like keys on a screen of its own (Space and b page, j and k scroll, g and G go to the
ends, `/` searches, q quits). Any command's output can be read with either: end the line with `| more`
(`dmesg | more`, `wifi stats chip | more`) or `| less`. `more` keeps up to 32 KB of it, `less` 256 KB, and
both show it as soon as the command has printed something; see [man/more.txt](../man/more.txt) and
[man/less.txt](../man/less.txt).

Before the pager or the screen, the output can go through filters, each after a `|`: `grep
[-vinq] <text>` (fixed strings), `head [-n <n>]`, `tail [-n <n>]` and `wc [-lwc]` (`dmesg | grep wifi`,
`cat /log/sos.log | grep error | more`, `help | wc`). They run as the command prints, so only
what they let through counts against `more`'s 32 KB, and `head` stops the command once it
has its lines. Their pages are [grep](../man/grep.txt), [head](../man/head.txt),
[tail](../man/tail.txt) and [wc](../man/wc.txt); the design is in
[design/shell-pipes.md](design/shell-pipes.md).

## Manual pages

`man` lists the manual pages and `man <topic>` reads one in the pager (on a Pico 2 W: `ls /sys/man`, and `more /sys/man/<topic>.txt`): one page per command,
written in [`man/`](../man/README.md) and kept on the SD card as `/sys/man/<topic>.txt`.

On a Pico Plus 2 W they are the package `man-pages`. It isn't published yet: `just packages` makes it in `apps/out`, and root installs it
from a file on the card. The package `base` of the same build comes first, as an older `pkg` refuses this one (`-f`: its number may be the same as
the installed one's). Then the pages that were copied to the card by hand go, as `pkg` doesn't replace a file that is no package's:

```text
root@sos# pkg install -f --unsigned /incoming/base-1.2.0.tgz
root@sos# rm /sys/man/*.txt
root@sos# pkg install --unsigned /incoming/man-pages-1.0.0.tgz
```

A Pico 2 W has no `pkg`: root copies them there over SFTP, from a checkout of this repository:

```sh
sftp root@<host>
sftp> put man/*.txt /sys/man/
sftp> rm /sys/man/index.txt
```

(`index.txt` is for `docs/commands.md` and no page.) Packages' pages and those root adds go in `/var/man/<topic>.txt`
(root's directory): `man <topic>` looks there after `/sys/man`, and `man` lists them as local pages. See
[man/README.md](../man/README.md) and [man/man.txt](../man/man.txt).
