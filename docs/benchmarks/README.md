# Benchmarks, release by release

How fast each release of SOS is at what a person waits for: an SSH login, a keystroke's echo, an
SFTP transfer, a download, a mail sync, file commands on the card, Lua, a boot. One run of
`tools/board/bench.py` per release and board, kept here, and below a log of what changed from
each release to the next.

[Board benchmark run](../development.md#board-benchmark-run) in the development guide says what
each figure measures, how a run is made and how two are compared.

## What is here

For each run, two files named `<release>-<board>`:

- `.md`: the run as a page. The image, the board's type and its card, the date (UTC), how long
  the run and each of its groups took, and every figure with its lowest and highest sample.
- `.json`: the same record as `bench.py compare` reads it, so that a later release can be
  compared with this one.

Neither names a board or its network: no serial, address, host name or mail account, and
nothing a board printed beyond the figures.

## Adding a release

1. Make the run on the board the last release was measured on, with the same options
   ([the steps](../development.md#comparing-two-releases)), writing to
   `docs/benchmarks/<release>-<board>`.
2. Compare it with the last release's run:
   `tools/board/bench.py compare --markdown docs/benchmarks/<last>.json docs/benchmarks/<this>.json`.
3. Add a section at the top of the log below: the table, and under it a few lines on what moved
   and why (the changes that explain it, by what they are). A `noise` row is not a change: run
   again before writing about it.
4. A figure that got worse without a reason is a finding: open an issue for it and link it from
   the section.

## Log

No release has been compared yet: the first entries are v0.1.0 and the main that follows it.
