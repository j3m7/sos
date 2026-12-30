# web: a text browser

A browser for SOS in the manner of lynx: pages are fetched over HTTPS, laid out as text, and read
on the terminal with the links, headings and forms a page has. No pictures, no scripts, no style
sheets, no cookies.

```
web [<address or file>]              # on the board: the browser, full screen
web -d <address or file>             # the page as text, printed (all of it, its menus laid out): web -d example.org | more
lua web/web.lua [...]                # the same on a workstation (curl makes the requests)
lua web/tests/web.lua                    # its tests
```

Without an address it opens its own page of keys (`?` shows it again). What is typed at `g` is an
address (`example.org/page`, `https://...`), a file on the card (`notes.html`, `/home/alice/a.txt`),
or else words to search for.

## Keys

| Key | |
|---|---|
| Down, Up | the next or previous link on the screen, else a line down or up |
| `j`, `k` | a line down, up |
| Space or PgDn, `b` or PgUp | a screen down, up |
| Home, End | the top, the end |
| Tab | the next link, wherever it is |
| Enter or Right | follow the link; in a form: edit the field, tick the box, take the next choice, send |
| Left or Backspace | the page before, where it was left (a page that answered a form is asked for again only after a `y`) |
| `g`, `G` | go to an address or search; `G` starts from this page's address |
| `/`, `n` | find text on the page, find it again |
| `]`, `[` | the next, the previous heading |
| `m` | all the page's menus laid out, or folded again |
| `r` | fetch the page again |
| `=` | this page's address |
| `?` | the keys |
| `q` | quit |

The bottom row says where the chosen link goes. In a question, Enter answers, Ctrl-G leaves it and
Ctrl-U clears the line. Ctrl-C stops the browser, also while a page is on its way; what it was
showing stays in `~/.web` until the next start (SOS lets a stopped script do nothing more).

## What a page looks like

A terminal has 24 rows, and most pages start with more menu than that. So:

