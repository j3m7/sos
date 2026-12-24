# script: what scripts of any language share

Files that serve a script on core 1 and name no language (docs/design/micropython.md §3). Lua uses
them today; Python is to use the same ones, so a fix to a script's rights or to the checks on a
request is made once. They still include some of `src/lua`'s
headers (last paragraph); one of those, `lua_screen.h` for `script_screen_view.c`, brings in Lua's own
`lua.h`, which step 2 is to end.

| File | What it is |
|---|---|
| `script_rights.c` | who may start, stop and see a script, and the uid it runs as |
| `script_held.c` | the file or directory core 0 keeps open between a script's requests |
| `script_opts.c` | the options before a script: `-p`, `-s`, `-m <size>`; cron's too |
| `script_hash.c` | hashes and HMAC on core 0, in steps |
| `script_codec.c` | base64 and hex, on core 1 |
| `script_http_ask.c` | an HTTP request packed into the mailbox, and unpacked with every length checked |
| `script_net.c` | Wi-Fi scan, name lookup and ping |
| `script_mail.c` | mail: a page of a folder's messages, and messages moved to another folder. Nothing calls it yet |
| `script_mail_ask.c` | a move's request packed into the mailbox, and unpacked with every length checked |
| `script_health.c`, `script_health_table.c` | read-only tables about the board |
| `script_screen_view.c` | the full screen of a script: its rows and waiting keys |

Still in `src/lua` and shared in all but name: core 0's side (`lua_host.c`), the mailbox
(`lua_bridge.h`), the tables' format (`lua_info.h`), the screen's (`lua_screen.h`), and core 1's
side of the mailbox (`lua_core1.c`). They move next. `src/lua/README.md` describes how the parts work together.
