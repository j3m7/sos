# `ssh board <command>`: design note

Status (2026-12-30): **steps 1, 2 and 4 are built** (the command and its status, messages apart, `ssh -t`); step 3 of §5 is not. §6 has the decisions.

## 1. What it is for

```
ssh sos2 uptime                         one answer, and back at the PC's prompt
ssh sos2 'df -h' && echo fine           the PC's shell goes by the board's result
ssh sos2 cat /sys/log/daemon.log > log  a file or an output, byte for byte
tar c site | ssh sos2 'tar x'           data into a command
```

`echo uptime | ssh -T sos2` works today, but gives no result: the PC can't tell whether the command failed.

## 2. What a line does

| On the PC | Linux | SOS as proposed |
|---|---|---|
| `ssh b cmd` | runs it without a prompt, a greeting or an echo, then ends | same |
| the status of `ssh` | the command's, 0 to 255; 255 if the connection fails | 0, 1, 2 or 127 (§3, decided); 255 is ssh's own, so also for a board that restarts |
| `ssh b 'a && b'`, `'a \| b > f'` | the remote shell's line | same: the line is one typed at SOS's prompt, with the operators once they are there |
| `ssh b ls '*.txt'` | the words are joined, and the remote shell expands `*` | same |
| `ssh b cat pic.jpg > pic.jpg` | exact bytes | same: no `\r` added, no control character replaced |
| `ssh b 'ls /x' 2> err` | messages and output arrive apart | same |
| `x \| ssh b 'cat > f'` | the command reads what is piped in | same (step 3) |
| `ssh b edit f` | "not a terminal", or a mess | refused, with the advice to use `ssh -t` |
| `ssh -t b edit f` | a terminal, and it works | same: a login that runs one line and ends |
| `ssh b sudo reboot` | sudo refuses: no terminal to ask for the password | same |
| Ctrl-C on the PC | ends `ssh`; the command may go on | the command ends (§4, decided) |
| `ssh b 'make &'` | goes on after `ssh` ends | refused: a background job ends with its session here |
| `ssh b` with 2 lines in one argument | runs both | refused, as is a line over 256 bytes: write a file and `ssh b sh file` |

## 3. The status

The shell knows for each line whether it failed, and whether it was typed wrong for SOS
([shell-operators.md](shell-operators.md) §2 and decision 7). The status is made from that:

- **0** the line went well;
- **1** a command ran and failed, was stopped, or the line couldn't start for a reason outside it (no memory);
- **2** the line is wrong for SOS: an option or a word it doesn't have. Nothing after it ran.
- **127** the command doesn't exist, as on Linux. Nothing after it ran.

So a script on the PC can tell "it failed" from "SOS doesn't have this". The shell knows both cases of a wrong line; that the
command is what is missing needs one more mark beside `shell_job_misused()`.

It is only as good as what the commands say, so it needs step 1 of the operators first. `ping` without an answer counts as
success until then.

## 4. How it runs

- **Same login, same rights.** The command runs as the user of the key, with the shell that user would get. Who may
  type a line may run it this way, and nobody else. The locked console has no part in it.
- **The session's shell gets the line** as if it had been typed, but shows no greeting and no prompt. When the line has ended, what
  it wrote is sent to its end, then the status, then the channel closes.
- **Without a terminal** the output isn't changed: it is what a `>` file would get. A command that asks a question,
  or needs the whole screen, is refused with "needs a terminal".
- **Messages go apart** without a terminal, as SSH's stderr data: what `2>` on the board takes, and nothing else. With `ssh -t`, a login or
  `ssh -T` with lines piped in there is one stream. SSH has one window for both, so a reader on the PC that stops taking the
  output holds up the messages too, as on Linux. On the board they share the session's one buffer and leave it in the order they were
  written. How the PC mixes them on its screen isn't promised. A command whose messages were cut fails, as one
  whose output was.
- **With `ssh -t`** the line runs as at the prompt, with questions, colours, full-screen programs and Ctrl-C, but no other line follows it: what
  is typed after it is dropped. `&` and Ctrl-Z are refused, as a job would end with the connection. A program that is open when
  the connection drops ends too, where a login's is kept. `ssh -t b attach d1` is the exception: the shell it gets back
  is a login's, and goes on as one.
- **The log** has the login as today. The line itself isn't logged, as it may hold a password.
- **A dropped connection** ends the command. It isn't kept for `attach`, which is for shells someone comes back to.
  A normal login that drops is still kept for `attach`, as today; a host test in step 1 holds both.
- **Slots.** It takes a session as a login does: 3 at once on the Pico 2 W, 6 on the Plus 2 W, and the memory of one. A PC
  that runs many in a row pays a whole login for each. OpenSSH can share a connection (`ControlMaster`), but SOS serves only a
  connection's first channel. That stays so.
- **A slow reader** (`ssh b cat log | less`, or lines piped into `ssh -T`) gets everything. The session keeps its slot until the PC's `ssh` says it has passed
  all on (it closes the channel), where a login's is cut off after seconds: `ssh` has its status by then, so a cut would go
  unnoticed. After an hour it is cut all the same. Root's `logout <n>`, a removed key and a restart end the wait, and cut
  what the PC hasn't passed on yet.
- **SFTP and scp** don't change. `scp -O` and `rsync` need a program of their own on the board, and stay refused.

## 5. Steps, one PR each

1. **The command and its status**, without a terminal, messages and output together. After step 1 of the operators.
2. **Messages apart** (SSH's second stream), after step 4 of the operators, which sorts them. *Built: 1.0 KB on the Pico 2 W, 1 KB of heap while such a command runs.*
3. **Data into the command** (`x | ssh b cmd`), for the commands that read a pipe.
4. **`ssh -t b cmd`** (decision 3). *Built, before steps 2 and 3, which it doesn't need: 192 bytes on the Pico 2 W.*

Each is useful alone. The flash and RAM of step 1 are measured with it; no buffer is planned. The tests are the server's
host tests and fuzzers, and one run on a board. `tools/board` can
then ask for a command's status instead of reading it from the text.

## 6. Decisions

1. **The numbers.** *Decided (2026-12-30):* 0 it worked, 1 it failed, 2 a wrong option or word, 127 no such command, as on
   Linux.
2. **When `ssh` ends early** (Ctrl-C, the PC sleeps, the network drops): *decided (2026-12-30):* the command ends too. On Linux it
   often goes on unseen. Here it would hold one of the few sessions.
3. **`ssh -t`** was to be measured on the Pico 2 W before it is built, and asked about again over about 2 KB. It costs 192 bytes.
4. **The order:** right after step 1 of the operators, without waiting for `&&` on the board. `ssh b a && ssh b b` works on the
   PC's side.
