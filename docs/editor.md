# Editor, pager and manual pages

`edit`, `less` and `man` are programs of a Pico Plus 2 W, from the package `base`
([commands that are programs](files.md#commands-that-are-programs)). `more` and `man install` are in every image.

## Editor

`edit <file>` opens a file of up to 128 KB in a full-screen editor,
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
- While the editor runs on the console, log messages wait (the status bar counts them) and appear
  when it quits; `wall` and `chat` messages wait too.
- It opens what its user may read and saves what they may write: most files under `/sys` and `/var/conf` only as root.

The keys and details are in the manual page [man/edit.txt](../man/edit.txt) and
[`src/edit/`](../src/edit/README.md).

### Opening the editor from a program

For developers: a command or a full-screen view can open the editor on text of its own (a note) and get the text back, through `src/edit/fsedit.h`. The program supplies two
callbacks and the editor does the rest: keys, the screen, the message line, search and replace,
the clipboard.

```c
static void draft_save(fshost_t *h, fsedit_t *v, void *arg, char *buf, size_t cap) {
    size_t pos = 0, n;                      // Ctrl-S: the text, a piece at a time
    while ((n = editor_export(fsedit_editor(v), &pos, buf, cap)) > 0)
        my_store(arg, buf, n);
    fsedit_saved(v, true, "draft saved");   // or false and why: the text stays "modified"
}

static void draft_closed(void *arg, int ended, bool cancelled) {
    // ended: FSEDIT_SAVED and FSEDIT_DISCARDED flags; neither when nothing was changed
    my_free(arg);
}

static const fsedit_client_t draft_client = {.save = draft_save, .closed = draft_closed};

// From a view's key handler, over that view:
fsedit_why_t why;
fsedit_t *v = fsedit_new(&draft_client, my_state);
if (v && fsedit_open_text(v, "draft", text, len, MY_MOST_BYTES, &why) && fsedit_show(v, h))
    return;                                 // the host owns it now; `closed` comes later
fsedit_discard(v);                          // not shown: still ours; say fsedit_why_text()
```

- **A command** (not yet full screen) takes the host first, `fshost_new()`, then does the same
  and ends with `fsedit_run(v, h, sh)`: that is `edit` (`src/edit/edit.c`), whose `save` writes
  the file.
- **A view that opened it** also gets the `ended` flags as its `result` from the host, after
  `closed`, and is redrawn.
- **Memory:** the text plus up to 32 KB of typing room, all taken at once when it opens, and
  never from the 64 KB the heap keeps for TLS. A refusal carries the sizes (`fsedit_why_t`).
- **A file too big for a buffer** in the program: `fsedit_open()` returns the editor's own
  buffer to read into, then `fsedit_opened()`.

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
[-vinq] <text>` (fixed strings), `head [-n <n>]`, `tail [-n <n>]` and `wc [-lwc]` (`dmesg | grep wifi`,
`cat /log/sos.log | grep error | more`, `help | wc`). They run as the command prints, so only
what they let through counts against the pager's 32 KB, and `head` stops the command once it
has its lines. Their pages are [grep](../man/grep.txt), [head](../man/head.txt),
[tail](../man/tail.txt) and [wc](../man/wc.txt); the design is in
[design/shell-pipes.md](design/shell-pipes.md).

## Manual pages

`man` lists the manual pages and `man <topic>` reads one in the pager (on a Pico 2 W: `ls /sys/man`, and `more /sys/man/<topic>.txt`): one page per command,
written in [`man/`](../man/README.md) and kept on the SD card as `/sys/man/<topic>.txt`. `man install` fetches them from this repository on GitHub over
HTTPS, matching the firmware's commit, from any shell. Without the network, as root:
`tools/man-install.sh root@<host>` copies the archive over SFTP to `/var/conf/man.tgz`, runs
`man install --from /var/conf/man.tgz` (it takes a file only from `/sys` or `/var/conf`, where only
root writes) and `rm /var/conf/man.tgz` over SSH, and fails unless the board says the pages were
installed. The archive is checked whole
before any page is written, so a failed download or a bad archive installs nothing (#991). A
complete install keeps its archive as `/sys/man.tgz` and removes no page: it counts the pages its
archive no longer has (a command removed or renamed), and `man install --clean` (root)
lists them and removes them after you type `yes`. Pages root adds go in `/var/man/<topic>.txt` (root's directory): `man <topic>` looks there
after `/sys/man`, `man` lists them as local pages, and no install touches them. See
[man/README.md](../man/README.md) and [man/man.txt](../man/man.txt).
