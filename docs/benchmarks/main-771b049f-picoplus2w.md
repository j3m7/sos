# Benchmarks: main 771b049f

- Image: `SOS v0.2.0-1748-g771b049fac1e (771b049fac1e)`
- Board: Pico Plus 2 W; no card
- Run: 2026-12-28 19:35 UTC; it took 3.0 min
- Options: 3 samples of each; big file 4096 KB, text 1024 KB, directory of 1000 files, 50 small files, 250 messages

## How long each group took

| group | time |
|---|---:|
| lua | 3.0 min |
| **whole run** (with the upload of the test files and the cleanup) | **3.0 min** |

## Figures

The figure is the median of the samples; lowest and highest beside it.

| benchmark | unit | figure | lowest | highest | samples | better | what |
|---|---|---:|---:|---:|---:|---|---|
| `lua.start` | ms | 364 | 363 | 368 | 5 | lower | `lua -e 'print(1)'` |
| `lua.request` | us | 562 | 555 | 575 | 3 | lower | one sos.time() request to core 0, timed by the board |
| `lua.loop` | ms | 3,548 | 3,534 | 3,619 | 3 | lower | an arithmetic loop |
| `lua.loop_inner` | ms | 3,157 | 3,150 | 3,167 | 3 | lower | the arithmetic loop, timed by the board |
| `lua.string` | ms | 1,951 | 1,946 | 2,006 | 3 | lower | tostring, table.concat, gsub |
| `lua.float` | ms | 1,225 | 1,224 | 1,231 | 3 | lower | multiply-adds of doubles, timed by the board |
| `lua.table` | ms | 2,052 | 2,046 | 2,114 | 3 | lower | filling and summing a table of numbers, timed by the board |
| `lua.table_sram` | ms | 941 | 936 | 941 | 3 | lower | the same with the script's memory in SRAM (`lua -s`) |
| `lua.call` | ms | 423 | 419 | 423 | 3 | lower | function calls (a recursive fib), timed by the board |
| `lua.hash` | KB/s | 659 | 655 | 669 | 3 | higher | sos.hash sha256, 4 KB at a time |
| `lua.print` | KB/s | 206 | 194 | 207 | 3 | higher | `print` of lines to the terminal |
| `lua.start_cold` | ms | 380 | 360 | 429 | 3 | lower | `lua -e 'print(1)'` with core 1 parked |
