#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# self-board.py --board <name> --who <who holds its slot> <step>...: the compiler compiles itself on a
# board, about 1 h 45 min in all. By hand only; run self-ref.sh first. The steps, usually in this order:
#   look      what the board runs, who is logged in
#   put       the files (out/board) and the compiler (out/tcc); `tcc`: only the compiler again
#   066       one file, by its number
#   all       every file that isn't in the log as right yet, the slowest first
#   link      the compiler from those files
#   make      instead of `all` and `link`: `make` with ../self/Makefile, then every file's checksum. When the
#             connection drops, it goes on on the board, and this attaches to it again. After a reset of the
#             board, remove the newest .o there first: it may be half a file, and make can't know. MAKE_LIMIT:
#             seconds after which this stops waiting
#   new       the compiler made there compiles two of them and hello.c
#   get       that compiler to out/self/board/tcc
#   clean     removes the directory
# Every result is a line in out/self/board.log, so a run that stopped goes on; for new sources delete that file.
# It ends at the first thing that isn't as it must be. LIMIT: seconds after which `all` starts no other file.
# No flash, no settings, and all of it in /var/tmp/selfcc, which root makes and removes. The user (--user, or
# SOS_BOARD_USER; claude) must be allowed to run native programs: that is /sys/bin/native's group and mode, the
# owner's to decide ('man native'). `look` says whether it is, and without it no compile starts.
import argparse, hashlib, os, re, subprocess, sys, time

ap = argparse.ArgumentParser(description='The compiler compiles itself on a board; see the head of this file.')
ap.add_argument('--board', help="the board's name in boards.conf (default: its one shared board)")
ap.add_argument('--host', help="the board's SSH address (default: its `host` in boards.conf)")
ap.add_argument('--who', required=True, help='your name in the board slot (tools/board/lock.sh)')
ap.add_argument('--user', default=os.environ.get('SOS_BOARD_USER', 'claude'),
                help='the user of the board (default: %(default)s)')
ap.add_argument('steps', nargs='+')
args = ap.parse_args()
steps = args.steps
os.chdir(os.path.join(os.path.dirname(os.path.abspath(__file__)), '..'))
sys.path.insert(0, os.path.abspath('../tools/board'))
import boardio
from soaklib import KEYS

USER, DIR = args.user, '/var/tmp/selfcc'
board, HOST, why = boardio.pick_target(args.board, args.host)
if why:
    sys.exit(why)
KEY = [os.path.expanduser(x) for x in KEYS.get(USER, [])]       # for ssh and sftp alike
MEM = os.environ.get('MEM', '7600K')
LIMIT = float(os.environ.get('LIMIT', '3000'))
MAKE_LIMIT = float(os.environ.get('MAKE_LIMIT', '14400'))
LOG = 'out/self/board.log'
want = {n: h for h, n in (l.split() for l in open('out/self/want'))}
began = time.monotonic()


def log(text):
    line = time.strftime('%H:%M:%S ') + text
    print(line, flush=True)
    with open(LOG, 'a') as f:
        f.write(line + '\n')


def sum_of(path):
    return hashlib.sha256(open(path, 'rb').read()).hexdigest()


def stop(text):
    log('STOP ' + text)
    sys.exit(1)


def sftp(lines, limit):
    p = subprocess.run(['sftp', *KEY, '-o', 'BatchMode=yes', '-b', '-', f'{USER}@{HOST}'],
                       input='\n'.join(lines) + '\n', capture_output=True, text=True, timeout=limit)
    if p.returncode:
        stop('sftp: ' + p.stderr.strip()[-300:])


why = boardio.slot_holder_check(args.who, board['name'])
if why:
    sys.exit(why)
s = None                                    # the board's shell: login()


def root(*lines):
    r = boardio.Ssh(HOST, user='root')
    r.login()
    for line in lines:
        log(f'root: {line}: ' + r.run(line, timeout=300).strip())
    r.close()


def card():
    r = s.run('sd info')
    m = re.search(r'since boot (\d+) failed, (\d+) retried, (\d+) timeouts', r)
    if not m or m.groups() != ('0', '0', '0'):
        stop('card: ' + (m.group(0) if m else r[-300:]))


def up():
    d, h, m, x = map(int, re.search(r'up (\d+)d (\d+):(\d+):(\d+)', s.run('uptime')).groups())
    return ((d * 24 + h) * 60 + m) * 60 + x


def reset():
    """Has the board been reset since this began? Its uptime must have grown with the PC's clock."""
    return up() < start_up + (time.monotonic() - began_up) - 60


def refused():
    """Why no native program starts for USER, or None: SOS looks at that before the file, and there's no such file."""
    r = s.run('native /var/tmp/no-such-program')
    if 'no such' in r:
        return None
    return f'no native program starts for {USER} on this board: {r.strip()[-200:]}'


