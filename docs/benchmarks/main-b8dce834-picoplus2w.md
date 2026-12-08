# Benchmarks: main

- Image: `SOS v0.1.0-499-gb8dce8342529 (b8dce8342529)`
- Board: Pico Plus 2 W; card: SDHC/SDXC, 60906 MB, SPI clock 25000 kHz
- Run: 2026-12-08 06:15 UTC; it took 23 min
- Options: 3 samples of each; big file 4096 KB, text 1024 KB, directory of 1000 files, 50 small files, 250 messages

## How long each group took

| group | time |
|---|---:|
| boot | 0.3 min |
| system | 5.2 min |
| ssh | 2.0 min |
| net | 1.2 min |
| lua | 0.7 min |
| sftp | 3.1 min |
| fs | 2.0 min |
| hash | 1.0 min |
| pipes | 0.2 min |
| dir | 3.2 min |
| mail | 3.9 min |
| **whole run** (with the upload of the test files and the cleanup) | **23 min** |

## Figures

The figure is the median of the samples; lowest and highest beside it.

| benchmark | unit | figure | lowest | highest | samples | better | what |
|---|---|---:|---:|---:|---:|---|---|
| `boot.ssh` | s | 15.7 | 15.7 | 15.7 | 1 | lower | `reboot` to the next SSH prompt |
| `boot.checks` | ms | 31.0 | 31.0 | 31.0 | 1 | lower | the boot checks, as `health` reports them |
| `idle.heap` | bytes | 67,496 | 67,496 | 67,496 | 3 | lower | heap in use, idle after boot |
| `idle.heap.largest` | bytes | 307,172 | 307,172 | 307,172 | 3 | higher | largest free block, idle after boot |
| `idle.load` | % | 6.00 | 6.00 | 6.00 | 3 | lower | core 0 busy, 1-minute figure, idle |
| `idle.pass.avg` | ms | 0.30 | 0.30 | 0.30 | 3 | lower | main loop pass, average of an idle minute |
| `idle.pass.max` | ms | 4.00 | 3.00 | 5.00 | 3 | lower | main loop pass, longest of an idle minute |
| `end.heap` | bytes | 67,496 | 67,496 | 67,496 | 1 | lower | heap in use after the run |
| `end.stack` | bytes | 4,820 | 4,820 | 4,820 | 1 | lower | core 0's peak stack use after the run |
| `image.size` | bytes | 1,825,432 | 1,825,432 | 1,825,432 | 1 | lower | the image's size (--image) |
| `ssh.keyscan` | ms | 143 | 109 | 613 | 5 | lower | TCP connect and key exchange (ssh-keyscan) |
| `ssh.login` | ms | 202 | 185 | 1,453 | 5 | lower | `ssh` started to the first prompt |
| `ssh.command` | ms | 10.6 | 6.40 | 323 | 30 | lower | `echo x`, sent to prompt back |
| `ssh.echo.p50` | ms | 9.89 | 9.82 | 10.1 | 3 | lower | a typed character's echo, median |
| `ssh.echo.p90` | ms | 46.3 | 29.1 | 109 | 3 | lower | a typed character's echo, 90th percentile |
| `ssh.output` | KB/s | 128 | 92.2 | 131 | 3 | higher | `cat` of the text file to the terminal (card) |
| `net.ping` | ms | 4.30 | 3.50 | 22.0 | 18 | lower | the workstation's ping answered by the board |
| `net.tls.request` | ms | 1,478 | 558 | 1,763 | 5 | lower | `http head` of an HTTPS page (handshake) |
| `net.fetch.https.pipe` | KB/s | 405 | 377 | 478 | 3 | higher | HTTPS download into `wc` |
| `net.fetch.https.card` | KB/s | 323 | 318 | 332 | 3 | higher | HTTPS download to a file (card) |
| `lua.start` | ms | 41.9 | 36.8 | 45.3 | 5 | lower | `lua -e 'print(1)'` |
| `lua.loop` | ms | 4,706 | 4,576 | 4,834 | 3 | lower | an arithmetic loop |
| `lua.string` | ms | 1,484 | 1,475 | 1,506 | 3 | lower | tostring, table.concat, gsub |
| `lua.hash` | KB/s | 297 | 294 | 303 | 3 | higher | sos.hash sha256, 4 KB at a time |
| `lua.print` | KB/s | 139 | 107 | 184 | 3 | higher | `print` of lines to the terminal |
| `sftp.put` | KB/s | 262 | 221 | 273 | 3 | higher | SFTP upload of the big file |
| `sftp.get` | KB/s | 99.2 | 97.8 | 114 | 3 | higher | SFTP download of the big file |
| `sftp.put.small` | files/s | 6.34 | 6.34 | 6.34 | 1 | higher | SFTP upload of 1 KB files |
| `sftp.ls` | ms | 818 | 742 | 1,182 | 3 | lower | SFTP listing of those files' directory |
| `sftp.rm.small` | files/s | 14.1 | 14.1 | 14.1 | 1 | higher | SFTP removal of those files |
| `fs.sdtest.write` | KB/s | 1,064 | 1,061 | 1,065 | 3 | higher | `sd test`: the card's write rate (console) |
| `fs.sdtest.read` | KB/s | 977 | 976 | 979 | 3 | higher | `sd test`: the card's read rate (console) |
| `fs.read` | KB/s | 714 | 670 | 727 | 3 | higher | `wc` of the big file (a plain read) |
| `fs.cp` | KB/s | 429 | 389 | 438 | 3 | higher | `cp` of the big file |
| `fs.gzip` | KB/s | 348 | 347 | 350 | 3 | higher | `gzip -k` of the text file |
| `fs.gunzip` | KB/s | 1,334 | 1,324 | 1,342 | 3 | higher | `zcat` of it into `wc` |
| `fs.script.write` | files/s | 19.2 | 18.2 | 19.3 | 3 | higher | an `sh` script writing small files |
| `hash.sha256` | KB/s | 993 | 977 | 996 | 3 | higher | `sha256sum` of the big file |
| `hash.sha1` | KB/s | 834 | 833 | 835 | 3 | higher | `sha1sum` of the big file |
| `hash.sha512` | KB/s | 396 | 395 | 396 | 3 | higher | `sha512sum` of the big file |
| `pipes.cat` | KB/s | 716 | 701 | 720 | 3 | higher | `cat` of the text file into `wc` |
| `pipes.grep` | KB/s | 607 | 517 | 640 | 3 | higher | `grep` of the text file into `wc` |
| `dir.create` | files/s | 26.4 | 25.5 | 27.8 | 3 | higher | `tar xf`: small files into one directory |
| `dir.ls` | ms | 375 | 369 | 783 | 3 | lower | `ls` of that directory into `wc` |
| `dir.lookup` | ms | 39.1 | 38.8 | 39.5 | 3 | lower | opening one of its last files (`wc`, by script) |
| `dir.du` | ms | 157 | 155 | 249 | 3 | lower | `du -s` of that directory |
| `dir.tar` | files/s | 93.0 | 89.9 | 93.6 | 3 | higher | `tar cf` of that directory |
| `dir.rm` | files/s | 81.6 | 79.5 | 81.8 | 3 | higher | `rm -r` of that directory |
| `mail.check` | ms | 2,608 | 2,397 | 3,057 | 3 | lower | `mail check`: an IMAP login and logout |
| `mail.sync.first` | msg/s | 1.44 | 1.44 | 1.44 | 1 | higher | the first `mail sync` of the INBOX |
| `mail.sync.again` | ms | 4,567 | 4,046 | 11,525 | 3 | lower | `mail sync` with nothing new |
| `mail.list` | ms | 1,387 | 1,310 | 1,899 | 3 | lower | `mail list` of the synced INBOX |

## Left out

- `net.fetch.http.pipe`, `net.fetch.http.card`: the board can't reach the HTTP test server on this machine (NAT?): run tools/test/http-test-server.py where it can, and pass --http-base
