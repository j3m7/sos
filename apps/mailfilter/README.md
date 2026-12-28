# mailfilter: mail into folders, by rules

Sorts an account's INBOX by the rules in `~/mailrules.lua` ([example.lua](example.lua)).

```
mailfilter work                  # what it would move, and by which rule
mailfilter work --apply          # move it; the server follows at the next `mail sync`
mailfilter work --apply --all    # also the messages an earlier run left in the INBOX
```

It needs an SOS with `sos.mail` (sos #1645): a Pico Plus 2 W's, as a Pico 2 W's has no mail since 2026-12-27. Run it as the user whose mail it is: a script root
starts has no mail. Tried on 2026-12-24 with a few messages in a test folder on a Pico 2 W, an earlier
version on a Pico Plus 2 W. A large INBOX and a run from cron haven't been tried on a board; on a PC, with
small headers, it went through 20,000 messages in the 128 KB of Lua memory a script gets on a Pico 2 W.

- **4 minutes a run** with `--apply`, so that a scheduled run ends in time: it says when there are
  more. `--all` has no such limit.
- **Left alone:** a message whose header is over 16 KB (a normal one has under 10).
- **A folder SOS refuses** (a name that isn't on the server) keeps its messages waiting, and each run reads
  them again first: put it right soon, or four minutes' worth of them hold up the newer mail.
- **Tried again by the next run:** messages whose move SOS refused, and those that couldn't be read. The
  run then ends with an error.
- **Too big for the memory:** on a Pico 2 W, a message with more than about 140 recipients (measured) stays
  where it is; it isn't lost. The run goes on without an error, the next one tries again, and it says:
  `1 left alone: not enough memory; the next run tries again`.

## Rules

The file returns a table with each account's rules. The first rule whose tests all hold decides.

| Field | Holds when |
|---|---|
| `from`, `to` | an address is `"ana@x.org"`, in the domain `"x.org"` or one under it, or in exactly `"@x.org"`. `to` includes Cc. The name beside an address is ignored: anyone can write one |
| `subject`, `list` | the subject, or the List-Id, contains the text |
| `header = {"Name", "text"}` | a header field of that name contains the text, encoded words decoded |
| `match = function(m)` | it returns true: `m.from`, `m.to` (lists of addresses), `m.subject`, `m.list`, `m.headers` (each name in lower case, with a list of values as they were sent) |

A `match` function that fails ends the run, so allow for odd mail: `m.from` can be empty, a header missing.

Case doesn't count, in Latin, Greek and Cyrillic letters. `from`, `to`, `subject` and `list` also take a list: any of it will do. A rule ends in
`move = "Folder"`, as `mail folders` shows it, or `keep = true`, which leaves the message in the
INBOX. The folder must exist on the server: SOS can't create one.

`folder = "Name"` beside an account's rules sorts that folder and not the INBOX.

## On a schedule

A script, `~/bin/mailsort`, marked to run (`chmod +x`):

```
mail sync work
mailfilter work --apply
mail sync work
```

and `cron add every 1h -- sh /home/<you>/bin/mailsort`. The first sync brings the mail, the second
sends the moves.
