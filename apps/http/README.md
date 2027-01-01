# http: the command as a program

The `http` that SOS has as a command of its own, made from the same source ([`src/net/http.c`](../../src/net/http.c)) as a program for a
Pico Plus 2 W. Words, messages and results are the same, so `man http` holds, but for what is below. It runs without privilege, with the
rights of whoever starts it: what a server sends is read there. Names, TCP, TLS and the check of the certificate stay SOS's.

As long as the firmware has an `http` of its own, that comes first, which `pkg install` says too, and the program is started by its path,
`/var/bin/http`. It needs the package `libc`.

**What is different**

- **The last line but one** doesn't say how much memory TLS took: programs aren't told.
- **No line in the log** for a request.
- **A connection that ends early** may be said in other words. SOS takes the request and sends it while the program already waits: what is
  lost then is said as an answer that didn't come. One that ended before the program wrote is said as "sending the request: ...", where
  SOS's own may say that the answer didn't come.
- **Ctrl-C** ends it where it is. Up to 4 KB of the answer that had come and weren't printed yet are lost.
- **A pattern** (`*`) in the text of `post` may stand for more names than fit in a line of 256 bytes: SOS's own refuses that, the program
  sends them.
- On a firmware from before it, the handshake's time is 0, the certificate's end is `?`, and of a root that is
  missing nothing more is said than the error.
- On a firmware without the call `SOS_CALL_OUTPUT_CUT`, a command behind it (`http get ... | <command>`) and a file (`> <file>`) aren't told when
  the answer broke off. Its exit status is 1 there too.

## Building it

On a PC: `just packages` makes the package. `apps/http/build.sh` makes the program, after `sdk/tools/build-cc.sh` and `sdk/tools/libc.sh`.
Two files are only the program's: `conn.c` has the firmware's connections by a program's calls, and `host.c` its shell. The command's tests
(`tests/test_http_cmd.c`) run over both the built-in command and the program; `tests/test.sh` tries the finished program in the emulator.
