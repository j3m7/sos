# Benchmarks: main 771b049f

- Image: `SOS v0.2.0-1748-g771b049fac1e (771b049fac1e)`
- Board: Pico 2 W + Adalogger; no card
- Run: 2026-12-28 19:31 UTC; it took 2.6 min
- Options: 3 samples of each; big file 4096 KB, text 1024 KB, directory of 1000 files, 50 small files, 250 messages

## How long each group took

| group | time |
|---|---:|
| lua | 2.6 min |
| **whole run** (with the upload of the test files and the cleanup) | **2.6 min** |

## Figures

The figure is the median of the samples; lowest and highest beside it.

| benchmark | unit | figure | lowest | highest | samples | better | what |
|---|---|---:|---:|---:|---:|---|---|
| `lua.start` | ms | 44.9 | 42.0 | 52.3 | 5 | lower | `lua -e 'print(1)'` |
| `lua.request` | us | 460 | 459 | 462 | 3 | lower | one sos.time() request to core 0, timed by the board |
| `lua.loop` | ms | 2,918 | 2,917 | 2,979 | 3 | lower | an arithmetic loop |
| `lua.loop_inner` | ms | 2,860 | 2,860 | 2,862 | 3 | lower | the arithmetic loop, timed by the board |
| `lua.string` | ms | 1,325 | 1,312 | 1,364 | 3 | lower | tostring, table.concat, gsub |
| `lua.float` | ms | 1,137 | 1,136 | 1,144 | 3 | lower | multiply-adds of doubles, timed by the board |
| `lua.table` | ms | 974 | 968 | 977 | 3 | lower | filling and summing a table of numbers, timed by the board |
| `lua.call` | ms | 356 | 355 | 356 | 3 | lower | function calls (a recursive fib), timed by the board |
| `lua.hash` | KB/s | 875 | 765 | 915 | 3 | higher | sos.hash sha256, 4 KB at a time |
| `lua.print` | KB/s | 267 | 258 | 269 | 3 | higher | `print` of lines to the terminal |
| `lua.start_cold` | ms | 54.8 | 49.6 | 57.7 | 3 | lower | `lua -e 'print(1)'` with core 1 parked |

## Left out

- `lua.table_sram`: no PSRAM: lua.table is in SRAM