def compile_(name, out, prog='./tcc', again=False):
    """Runs the compiler with args/<name>; True if tmp/<out> has the right sum."""
    s.run(f'rm tmp/{out}')
    r = s.run(f'time native -m {MEM} {prog} @args/{name}', timeout=1800)
    t = re.search(r'time: ([\d.]+) s(.*)', r)
    use = ' '.join(' '.join(x.split()) for x in r.splitlines() if x.startswith(('cpu:', 'card:')))
    said = ' / '.join(x.strip() for x in r.splitlines() if not re.match(r'(time|cpu|card|net|heap):', x) and x.strip())
    if not t or t.group(2):
        stop(f'{out} {prog} failed: {r.strip()[-600:]}')
    m = re.search(r'\b[0-9a-f]{64}\b', s.run(f'sha256sum tmp/{out}', timeout=60))
    ok = bool(m) and m.group(0) == want[out]
    log(f'{"same" if ok else "DIFFERS"} {out} {prog} {t.group(1)} s {use}{" | " + said[:300] if said else ""}'
        + ('' if ok else f' | {m and m.group(0)}'))
    card()
    if not ok and not again:                # the same way twice? The first one is kept.
        s.run(f'mv tmp/{out} tmp/{out}.first')
        compile_(name, out, prog, True)
        stop(f'{out}: a wrong checksum')
    return ok


def login():
    s = boardio.Ssh(HOST, user=USER, extra=(*KEY, '-o', 'ServerAliveInterval=15'))
    try:
        s.login()
    except (boardio.Error, OSError):
        s.proc.kill()
        raise
    return s


def again():
    """A new login after the connection dropped, in DIR."""
    global s
    s.proc.kill()
    for _ in range(20):
        try:
            s = login()
            s.run(f'cd {DIR}')
            return
        except (boardio.Error, OSError):
            s.proc.kill()
            time.sleep(15)
    stop('the board takes no login any more')


def attach():
    """After the connection dropped: back into the shell where make runs, True; or a new one, where it doesn't."""
    tries = 0
    while tries < 10:
        tries += 1
        time.sleep(30)                      # the board notices after about 2 minutes, and keeps the shell then
        again()
        try:
            r = s.run('attach')
            if re.search(r'^\d+\s+time make\b', r, re.M) and time.monotonic() - began < MAKE_LIMIT:
                tries = 0                   # the board still takes the old connection for a live one
            m = re.search(r'^(d\d)\s+time make\b', r, re.M)
            if m:
                s.write(f'attach {m.group(1)}\r')
                end = time.monotonic() + 20     # not wait_for(): what comes with that line may be make's last
                while f'attached to {m.group(1)}' not in boardio.clean(s.buf):
                    if time.monotonic() > end:
                        raise boardio.Error('not attached')
                    s._read(1)
                log(f'the connection had dropped: attached to {m.group(1)}; what make said meanwhile is lost')
                return True
        except (boardio.Error, OSError):
            pass
    return False                            # it had ended by then, or the board was reset


def ask(line):
    """run(), once more on a new connection if this one drops."""
    try:
        return s.run(line, timeout=60)
    except (boardio.Error, OSError):
        again()
        return s.run(line, timeout=60)


def make_():
    want = [l.split() for l in open('out/self/want.make')]
    s.drain(quiet=0.2, limit=2.0)
    s.write('time make\r')
    n, now, at, said, end = 0, None, time.monotonic(), [], None
    while not end:
        if time.monotonic() - began > MAKE_LIMIT:
            stop('make: the time is up; it may still run on the board')
        try:
            s._read(5)
        except (boardio.Error, OSError):
            if not attach():
                again()
                if reset():
                    stop('the board was reset. Remove the newest .o there, it may be half a file, then `make` goes on')
                log('no make runs on the board any more: once more')
                s.write('time make\r')
            continue
        head, _, s.buf = s.buf.rpartition('\n')
        for line in boardio.clean(head).split('\n') if head else []:
            m = re.search(r'-c (\S+) -o|@link\.opts -o (\S+)', line)
            end = end or re.match(r'time: ([\d.]+) s(.*)', line)
            if (m or end) and now:
                log(f'{n} {now} {time.monotonic() - at:.0f} s')
                now = None
            if m:
                n, now, at = n + 1, m.group(1) or m.group(2), time.monotonic()
            elif line.strip():
                said = (said + [line.strip()])[-6:]
    log(f'make: {n} commands seen, {end.group(1)} s{end.group(2)} | ' + ' / '.join(said)[-500:])
    if end.group(2):
        stop('make failed')
    ask('version')                          # up to the prompt
    card()
    bad = []
    for h, name in want:
        if h not in ask(f'sha256sum {name}'):
            bad.append(name)
            log(f'DIFFERS {name}')
    if bad:
        os.makedirs('out/self/board', exist_ok=True)
        sftp([f'get {DIR}/{b} out/self/board/{b.replace("/", "_")}' for b in bad], 900)
        stop(f'{len(bad)} of {len(want)} files differ; they are in out/self/board')
    log(f'same: all {len(want)} files')
    ask('cp new/tcc tmp/tcc')               # for `new` and `get`
    if want[-1][0] not in ask('sha256sum tmp/tcc'):
        stop('new/tcc not copied to tmp/tcc')


