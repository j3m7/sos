# Editor, pager and manual pages

## Editor

`edit <file>` opens a file of up to 128 KB (less while memory is short) in a full-screen editor,
on the console or over SSH (a VT100/xterm-compatible terminal; it uses the alternate screen, so
the shell's output is back afterwards). Ctrl-S saves, Ctrl-Q quits (twice with unsaved changes),
Ctrl-F finds, Ctrl-R replaces, Ctrl-L redraws and asks the terminal for its size again. Over SSH
the screen follows the window when it is resized (`edit` and `more` ask the size again once a
burst of window changes stops); the console has no such signal, so there resize and press
Ctrl-L. UTF-8 is fine, wide characters take two columns, and CRLF line ends are kept.

- **Select, copy, cut, paste** (#748, nano's keys): Shift+arrows (and Shift+Home/End,
  Shift+PgUp/PgDn, Shift+Ctrl-Left/Right) select from the cursor, shown in reverse video; a
  move without Shift ends the selection. Ctrl-^ or Ctrl-Space sets a mark instead, for a
  terminal that sends no Shift codes: any move then selects. Ctrl-G unselects. Ctrl-C copies,
  Ctrl-K cuts the selection (or the whole line when nothing is selected), Ctrl-U pastes. The
  clipboard holds up to 32 KB (taken at the first copy, leaving the heap's reserve, and freed
  when the editor closes); a paste that doesn't fit is refused whole. A selection never splits
  a character: both ends move by character, as the cursor does.
- **Find and replace** (#959): Ctrl-R asks for the text to find (the last search offered,
  Enter keeps it) and the text to put in its place (empty deletes the matches). Each match from
  the cursor on is highlighted with a question on the message line: Y replaces it, N skips it,
  A replaces it and all that are left (after one more Y/N, since replace-all can't be undone),
  Ctrl-C stops. It runs to the end of the text, then from the start to where it began, once;
  what it put in is never searched again. Replace-all is checked against the file's room first
  and refused whole if it wouldn't fit; a single replacement that doesn't fit ends the replace.
  The status line says how many were replaced and skipped.
- **Undo** (#749): Ctrl-Z undoes the last cut, paste or single replacement and a second Ctrl-Z
  redoes it. One step only, kept until the next edit or copy (the cut's text is the clipboard's,
  so a copy ends it). In the editor Ctrl-Z is its key: the shell's job control doesn't see it (a
  full-screen program isn't stopped by Ctrl-Z).
- **Keys:** the terminal's Shift+movement codes (xterm `ESC [ 1 ; 2 C` and the like, rxvt
  `ESC [ c`) are decoded as `KEY_SHIFT_*` (shell/keys.h); the shell's line editor and the pager
  take them as the plain key (`keys_unshift()`), so Shift+Up still recalls history.

- **Saving** writes `<file>.~edit` and then replaces the file, so an interrupted save never
  leaves half a file; after a power cut, `edit <file>` picks the text up from the `.~edit` copy.
- While the editor runs on the console, log messages wait (the status bar counts them) and appear
  when it quits; `wall` and `chat` messages wait too.
- Files under `/sys` and `/var/conf` can be opened from SSH but saved only from the console.

The keys and details are in the manual page [man/edit.txt](../man/edit.txt) and
[`src/edit/`](../src/edit/README.md).

## Pager

`more <file>` reads a file of any size a screen at a time (a 16 KB window of it is in memory),
with less-like keys: Space and b page, j and k scroll, g and G go to the ends, `/` searches
(matches in reverse video; text with no capital letter ignores case), q quits. It draws text the
way the editor does, so a file can't send the terminal a sequence, and it is the viewer for any
command with more text to show than a screen, the manual pages first of all. The keys are in [man/more.txt](../man/more.txt).
Any command's output can be read the same way: end the line with `| more` (`dmesg | more`,
`wifi stats chip | more`). The output is kept instead of printed, up to 32 KB, and paged as
soon as the command has printed something: a command that runs for a while (`cat big.log |
more`, `ping host | more`) goes on adding to the text while you read it, and q or Ctrl-C stop
it; see [man/more.txt](../man/more.txt).

Before the pager or the screen, the output can go through filters, each after a `|`: `grep
[-v] [-i] [-n] <text>` (fixed strings), `head [<n>]`, `tail [<n>]` and `wc` (`dmesg | grep wifi`,
`cat /log/sos.log | grep error | more`, `help | wc`). They run as the command prints, so only
what they let through counts against the pager's 32 KB, and `head` stops the command once it
has its lines. Their pages are [grep](../man/grep.txt), [head](../man/head.txt),
[tail](../man/tail.txt) and [wc](../man/wc.txt); the design is in
[design/shell-pipes.md](design/shell-pipes.md).

## Manual pages

`man` lists the manual pages and `man <topic>` reads one in the pager: one page per command,
written in [`man/`](../man/README.md) and kept on the SD card as `/sys/man/<topic>.txt`. A board
without them is offered a download: `man install` fetches them from this repository on GitHub over
HTTPS, matching the firmware's commit, from any shell. Without the network,
`tools/man-install.sh <host>` copies the archive over SFTP to `/var/inbox/man.tgz`, and
`man install --from /var/inbox/man.tgz` on the console installs it. The archive is checked whole
before any page is written, so a failed download or a bad archive installs nothing (#991). A
complete install keeps its archive as `/sys/man.tgz` and removes no page: it counts the pages its
archive no longer has (a command removed or renamed), and `man install --clean` on the console
lists them and removes them after you type `yes`. Your own pages go in `/var/man/<topic>.txt`: `man <topic>` looks there
after `/sys/man`, `man` lists them as local pages, and no install touches them. See
[man/README.md](../man/README.md) and [man/man.txt](../man/man.txt).
