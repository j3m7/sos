# chat: wall, chat and who

Messages between the people logged in: the console and each SSH shell. `chat.c` is pure C (it
uses only the shell, `termtext` and the C library) and is host tested (`tests/test_chat.c`).
The platform gives it the time through `chat_hooks_t` (`main.c`).

```
wall / chat line ──► post() ──► ring (16 messages)
                                   │  each shell, after its shell_poll():
                                   └─► chat_deliver(sh): what's new for it, as far as it fits
```

## Peers

Every live shell is a peer (`chat_register()`): `main.c` registers the console, `sshd.c` each
SSH shell when it starts, and unregisters it next to `shell_end()`. SFTP sessions have no shell
and aren't peers. A peer has:

- **a name:** for SSH, the user the login was made as (docs/design/users.md §6; pico-sshd keeps
  it in `ssh_session_t.auth_user`). Names go through `termtext_filter()`, are kept to one line
  and cut on a UTF-8 boundary. Messages show an SSH peer with its slot (`chat_who()`:
  "alice/2"), so two sessions of one user can be told apart.
- **an id,** unique per registration, so a message is never delivered back to its sender, nor
  to a later login that reuses the sender's slot.
- **a read position** (`next`, a message sequence number) and, while it's in the room, the
  sequence number it joined at, so it doesn't get chat from before it joined.

## The ring and delivery

Posting never writes to another session. `ssh_session_write()` waits (bounded) when a
session's output buffer is full, so writing straight into a slow client's session could stall
the main loop. Instead a message goes into a ring of `CHAT_RING` (16) messages, each
with its sequence number, sender id and name (copied: the sender may be gone by the time it's
delivered), time stamp, kind (wall, chat, join, leave) and text.

`chat_deliver(sh)` walks the ring from the peer's `next`. A wall is for every peer except the
sender. Chat, join and leave are for peers in the room since before the message. Each message
is broken into the reader's rows (`wrap()`, also when joining shows the last lines) and written
only if it fits in `shell_message_space()` together with the prompt redraw: the terminal's own
room, whatever a running job writes to. Otherwise delivery stops until a later pass. While the shell is in raw mode (a full-screen
program such as `edit` owns the screen, `shell_raw_mode()`), nothing is delivered; messages
wait in the ring as for a slow client. Output goes between `shell_hide_input()` and
`shell_show_input()`, like a log line: the typed line is cleared and redrawn after it (a secret
answer stays hidden), and during a job the message gets its own line.

**A full ring.** A pasted burst is posted in one `shell_poll()`, before anyone can receive it,
so overwriting freely would drop lines even for readers that keep up. So when a wall or chat
line would overwrite a message some peer hasn't had yet, and that message is younger than
`CHAT_WAIT_US` (2 s), the sender waits: `wait_for_room()` runs as a job, which also holds back
the rest of the sender's typed input, and posts once the readers have caught up or the
message is old enough. The job holds the text, so several can wait at once (`wall one &`,
`wall two &`). A stalled client therefore holds a sender back for at most 2 s. Ctrl-C
while waiting drops the message (and in the chat leaves the room). Joins and leaves never wait.

When a message is about to be overwritten, every peer that hasn't got past it yet is moved
past it, and if the message was for that peer, its `missed` count goes up. The next delivery
starts with `(N messages missed)`. So the count only covers messages that peer would have
seen.

## `chat`

Joining prints the last `CHAT_HISTORY` (5) chat lines still in the ring (none if it was given
back, see Memory) and who is in the room,
announces the join, and asks with `shell_ask_eof("chat> ")`. Each answer is handled and the
question asked again, so the room isn't a job, and the session's EOF and busy handling stay as
they are. A NULL answer (Ctrl-C), `SHELL_EOF` (Ctrl-D on an empty line) or `/quit` leaves.
When a session ends in the room, `chat_unregister()` announces that it left.

## Memory

The peer table is static: 608 bytes (four peers), 760 on the Plus 2 W (five). Every login is
registered in it and `who` reads it, so neither may fail for want of memory.

The ring (5.6 KB) is heap, tag `chat` in `mem`, and only while chat is in use (#1059):

- **Taken** by `ring_take()` before the first post: `wall`, joining `chat`, and a script's
  `sos.wall` (`chat_wall_from()`). It goes through `heap_alloc_or_reclaim()`, so it never takes
  the 64 KB a TLS handshake needs (core/heap.h). Without room, `wall` and `chat` refuse with
  `not enough free memory for the messages (6 KB)` and `sos.wall` returns `nil` and the same
  reason. Nothing else posts without the ring held: a chat line or a leave comes from a peer in
  the room, and a wall that has waited takes the ring again. `post()` asserts it.
- **Held** (`ring_held()`), however long, while anyone is in the room, or
  a peer hasn't had a message meant for it (`pending()`) or been told what it missed. Messages a
  peer would never get (a room it isn't in, or left) don't count.
- **Given back** by `chat_poll()` (each main-loop pass) `CHAT_KEEP_S` (60 s) after it stopped
  being held, and after the last message.
- **The cost of keeping unread messages.** A peer that doesn't read holds the ring until it
  does, so nothing is lost (the user's choice, 2026-12-06). The console gets nothing while
  locked, and its idle lock is on by default: after any wall from SSH or a script, the 5.6 KB
  stay taken until someone unlocks the console, which can be days. A client that has stopped
  reading holds it the same way (until its session ends, or the ring overwrites what it hasn't
  had and it reads the missed count).
- **History.** The 60 s keep lets someone who just left come back, or the next person join, and
  still see the room's last lines. After that they're gone with the ring: an empty room shows
  no history. A fresh ring starts empty, and every peer's read position starts at its head.
- **Lifetime.** A pointer into the ring lives only inside one call of `chat.c`: shells, jobs,
  SSH sessions and the Lua host hold a peer (static) and copies of text, never a message. All
  of chat runs on core 0's main loop (a script's wall is served there by `script_host.c`), and
  `chat_poll()` is called between those calls, so when it frees the ring nothing points into it.

Message text exists only in the ring: it's never logged or written to the card.
