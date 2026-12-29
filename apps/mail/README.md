# mail: pmail, mail as a program

Reads, writes and sends mail, and syncs it with an IMAP server, on a Pico Plus 2 W. It runs without privilege on the second
core and never has the password: SOS keeps that and sends it (`man secret`). [The design](../../docs/design/mail-program.md)
is in the repository. It is called `pmail` while the firmware has a `mail` of its own; the two don't share accounts, so an
account that both use needs another name here.

It needs a firmware with the command `secret`, and root has to open `/sys/bin/native` for the user (`man native`). Root has
no mail.

```
pmail add work                                                   # asks for the servers and the address
secret add work imap.example.org:993 smtp.example.org:465        # as `pmail add` says it; asks for the password
pmail check work                                                 # logs in to both
pmail sync work
pmail                                                            # the reader; h lists its keys
```

| | |
|---|---|
| `pmail [read [<account>]]` | the reader; `$` in it syncs the open folder |
| `pmail add`, `check`, `remove <account>`, `pmail accounts` | the accounts; `remove` leaves the mail and the secret |
| `pmail sync <account> [<folder>]` | INBOX and Sent, or the folder named: what changed here goes to the server, then new mail comes |
| `pmail drafts <account>`, `pmail send <account> <draft>` | what is being written; show one, ask, and send it |

Use an app password if your provider has them. Mail and settings are in `/var/mail/<uid>`. Every 15 minutes, with a firmware
whose cron starts programs (`man cron`): `cron add every 15m -- native bin/pmail sync work`, with the program's own path,
`/var/bin/pmail` if root installed it.

## Building it on the board

With the package `cc`, 1.0.1 or later, installed for everyone. On a PC, `just packages` makes `apps/out/mail-<version>-source.tgz`;
copy it to the board, and there:

```
tar xf mail-1.0.0-source.tgz
cd mail-1.0.0-source/apps/mail
make
./pmail accounts
```

The first time takes some minutes; after a change `make` compiles only what the change touches. `make clean` removes what
it made.

## Building it on a Linux PC

This is how the package's own program is made: with the compiler and the C library built as cc's README
(`apps/cc/README.md`) says (its first two steps), from the top of the repository, or of cc's source package with this one's
files put into it:

```
apps/mail/build.sh ../tcc -O2 sdk/out/pmail
```

The licences of the C library and of the compiler's runtime, parts of which are in the program, are in `sdk/LICENCES.md`.
pmail's own is the GNU GPL, version 3 or later. `tests/` has its tests; `just test-sdk` runs them.
