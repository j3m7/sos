# script: what scripts of any language share

Files that serve a script on core 1 whatever its language (docs/design/micropython.md §3). Lua uses
them today; Python is to use the same ones, so a fix to a script's rights or to the checks on a
request is made once. No file here includes an interpreter's header.

A language describes itself to core 0 with a `script_lang_t` (`script_lang.h`): its name, its task on
core 1, its memory and its prompt. Lua's is in `src/lua/lua_lang.c`. Whether a start is allowed, as whom the
script runs, and every request are the same code for all.

| File | What it is |
|---|---|
| `script_lang.h` | what core 0 has to know about a language |
| `script_host.c` | core 0's side: the command, the start and its gate, every request, output, the prompt, the stop. What it knows of a script is one structure, `job_t`, one for each that can run (`SCRIPT_RUNS`: 4 on a Plus 2 W, else 1). Which script asks comes from this list, never from the request |
| `script_bridge.h` | what the two cores share: the job, the request and its answer, the output ring |
| `script_core1.c` | core 1's side: every request, output, waiting, web requests, a job's result, the prompt's hand-over |
| `script_runner.c` | what core 1's runner reads for a script, with privilege: never through the script's own pointer |
| `script_info.c` | the records a table crosses in (`sos.mem` and others): the writer |
| `script_rights.c` | who may stop a script and see what it runs, and the uid it runs as: its starter's, root's too |
| `script_files.c` | the files a script opens itself and keeps open (`LR_FILES`), over `files/openfiles.c`; closed one a pass after its end |
| `script_held.c` | the file or directory core 0 keeps open between a script's requests. A module for a root script, and a script that runs as root with nobody there, must be root's alone: asked here, at each open |
| `script_opts.c` | the options before a script (`-p`, `-s`, `-m <size>`, `-f`; cron's too), and its arguments packed |
| `script_hash.c` | hashes and HMAC on core 0, in steps |
| `script_codec.c` | base64 and hex, on core 1 |
| `script_http_ask.c` | an HTTP request packed into the mailbox, and unpacked with every length checked |
| `script_net.c` | Wi-Fi scan, name lookup and ping, each script's own; the scan itself is shared |
| `script_health.c`, `script_health_table.c` | read-only tables about the board |
| `script_screen_view.c` | the full screen of a script: its rows and waiting keys |

Only `script_core1.c` writes core 1's half of the mailbox; a language calls it and names none of that
(`tools/lint-script-core1.sh`). Its variables, and any other that a script of every language has on
core 1, are marked `CORE1_STATIC_SCRIPT`: cleared before a start, as is the language's own part.

Still Lua's here: what core 0 allocates for a script counts as Lua's (`HEAP_LUA`), and `script_host.c` starts `/var/lua/autorun.lua`. `src/lua/README.md` describes how the parts work together.
