# man: the manual pages

One plain-text page per command, `man/<topic>.txt`, read on the board with `man <topic>`
(`man` alone lists them), and rendered into [`docs/commands.md`](../docs/commands.md) as the
command reference, so each command is documented once. The firmware holds no page: they live on the SD card in `/sys/man`, put
there by `man install` on the board, which downloads `man/pages.tar.gz` from this repository
on GitHub (the commit the firmware was built from, and nothing else), or by
`tools/man-install.sh root@<host>`, which builds an archive of this checkout's pages and copies it over SFTP as root to
`/var/conf/man.tgz` and runs `man install --from /var/conf/man.tgz` (then `rm`) over SSH.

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
- After adding or changing a page, run `tools/man-bundle.sh` (bash and python3): it checks the
  pages and rebuilds `docs/commands.md` (`tools/man-docs.py`), which is committed. The host tests
  (`just test`) fail while it is out of date or a page breaks a rule above.
- `man/pages.tar.gz` is rebuilt for a release only (`tools/man-bundle.sh --archive`,
  [docs/releasing.md](../docs/releasing.md) step 0): leave it out of a pull request that changes a
  page. Between releases it can be older than the pages here. The archive is a reproducible gzipped ustar of the pages (`tar tzf` lists it); the
  check compares its tar, not its gzip bytes, so another gzip version doesn't make it fail.
- Every page in the archive carries one date: that of the commit the checkout was on when the
  pages last changed, so pages unpacked by hand (`tar xf`) are dated about when they were
  written. A rebuild with no page changed keeps the archive and its date as they are.

## On the board

`man install` downloads the archive to the card first, then checks all of it (gzip's check
sum, the tar, each entry: a plain file `<topic>.txt` at the top level) before it writes a
page, so a failed download or a bad archive installs nothing (#991). Then it stages each page
in `/sys/tmp` and moves it into place when it is complete, and says how many pages it
installed. It works from any shell: `/sys` is otherwise changed only by root, but the
source is fixed in the firmware. `man install --from <file>` (root, since it names the
source, and only a file in `/sys` or `/var/conf`, where only root writes) reads the archive from
that file on the card instead, and leaves the file there.
`man <topic>` pages the file through `more`'s pager (`src/edit/view.c`), so a page
can't send the terminal a sequence. See `src/man/man.c`.
