# mail: mail as a program

Reads, writes and sends mail, and syncs it with an IMAP server, on a Pico Plus 2 W. It runs without privilege on the
second core and never has the password: SOS keeps that and sends it (`man secret`). The design is
`docs/design/mail-program.md` in the repository. An account set up in the firmware's `mail`, which
is gone, is added again here. The manual page is [man/mail.txt](man/mail.txt): `man mail` has it where root installed the
package. A card may still have the page of the old built-in `mail`, and that one would be shown: root removes it with
`man install --clean`.

It needs a firmware with the command `secret` and without a built-in `mail` (with one, `pkg` refuses the package), and root
has to install it, for everybody, or to open `/sys/bin/native` for the user (`man native`). Root has no mail, as root has no secrets.

**Before 1.1.0 it was called `pmail`.** After the upgrade, change what starts it by that name: cron entries (`cron` lists yours) and
scripts. Accounts, mail and secrets stay as they are.

**Before the version after 1.1.0 is installed**, each user of mail removes the old answers to "delete it for good?", once for each
account (here `work`; `id` shows the number of the user):

```
rm /var/mail/1000/_state/work/requests/*.purge
```

Up to 1.1.0 a delete in Trash that was answered with yes wasn't done on the server, and the yes stayed. The next version does it, and
without this step it would also do the old ones, at its first sync of Trash. Messages that wait to be moved aren't affected. "No
such file" means that there is nothing to remove. To delete one of these messages after all: `u`, then `d` and yes.

```
mail add work                                                   # asks for the servers and the address
secret add work imap.example.org:993 smtp.example.org:465        # as `mail add` says it; asks for the password
mail check work                                                 # logs in to both
mail sync work
mail                                                            # the reader; h lists its keys
```

| | |
|---|---|
| `mail [read [<account>]]` | the reader; `$` in it syncs the open folder |
| `mail add`, `check`, `remove <account>`, `mail accounts` | the accounts; `remove` leaves the mail and the secret |
| `mail sync <account> [<folder>]` | INBOX and Sent, or the folder named: what changed here goes to the server, then new mail comes |
| `mail drafts <account>`, `mail send <account> <draft>` | what is being written; show one, ask, and send it |

Use an app password if your provider has them. Mail and settings are in `/var/mail/<uid>`. Every 15 minutes, with a firmware
whose cron starts programs (`man cron`): `cron add every 15m -- native bin/mail sync work`, with the program's own path,
`/var/bin/mail` if root installed it.

**Memory:** it takes 1.4 MB. If that isn't enough, it says so and nothing is lost:

- of a message with more than about 0.6 MB of text (0.35 MB in a folder of 2,000) it shows the start, and says that;
- a draft of more than about 190 KB in a script that isn't Latin isn't sent ("not enough memory"), and stays. Whatever the editor in
  `mail` can hold (128 KB) goes. `native -m 2M /var/bin/mail send <account> <draft>` gives it more, with the program's own path.

## Building it on the board

With the packages `cc`, 1.2.0 or later, and `libscreen`. On a PC, `just packages` makes `apps/out/mail-<version>-source.tgz`;
copy it to the board, and there:

```
tar xf mail-1.1.0-source.tgz
cd mail-1.1.0-source/apps/mail
make
./mail accounts
```

The first time takes 13 minutes; after a change `make` compiles only what the change touches. `make clean` removes what
it made.

## Building it on a Linux PC

This is how the package's own program is made: with the compiler and the C library built as cc's README
(`apps/cc/README.md`) says (its first two steps), from the top of the repository, or of cc's source package with this one's
files put into it:

```
apps/mail/build.sh ../sos-cc -O2 sdk/out/mail
```

The licences of the C library and of the compiler's runtime, parts of which are in the program, are in `sdk/LICENCES.md`.
mail's own is the GNU GPL, version 3 or later. Its tests are in `apps/mail/tests`; in the repository
`just test-sdk` runs them.