def done():
    if not os.path.exists(LOG):
        return set()
    return {m.group(1) for m in re.finditer(r'^\S+ same (\S+) \./tcc ', open(LOG).read(), re.M)}


s = login()
others = [l for l in s.run('who').splitlines() if re.match(r'  +\S+ ', l) and not re.match(r'  0 +console', l)]
if others:
    stop('someone else is logged in: ' + ' / '.join(others))
start_up, began_up = up(), time.monotonic()
log('sources: sos ' + subprocess.run(['git', 'rev-parse', 'HEAD'], capture_output=True, text=True).stdout.strip())
for step in steps:
    if step == 'look':
        v = s.run('version')
        log('version: ' + v.split('\n')[0])
        if 'NATIVE' not in v.split('(off')[0]:
            stop('no native programs in this build')
        log(refused() or f'native programs start for {USER}')
        print(s.run('who'), s.run('core1'), s.run('mem').split('\n  ')[0], s.run('ls -l /var/tmp'), sep='\n')
        card()
    elif step == 'put':
        if 'no such' not in s.run(f'ls -l {DIR}'):
            stop(f'{DIR} is there already')
        need = [l.strip() for l in open('out/self/need')]
        dirs = {'tmp', 'new'}
        for n in need:
            while '/' in n:
                n = n.rpartition('/')[0]
                dirs.add(n)
        root(f'mkdir {DIR}', f'chown {USER}:{USER} {DIR}')      # /var/tmp is root's
        t = time.monotonic()
        sftp([f'mkdir {DIR}/{d}' for d in sorted(dirs)] + [f'put out/board/{n} {DIR}/{n}' for n in need]
             + [f'put out/tcc {DIR}/tcc', f'chmod 755 {DIR}/tcc'], 900)
        log(f'put {len(need)} files in {time.monotonic() - t:.0f} s')
    elif step == 'tcc':                     # another compiler for the same files
        sftp([f'put out/tcc {DIR}/tcc', f'chmod 755 {DIR}/tcc'], 120)
        here = sum_of('out/tcc')
        if here not in s.run(f'sha256sum {DIR}/tcc', timeout=60):
            stop('the compiler on the board is not out/tcc')
        log(f'put the compiler {here[:16]}, checked on the board')
        sftp([f'-rm {DIR}/{l.split()[1]}' for l in open('out/self/want.make')], 300)    # what `make` made with the old one
    elif step == 'get':
        os.makedirs('out/self/board', exist_ok=True)
        sftp([f'get {DIR}/tmp/tcc out/self/board/tcc'], 120)
        log('got tcc: ' + sum_of('out/self/board/tcc'))
    elif step == 'clean':
        s.run('cd /')
        root(f'rm -r {DIR}')
        log('clean: ' + s.run(f'ls -l {DIR}'))
    else:
        no = refused()
        if no:
            stop(no)
        s.run(f'cd {DIR}')
        if step == 'all':
            left = sorted(set(want) - {'tcc', 'hello'} - done(), key=lambda n: (n != '050.o', n))   # the slowest first
            for i, n in enumerate(left):
                if i == len(left) // 2:
                    log(f'HALFWAY by number: {len(left) - i} files left')
                if time.monotonic() - began > LIMIT:
                    stop('the time is up')
                compile_(n[:-2], n)
        elif step == 'make':
            make_()
        elif step == 'link':
            compile_('tcc', 'tcc')
        elif step == 'new':
            s.run('chmod +x tmp/tcc')       # `link`'s, or `make`'s
            compile_('066', '066.o', 'tmp/tcc')
            compile_('001', '001.o', 'tmp/tcc')
            compile_('hello', 'hello', 'tmp/tcc')
            r = s.run('tmp/hello')
            log('./hello: ' + r.strip())
            if 'Hello' not in r:
                stop('hello')
        else:
            compile_(step, step + '.o')
if reset():
    stop(f'the board was reset: up {up()} s now')
log(f'steps {" ".join(steps)}: {time.monotonic() - began:.0f} s, no reset, no card error')
s.close()
