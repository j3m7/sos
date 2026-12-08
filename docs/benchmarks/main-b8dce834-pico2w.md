# Benchmarks: main

- Image: `SOS v0.1.0-499-gb8dce8342529 (b8dce8342529)`
- Board: Pico 2 W + Adalogger; card: SDHC/SDXC, 7712 MB, SPI clock 25000 kHz
- Run: 2026-12-08 06:02 UTC; it took 23 min
- Options: 3 samples of each; big file 4096 KB, text 1024 KB, directory of 1000 files, 50 small files, 250 messages

## How long each group took

| group | time |
|---|---:|
| boot | 0.3 min |
| system | 5.2 min |
| ssh | 1.7 min |
| net | 1.1 min |
| lua | 0.7 min |
| sftp | 2.5 min |
| fs | 2.3 min |
| hash | 0.9 min |
| pipes | 0.2 min |
| dir | 4.7 min |
| mail | 3.4 min |
| **whole run** (with the upload of the test files and the cleanup) | **23 min** |

## Figures

The figure is the median of the samples; lowest and highest beside it.

| benchmark | unit | figure | lowest | highest | samples | better | what |
|---|---|---:|---:|---:|---:|---|---|
| `boot.ssh` | s | 14.9 | 14.9 | 14.9 | 1 | lower | `reboot` to the next SSH prompt |
| `boot.checks` | ms | 30.0 | 30.0 | 30.0 | 1 | lower | the boot checks, as `health` reports them |
| `idle.heap` | bytes | 67,500 | 67,500 | 67,500 | 3 | lower | heap in use, idle after boot |
| `idle.heap.largest` | bytes | 315,364 | 315,364 | 315,364 | 3 | higher | largest free block, idle after boot |
| `idle.load` | % | 5.00 | 5.00 | 5.00 | 3 | lower | core 0 busy, 1-minute figure, idle |
| `idle.pass.avg` | ms | 0.20 | 0.20 | 0.20 | 3 | lower | main loop pass, average of an idle minute |
| `idle.pass.max` | ms | 4.00 | 3.00 | 4.00 | 3 | lower | main loop pass, longest of an idle minute |
| `end.heap` | bytes | 67,500 | 67,500 | 67,500 | 1 | lower | heap in use after the run |
| `end.stack` | bytes | 4,984 | 4,984 | 4,984 | 1 | lower | core 0's peak stack use after the run |
| `image.size` | bytes | 1,818,096 | 1,818,096 | 1,818,096 | 1 | lower | the image's size (--image) |
| `ssh.keyscan` | ms | 134 | 100 | 152 | 5 | lower | TCP connect and key exchange (ssh-keyscan) |
| `ssh.login` | ms | 185 | 172 | 212 | 5 | lower | `ssh` started to the first prompt |
| `ssh.command` | ms | 10.7 | 5.82 | 21.1 | 30 | lower | `echo x`, sent to prompt back |
| `ssh.echo.p50` | ms | 9.58 | 9.48 | 9.63 | 3 | lower | a typed character's echo, median |
| `ssh.echo.p90` | ms | 15.9 | 15.2 | 17.7 | 3 | lower | a typed character's echo, 90th percentile |
| `ssh.output` | KB/s | 145 | 125 | 154 | 3 | higher | `cat` of the text file to the terminal (card) |
| `net.ping` | ms | 6.72 | 3.98 | 24.7 | 20 | lower | the workstation's ping answered by the board |
| `net.tls.request` | ms | 569 | 540 | 670 | 5 | lower | `http head` of an HTTPS page (handshake) |
| `net.fetch.https.pipe` | KB/s | 456 | 423 | 476 | 3 | higher | HTTPS download into `wc` |
| `net.fetch.https.card` | KB/s | 355 | 342 | 371 | 3 | higher | HTTPS download to a file (card) |
| `lua.start` | ms | 39.5 | 37.4 | 58.2 | 5 | lower | `lua -e 'print(1)'` |
| `lua.loop` | ms | 4,665 | 4,615 | 4,665 | 3 | lower | an arithmetic loop |
| `lua.string` | ms | 1,798 | 1,792 | 1,798 | 3 | lower | tostring, table.concat, gsub |
| `lua.hash` | KB/s | 298 | 298 | 307 | 3 | higher | sos.hash sha256, 4 KB at a time |
| `lua.print` | KB/s | 95.5 | 67.7 | 191 | 3 | higher | `print` of lines to the terminal |
| `sftp.put` | KB/s | 275 | 256 | 301 | 3 | higher | SFTP upload of the big file |
| `sftp.get` | KB/s | 142 | 136 | 154 | 3 | higher | SFTP download of the big file |
| `sftp.put.small` | files/s | 6.13 | 6.13 | 6.13 | 1 | higher | SFTP upload of 1 KB files |
| `sftp.ls` | ms | 830 | 772 | 1,283 | 3 | lower | SFTP listing of those files' directory |
| `sftp.rm.small` | files/s | 8.14 | 8.14 | 8.14 | 1 | higher | SFTP removal of those files |
| `fs.sdtest.write` | KB/s | 1,035 | 1,035 | 1,039 | 3 | higher | `sd test`: the card's write rate (console) |
| `fs.sdtest.read` | KB/s | 948 | 947 | 955 | 3 | higher | `sd test`: the card's read rate (console) |
| `fs.read` | KB/s | 719 | 717 | 723 | 3 | higher | `wc` of the big file (a plain read) |
| `fs.cp` | KB/s | 344 | 343 | 344 | 3 | higher | `cp` of the big file |
| `fs.gzip` | KB/s | 323 | 298 | 331 | 3 | higher | `gzip -k` of the text file |
| `fs.gunzip` | KB/s | 1,516 | 1,508 | 1,691 | 3 | higher | `zcat` of it into `wc` |
| `fs.script.write` | files/s | 13.9 | 13.8 | 15.0 | 3 | higher | an `sh` script writing small files |
| `hash.sha256` | KB/s | 963 | 944 | 982 | 3 | higher | `sha256sum` of the big file |
| `hash.sha1` | KB/s | 824 | 815 | 833 | 3 | higher | `sha1sum` of the big file |
| `hash.sha512` | KB/s | 464 | 460 | 465 | 3 | higher | `sha512sum` of the big file |
| `pipes.cat` | KB/s | 713 | 687 | 717 | 3 | higher | `cat` of the text file into `wc` |
| `pipes.grep` | KB/s | 604 | 604 | 619 | 3 | higher | `grep` of the text file into `wc` |
| `dir.create` | files/s | 18.0 | 18.0 | 18.0 | 3 | higher | `tar xf`: small files into one directory |
| `dir.ls` | ms | 395 | 361 | 466 | 3 | lower | `ls` of that directory into `wc` |
| `dir.lookup` | ms | 39.0 | 38.9 | 39.3 | 3 | lower | opening one of its last files (`wc`, by script) |
| `dir.du` | ms | 255 | 171 | 617 | 3 | lower | `du -s` of that directory |
| `dir.tar` | files/s | 63.2 | 62.3 | 64.5 | 3 | higher | `tar cf` of that directory |
| `dir.rm` | files/s | 53.8 | 53.7 | 54.5 | 3 | higher | `rm -r` of that directory |
| `mail.check` | ms | 2,707 | 2,034 | 3,237 | 3 | lower | `mail check`: an IMAP login and logout |
| `mail.sync.first` | msg/s | 1.66 | 1.66 | 1.66 | 1 | higher | the first `mail sync` of the INBOX |
| `mail.sync.again` | ms | 3,995 | 3,951 | 4,002 | 3 | lower | `mail sync` with nothing new |
| `mail.list` | ms | 1,323 | 1,313 | 1,341 | 3 | lower | `mail list` of the synced INBOX |

## Left out

- `net.fetch.http.pipe`, `net.fetch.http.card`: the board can't reach the HTTP test server on this machine (NAT?): run tools/test/http-test-server.py where it can, and pass --http-base