- **Menus are folded.** What a page marks as navigation (`<nav>`, or a block or list with
  `role=navigation`) is one line,
  `[+] Site (12 links)`. It is a link: Enter lays the menu out under a `[-]` line, and Enter there
  folds it again. `m` does it for all of them. A menu of four links or fewer is shown as it is.
  A form in a larger menu is folded with it, and its line says so: `[+] Site (12 links, a form)`
  (a site's search box is often there). Inside a form nothing is folded, so that what the form
  sends never depends on which menus are open; on a site that wraps the whole page in one form
  that means no folding at all. What was typed stays in its field when menus open and close. A
  menu with nothing in it but a title and buttons that do nothing here is left out.
- **A list of short links is a row**, the links a dot apart (`Archive · By email · About`), not
  a column of bullets. A row of more than 20 links folds like a menu (a page's list of languages).
- **A page is shown from its main part**, if it says where that starts (`<main>`, `role=main`);
  the bottom row says so, and Home goes to the page's top.
- **A picture's text isn't said twice**: when the line after it (its caption) says the same, the
  picture's line is left out. A linked picture with no text is `[image]`.
- Left out: what a page hides from screen readers (`aria-hidden`), and Wikipedia's `[edit]` marks.

## What to expect

- **It needs a Pico Plus 2 W.** The browser's own code takes 137 KB of a script's memory (166 KB
  with what an empty script holds), more than the 128 KB a script gets on a Pico 2 W, so its
  launcher asks for PSRAM (`#!/sys/bin/lua -p`, 2 MB). With a page of 1.4 MB shown it peaked at
  455 KB.
- **Speed** (Pico Plus 2 W, 2026-12-24, pages on the card): the first screen of a page is there
  in under a second after its download, and it can be read, scrolled and left while the rest is
  laid out, which takes long for long pages:

  | Page | Size | Lines | Laid out in |
  |---|---|---|---|
  | Hacker News' front page | 34 KB | 81 | 1.8 s |
  | the Lua manual | 365 KB | 7279 | 27 s |
  | Wikipedia, "Raspberry Pi" | 1.4 MB | 2583 | 46 s |

  The browser starts in about a second. Find runs over the lines on the card: 4 s for the whole
  Lua manual. From the net, `letsencrypt.org` showed its first screen 2.2 s after Enter, and
  the Wikipedia page above 8 s after (its download), whole after 55 s.
- **Many sites won't open at first.** A new board trusts no root certificates. A site under a root
  it lacks fails with "Not trusted. As root: tls roots add <host> (its root is missing)". Root runs that once at the
  shell, and the site and all others under the same root open from then on (SOS's docs/tls.md;
  the card holds up to 32 roots). "Root list not used; see 'tls roots'" is another matter: the card's
  approved roots couldn't be used, and the reason follows.
- **HTTPS only.** Nothing is ever asked for over plain http: an `http://` address, typed, linked
  or redirected to, is asked for as `https://`, and `=` shows the address the page came from.
- **Pages that are made by scripts show little or nothing**, as in any text browser. Wikipedia,
  documentation, news sites' text versions, forums and plain files read well.
- **No cookies**, so no logins, and no consent walls passed.
- **Forms** work: text fields, check boxes, radio buttons, choices, buttons, GET and POST. Enter in
  a form's only text field sends it. A choice steps through its options (the first 64). A page's
  first 100 forms and 200 controls work, with 64 KB of names and values in all; more are left out,
  as are controls outside any form. A text area is edited as one line. The answer to a POST must
  fit the script's memory.
- **Searching:** words typed at `g` go to FrogFind, frogfind.com (`SEARCH` in `web.lua`):
  DuckDuckGo's results from a site made for old computers, which opens what it finds through
  its own reader, as plain text. A prefix names another place: `!w words` is Wikipedia's
  search, `!m words` Marginalia (a small index of text-heavy sites; it may ask to wait two
  seconds and follow a link), `!d words` DuckDuckGo's own lite page, `!f words` FrogFind.
  DuckDuckGo answers some networks, and anyone who asks often, with a picture puzzle, which
  can't be done here; that is why it isn't where plain words go. Mojeek and Brave Search ask
  for scripts and can't be used (tried 2026-12-24).
- **Text:** UTF-8, ISO-8859-1/15 and Windows-1252. A page in another charset is read as UTF-8 and
  says so. Wide characters (East Asian) take two columns. Text is wrapped at the terminal's width,
  100 columns at most.
- **Not shown:** pictures (a picture's `alt` text is, in brackets), frames (as a link), tables as
  tables (a row is a line, its cells a blank apart), what a page hides with `hidden` or
  `display:none` in a tag's own style.
- **Size:** a page of up to 4 MB. Pages are asked for gzip-compressed where the firmware can decode that (SOS's
  `sos.http` option `gzip`; an older firmware sends for them as they are), and an answer
  compressed any other way can't be read; anything
  but text is refused with its type: `fetch` saves it.
- **Redirects** are followed, 6 at most, to https only. A `<meta>` refresh is shown as a link.
- **A page from the net can't open a file on the card**; a file on the card can link to the net.

## How it works

A page is far larger than its text, and its text can be larger than a script's memory, so nothing
is held whole:

- `sos.http.download` writes the page to the card (`~/.web/<n>.htm`).
- It is read back 8 KB at a time. `html.lua` turns the pieces into text and tags, whatever
  way the page was cut; `render.lua` lays those out as lines for the terminal's width;
  `store.lua` writes the lines to the card 32 to a block (`<n>.txt`), and the links' addresses
  beside them (`<n>.lnk`, and `<n>.anc` for the places `#fragments` name). In memory are each
  block's place in its file and the few blocks last read.
- The screen shows lines as soon as they exist: a piece is laid out between two keys, so a long
  page can be read, and left, while the rest is still coming.
- A line is its text with marks in it that say how what follows looks and which link it belongs
  to (`render.lua`'s head has the format). A form control is a link whose text is drawn from
  the control's value.
- The last 4 pages keep their files, so Left returns at once and where the page was left; older
  ones are fetched again. If the terminal's width changed, a page is laid out again from its
  source on the card, and what was typed into its forms is put back. `~/.web` is emptied when the
  browser starts and when it ends with `q`.

| File | |
|---|---|
| `web.lua` | the screen, the keys, the history |
| `page.lua` | fetching, redirects, what a response is; a page being laid out, its links, fragments, forms, find |
| `html.lua` | the tokenizer: tags, attributes, entities, comments, `script` and `style` dropped |
| `render.lua` | layout: wrapping, headings, lists, `pre`, quotes, table rows, links, form controls |
| `store.lua` | lines on the card |
| `text.lua` | columns, charsets |
| `url.lua` | addresses: resolving a reference (RFC 3986), form data |
| `host.lua` | `sos` on a workstation (not installed on a board) |

`html.lua`, `render.lua`, `text.lua` and `url.lua` are plain Lua; the others use `../files/fs.lua`
for files, and `sos.http.download`, `sos.http.post`, `sos.mem` and `sos.screen`.

**Hostile pages.** A page is somebody else's data. `web/tests/web.lua` has a case for each of these,
and `tests/launch.lua` runs the whole browser against such pages:

- Nothing in it is run.
- What it can make the browser hold is bounded: a tag longer than 16 KB is dropped, an address
  longer than 2000 bytes is no link, a line is cut after 4 KB whatever its width on the screen,
  lists nest 12 deep, forms and their values have the limits above (a field's hint is cut to 40
  columns, a button's or an option's label that never ends is given up after 16 KB), and a name
  that is no entity is not remembered. The layout's work is the same for each line however long a word or a line is.
- What reaches the terminal is text. Control characters, escape sequences' first byte, bidi marks
  and the like are removed from the page's text, its title, its links' addresses and what its
  forms show; whatever a line still held is removed again where lines are stored.
- The files in `~/.web` are named by the browser, by number: nothing a page or a server says (an
  address, a title, a header) names a file.
- A page from the net can't open a file on the card, and nothing is asked for without https.
