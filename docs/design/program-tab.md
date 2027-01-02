# Tab after a program's name: design note

Status (2027-01-01): **written** (#2253), and tried on a Pico Plus 2 W with the five programs of §6, as root and as a user.

## 1. The problem

Tab completes the words of the commands in the firmware from their tables. For a program it offered file names, whatever
the program takes. So `mail`, `irc`, `man`, `http` and `pkg` lost their words when they left the firmware.

## 2. Decisions (the user, 2027-01-01)

| Question | Answer |
|---|---|
| Who says it | A text file beside the program, read at each Tab. The firmware has no word of any program |
| Why not ask the program | Slower, and it would run code before Enter is pressed |
| Why not a line in `PKG` | The shell knows the program's name, not its package (`man` is in `base`), and would have to look through all of them. A file also serves a program that has no package |
| Nothing there | File names, as before |

## 3. Where it is

`/var/tab/<program>` for a program in `/var/bin`, `/home/<name>/tab/<program>` for one in `/home/<name>/bin`.

- **It is looked for beside the program that the name starts**, and nowhere else: a user's own `mail` doesn't get the words of the system's,
  and `sudo mail` is the system's, as when it runs.
- **A program typed as a path** (`./x`, `/home/bob/bin/x`) gets file names. So nobody's file reaches another user's line.
- **At most 2048 bytes.** A longer file, or one that can't be read, counts as none.

## 4. What is in it

A line has the words typed so far, a colon, and what may follow, with spaces between. `#` in front: a comment.

```text
# pkg
: install update available remove list info key pack build
install: -f --unsigned {file}
key: add! remove! new
key add: {file}
```

| Written | Tab offers |
|---|---|
| `word` | the word, and a space behind it |
| `https://+` | the word, with nothing behind it |
| `add!` | the word, to root only (in `sudo <line>` too) |
| `{file}` | file names, as after `cat` |
| `{/sys/man/*.txt}` | the files of that folder that have this ending, without it; `*` alone: all. No directories, and none that starts with a dot |
| `{/var/mail/%uid/_accounts/*}` | the same; `%uid` is the number of the user who pressed Tab, 0 in `sudo <line>` |

**Which line counts:**

- Words that start with `-` are left out on both sides: `install -f` is at the line `install`.
- Of the lines whose words are the first ones typed, the one with the most words; of two alike the first.
- **When more was typed than the line has**, only its `{file}` still counts: `pkg install a.tgz` and another file, but nothing after `pkg list x`.
- No such line: file names. So a file that wants nothing offered after its words has a line that starts with the colon.

**For later additions:** what SOS doesn't know in a line (another form in braces) is passed over, and the rest of the line counts. So a
newer file does no harm on an older SOS.

## 5. Limits and safety

- **Rights:** the file and the folders in it are read as the user who pressed Tab. A folder that this user can't list gives nothing, also in
  `sudo <line>`: a Tab never has root's rights before the password.
- **What is shown:** words are printable ASCII, 64 bytes at most; names from folders pass the test that file names pass, and both are
  escaped for the line as file names are. So a file can't send the terminal anything, nor put a second command on the line.
- **Work:** the main loop waits for a Tab. It reads one file, and at most 4 folders of 256 entries for a line, and never mounts a card.
- **Memory:** 4.5 KB of heap while it looks; about 1,000 bytes of stack more than a file name took. Measured on
  a Pico Plus 2 W: core 0's stack peaks at 5.6 KB of its 8 KB, and the answer is there 24 to 38 ms after the key (22 for a
  file name after a built-in command), over SSH.

## 6. In packages

An app's directory `tab/` has a file for each of its programs that wants one. It is packed without a line in `PKG.in`, as `tab/<program>`, and
goes to `/var/tab`, or to `~/tab` in a user's install ([packages.md](packages.md) §4). `mail`, `irc`, `http`, `man` and `pkg` have one.

## 7. Where the code is

- `src/shell/tabfile.c`: the file, in pure C. `tests/test_tabfile.c`, `tests/fuzz/fuzz_tabfile.c`.
- `app_words()` in `src/shell/complete.c`: what is offered. `tests/test_shell_line.c`, `tests/fuzz/fuzz_complete.c`.
- `shell_byname_app()` in `src/files/byname_fs.c`: the program and the file beside it. `tests/test_byname_fs.c`.
