# An IRC client: design note (#949)

Status (2026-12-24): **built**: `irc`, `irc setup`, `man irc`, in the firmware.

**Since 2026-12-29 the firmware has no IRC client** (#1886). `irc` is a program, [apps/irc](../../apps/irc/README.md), for a Pico
Plus 2 W. It uses the session and the conversations written for the client described here. This note is the built-in
client's and doesn't describe the program, which differs: it isn't ended when its SSH session drops (row 1: it stays
connected in the detached shell, until `attach` picks it up or it is killed), keeps a stored secret's name in its settings instead of a sealed password (§4), has no list of
conversations (row 5) and keeps 32 KB of lines. It reads an old `~/irc.conf` but for its password.

## 1. What it is

A full-screen IRC client for one network at a time, in the shell. It is connected only while the
command runs: leaving it, or the end of the SSH session, closes the connection.

**Out of scope:** staying connected in the background, keeping the conversation on the card,
coming back to a running client (`attach`), file transfer (DCC), several networks at once, a
server password (PASS), joining channels by itself.

## 2. Decisions

| # | Question | Answer |
|---|---|---|
| 1 | Connected in the background? | **Taken (the user's, 2026-12-04):** no. A dropped SSH session leaves its shell detached with its command running; `irc` sees that and ends |
| 2 | TLS | On port 6697, the certificate checked as for every other client; plain TCP only on request (`-p`, or in `irc setup`) |
| 3 | Login | SASL PLAIN, and only over TLS. A session given a password logs in with it or fails: it never goes on without the account, which could show the user under a name that isn't protected |
| 4 | Who we say we are | The nickname, and nothing else: it is also the user name and the real name IRC asks for. CTCP questions (VERSION and the like) aren't answered |
| 5 | The screen | One window for all conversations, each line with its channel, over the typed line. Not the toolkit's list (`edit/list.h`), which cuts rows at the edge and takes letters as keys. The list of conversations is one |
| 5a | Where a typed line goes | To the current conversation, which only the user changes: by a command or a key, or by getting into the channel of their last `/join`. A refusal ends that `/join`, and so does a line said in the current conversation. It doesn't change under a line being typed, unless there was no conversation yet. A stranger's message, a join the server makes, or a late answer never does, so words meant for one place don't go to another |
| 6 | Settings | A file of the user's, `~/irc.conf`, private to them; root's is `/var/conf/irc.conf`. Not in the feature record: flash there is scarce, and these are a user's, not the board's |
| 7 | The password | Sealed in that file as mail accounts' are (§4), or asked for each time |
| 8 | How many | One `irc` on the board at a time: a connection takes about 40 KB while it opens, and two of the three TLS slots are all that users have |
| 9 | Build option | `SOS_FEATURE_IRC`, on by default |

## 3. What a server can do

Everything from the server is untrusted.

- **What it can fill** is fixed: one line of 510 bytes (more is dropped as it comes, tags in
  front too), 8 KB of shown lines (the oldest go), 16 conversations (of which strangers open 8
  at most), the answer to one PING.
- **What reaches the terminal** has been through `irc_plain()`: formatting codes out, then
  `termtext_filter()`, which replaces control characters, invisible ones and those that change
  the direction of text. The screen layer checks again when it draws.
- **What it can make the client do**: answer PING, note a nickname, a join or a part. Nothing
  else is answered.
- **Time:** 60 s for the login; 2 minutes of silence, then a PING, then 60 s. Bytes that never make
  a line don't count as life.
- **A flood** is taken 1 KB and 32 lines a pass at most, however short the lines. When the shown
  lines are full, a quarter of them goes at once, so a pass moves the 8 KB at most a few times and
  not once for each line. New lines start a frame only when the last one is out, and at most every
  100 ms, so the typed line and the other sessions go on.
- **What it can't hold up:** the client's own PING, like its answer to the server's, needs no room
  in the queue of typed lines.

What the client sends waits in 1 KB and goes out five lines at once, then one every 2 s: RFC 2812
(§5.8) lets a server close on a client that is 10 s ahead, at 2 s a line.

## 4. The settings file

Lines in a fixed order, each with one spelling (`irc_conf.h`), so a file that reads is one the
board could have written. It is written beside the old one and renamed over it.

The password is sealed with AES-256-GCM under a key derived from mail's base key and the owner
secret, with an `info` of its own (`MAILKEY_IRC` of `mailkey_derive()`), and bound to the user, the
server, the port, TLS and the account:

- the card alone doesn't give it, nor does another board;
- `config reset` ends it, like the mail passwords;
- a file changed to name another server, or copied to another user, no longer opens it.

Then `irc` says so and asks. An image without `MAIL` has no such key, so it always asks.

## 5. Cost

Pico 2 W, debug preset, against main 29a7968e:

| | Flash | Static RAM |
|---|---|---|
| The command | 19.0 KB | 16 bytes |
| Its settings | 5.6 KB | none |

While it runs it takes about 20 KB of heap of its own on an 80-column terminal, by the sizes of its
blocks: its state 7.9 KB, the lines 8 KB (in PSRAM on a Plus 2 W), the full-screen host 3.8 KB, and
2.2 KB more while the list of conversations shows. The connection comes on top: TLS peaks at about
40 KB while it opens (`tls_admit.h`), which is why it needs 64 KB free to start. *The total isn't
measured on a board yet.*

## 6. Tests

Host tests for each file, against a scripted server; `irc_view.c` on a terminal emulator; the
command over a fake connection with the real full-screen host. Fuzzers: messages, the session
with any server, the client and its screen with any server and keys, the settings file. The same
code was also run against ergo on a loopback port: TLS, SASL with the right and the wrong password,
a taken nickname, private messages, a burst, a flood, the server's own PINGs, its end.
