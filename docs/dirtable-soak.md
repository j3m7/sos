# The directory tables' soak (dev-1, 12 hours or more)

This soak checks the tables (#1008, [design](design/dir-table.md)) on a real card before a release
ships them (§11 phase 5; §12 decisions 9, 13 and 14). It runs on dev-1 with its own encrypted card, so every
scan, table build and lookup goes through the read-ahead (#1007) and the card's decryption layer,
which the host tests (a plain RAM disk) don't have. The image is Debug: the self-check (§9.4)
repeats every table answer with a scan, and a difference logs a line and drops every table.

This page is the procedure: each step gives the command, what you should see, and when to stop.
`tools/board/dirtable-soak.py` does the loop. It keeps its own model of the directory, checks
every answer against it, compares the whole listing every 300 operations, and records memory and
the tables' counters every 10 minutes in a CSV.

**Never run `sd format` on dev-1**, not even to see it refused: the card is dev-1's own and its
data stays.

## Pass and fail

The soak passes when all of these hold at the end:

- the loop ran at least 12 hours and reached all of these counts (the fill before the loop
  doesn't count; the idle and unmount pauses of steps 9 and 10 count toward the hours):
  - 27,000 operations;
  - 1,000 creates and deletes in the big directory (`big-create` plus `big-delete`);
  - 30 cron fetches, each ending `ok` in `/sys/log/daemon.log`;
  - 50 comparisons of the whole listing (`compare`);

  so the hours go on until the last count is reached;
- 0 mismatches: the script's model and the card agree, and the self-check logged no line;
- 0 resets: `uptime history` shows no boot after the flash;
- `sd check` is clean, before and after;
- the tables' heap (`HEAP_DIRTABLE`) peaked at no more than 32 KB, and it was 0 after the
  15-minute idle;
- with the removal trace: `sd fsops` shows 0 mismatches, 0 refused, not latched;
- memory shows no trend: `heap_used` in the CSV at the end is about where it was after the first
  hour, give or take one table's size.

Any failure means: stop, keep the board as it is, report the script's FAIL line and the logs on
#1008, fix it, and start again from the beginning with a new state file. A soak is not resumed
across a fix.

## Before

1. Take dev-1 for the whole run, about 14 hours with the setup and the end, longer if a count
   is slow. `lock.sh` takes `--expect` up to 24 hours; extend it later if needed (step 6):

   ```
   tools/board/lock.sh take --board dev-1 --who <you> --expect 16h --pr <phase 4's PR> --note "dirtable soak"
   ```

   Name the board in every `lock.sh` call and in the script (`--board dev-1`): once more than one
   board is shared, the tools refuse without it. Expect `took dev-1`. If it's held, wait (`--wait`) or ask its holder; never take it over.

2. Build the soak image from a committed tree (main, with phase 4 merged): Debug, the tables in,
   the test commands for `sd dirtable` and `sd rbench`:

   ```
   git status --short   # must print nothing
   just build-in build-dirtable -DSOS_FEATURE_DIRTABLE=ON -DSOS_TEST_COMMANDS=ON && tools/flash.sh build-dirtable/sos.bin
   ```

   Expect the flash to finish with the board rebooting. Wait for the console prompt.

   For a run that should also name every removal FatFs makes, add the removal trace
   (`-DSOS_FSOPS_LOG=ON`, [development.md](development.md#test-build-fatfs-removal-trace)).
   Make its log file at the console before the soak's directories exist, so the file's clusters
   come before theirs as they would without it:

   ```
   sd fsops prealloc 64
   sd fsops
   ```

   Repeat `sd fsops` until its log line says `ready` (about a minute). The script finds the trace
   (`sd fsops` answers) and won't start until the log is ready. It then reads the counters at
   each sample and comparison. It fails at once on a MISMATCH, which leaves the card read-only,
   and on any record that never reached the log. It also compares the main directory every 500
   creates during the `--big-files` fill. Every command line sent, with the start of its answer,
   goes to `<state>.cmdlog` either way.

3. At the console, check the image and save the baselines in your notes:

   ```
   version
   uptime history
   mem
   sd dirtable stats
   health
   ```

   Then look for lines a run before this one left in the log:

   ```
   cat /sys/log/daemon.log | grep dirtable
   ```

   It should print nothing. If it prints anything, start a new log with `log rotate`. The script
   reads only the current `daemon.log` and stops at the first `self-check` or `dropped while one
   was in use` line it finds there.

   `version` must name the commit you built, with no `-dirty`. `sd dirtable stats` must print
   four lines, the last `self-check: 0 answers checked, 0 mismatches`. If it says the command is
   unknown, the image hasn't got the tables or the test commands: stop and rebuild.

4. Check the card before you start. `sd check` runs only on an unmounted card:

   ```
   sd unmount
   sd check
   sd mount
   ```

   The check must end with no problems; lines starting `note:` aren't problems. Stop if it finds
   any: the soak can't tell old damage from new.

5. Set up the background use the board normally has. Leave any cron entries the board already
   has. If one is a mail sync, it adds mail load; if there is none, the soak runs without it
   (the #1077 run had none), and the result must say so. Add two cron entries for the soak, and
   note their numbers from `cron`. At the console:

   ```
   mkdir /tmp
   echo "local t = {} for i = 1, 2000 do t[i] = i end print(#t)" > /var/conf/soak-lua.lua
   cron add every 15m -- fetch -f https://<a host the board's roots verify>/ /tmp/soak-fetch
   cron add every 10m -- lua /var/conf/soak-lua.lua
   cron
   cron on
   cron status
   ```

   `cron status` must say `cron: on`. `on, waiting for the clock` means the board's clock isn't
   set yet: wait until it says `cron: on` before step 6. Cron can come up off after a boot (`cron: 2 entries
   loaded; off` in daemon.log), and then skips every entry ("cron is off") without failing
   anything. The #1077 run lost the first 6 hours of its cron load that way. Check `cron status`
   again after step 10, which turns cron off and on.

   If `/tmp` is already there, `mkdir` says so; go on. The fetch needs `-f`: without it, every
   fetch after the first ends with `exists (-f replaces it)`. Cron runs a Lua task only as
   `lua <file>`, with the file in a console-only path (`/var/conf` or `/sys`): it refuses
   `lua -e`. Only the console writes there, so write the file at the console, not over SSH.

   The fetch is TLS traffic and heap use beside the tables. The Lua script uses core 1 and its
   heap. Both run while the loop runs.

## Start

6. From the workstation, start the soak in the background, with its output kept:

   ```
   cd ~/sos-soak    # any directory; the state and CSV files go here
   nohup tools/board/dirtable-soak.py --board dev-1 --who <you> --host sos > soak.out 2>&1 &
   ```

   It first fills `/soak` with 2,000 files (about 20 minutes), compares the listing, and prints
   one line per 10 minutes, such as:

   ```
   2026-12-06 10:20:00 0.17 h, 1210 ops, 2003 files, heap 98304, tables 21504 B (peak 24576), checked 5120, mismatches 0
   ```

   Only the loop's time counts toward the 12 hours, not the fill. The idle and unmount pauses
   (steps 9 and 10) count.

   The slot from step 1 runs out before the soak ends. Before it does, from the workstation,
   extend it by the time still to go, with an hour for the end:

   ```
   tools/board/lock.sh extend --board dev-1 --who <you> --expect <hours>h --note "dirtable soak"
   ```

   `extend` sets the slot to what you have held so far plus that time. It also takes up to 24 hours.

7. Size the directory that is too large for a table. In it, the script's create is a lookup
   miss plus a search for free entries: 2 full scans. A delete or a read is at most 2. With 3
   for margin, 3 scans must take under about 4 seconds. At the console, with the fill done:

   ```
   sd dirtable off
   sd rbench dir /soak
   sd dirtable on
   ```

   `sd rbench dir` prints lines starting `dir scan 1:`, `dir scan 2:` and so on. T is the time
   in ms on the `dir scan 1:` line, the cold scan of the 2,000 files. The script's names are long
   (5 entries each) and the big directory's are short (3 entries), so one of its files costs
   about 0.6 × T / 2000 ms. The largest size that fits is N = 4000 / (3 × 0.6 × T / 2000). The
   table's ceiling is 64 chunks of 102 records, about 6,500 files whatever their names (§3.2,
   decision 6), so the big directory needs 7,000. With #1007's T = 352 ms, N is about 12,600.
   - If N is 7,000 or more, use `--big-files 7000`.
   - If N is less than 7,000, stop and tell Reviewer the measured T. The big directory can't be
     both over the ceiling and under the time limit, and someone has to decide what to do.

   Then stop the script (`kill %1`, or `kill <its pid>`: it saves its state) and start it again
   with the size:

   ```
   nohup tools/board/dirtable-soak.py --board dev-1 --who <you> --host sos --big-files 7000 >> soak.out 2>&1 &
   ```

   It fills `/soak-over` first (each create scans it; this takes a while), then goes on. A tenth
   of the operations now go to the big directory (`--big-share`, default 0.10), half of them
   creates and deletes. At about 2,100 operations an hour, that's about 100 big creates and
   deletes an hour, so 1,000 in 12 hours. A run started before `--big-share` existed keeps its own
   share (1 in 25) when it resumes.

## During

8. Read `soak.out` now and then. Each 10-minute line must show `mismatches 0`, and `tables`
   must stay at or under 32768 B. The script stops by itself, with a `FAIL` line, on any of:
   - a mismatch;
   - a reset;
   - a self-check line;
   - tables dropped while one was in use (`busy drops` in `sd dirtable stats`, which §5.4 says
     no path does);
   - a peak over 32 KB.

   Then go to "Pass and fail".

9. Once, after the first few hours, unmount and mount the card. This tests that every table is
   dropped and rebuilt:

   ```
   kill %1                 # on the workstation: the script saves and stops
   sd unmount              # at the console
   sd check
   sd mount
   sd dirtable stats       # tables 0, heap now 0
   ```

   `sd check` must be clean. Start the script again with the same command as in step 7.

10. Once, idle for 15 minutes. Stop the script and pause cron, so nothing touches a large
    directory. A mail sync reads its maildir and would build a table of its own:

    ```
    kill %1                 # on the workstation
    cron off                # at the console
    ```

    Touch nothing for 15 minutes, then at the console:

    ```
    sd dirtable stats
    cron on
    ```

    Expect `tables 0` and `heap now 0`: an unused table is freed after 10 minutes (decision 4).
    Write the line in your notes. Start the script again.

11. If the SSH session drops (Wi-Fi), the script reconnects by itself. If a change was in flight,
    it asks the card what happened and goes on (counted as `settled`). If the script itself
    stopped (the workstation slept, say), start it again with the same command: it resumes.

## End

12. When the loop has run 12 hours and every count in "Pass and fail" is reached (check with
    `--report` from step 13: the counts minus those at the start of the loop), stop the script
    (`kill %1`: it saves and stops). Count the cron fetches since the loop started:

    ```
    grep soak-fetch /sys/log/daemon.log    # at the console
    ```

    Count the `ended: ok` lines after the loop's start time. Any other ending goes in the report.
    Then at the console:

    ```
    uptime history
    cat /sys/log/daemon.log | grep self-check
    sd dirtable stats
    mem
    sd unmount
    sd check
    sd mount
    ```

    `uptime history` must show no boot since the flash. The `grep` must print nothing. `sd check`
    must be clean.

13. On the workstation, sum it up and check the memory trend:

    ```
    tools/board/dirtable-soak.py --report
    ```

    It prints the operation counts by kind and the CSV's first and last `heap_used`. Open
    `dirtable-soak.csv` for the whole series if they differ by more than one table (about 20 KB).

14. Remove what the soak made, timed:

    ```
    time rm -r /soak
    time rm -r /soak-over
    cron del <n>            # the two soak entries from step 5, the higher number first
    cron del <n>
    rm /var/conf/soak-lua.lua  # at the console: /var/conf is console-only
    ```

15. Post the result on #1008:
    - the commit and image;
    - the hours and the operation counts (`--report`), with the big-directory and cron counts;
    - the 10-minute line from the start and from the end;
    - the idle line from step 10;
    - the `sd check` results;
    - pass or fail.

    Attach `dirtable-soak.csv`.

16. Release the slot. Flash main back only if the queue is empty or the next holder doesn't
    flash (tools/board/lock.sh, [development](development.md)):

    ```
    tools/board/lock.sh release --board dev-1 --who <you>
    ```
