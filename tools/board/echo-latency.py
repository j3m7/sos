#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# How fast SSH typing echoes on a board, and where lost packets go (issue #750). It types N
# characters at a human pace (80 to 250 ms apart) into an interactive session (`ssh -tt`) and
# times each echo; then it reports the workstation's TCP counters for that connection (`ss -ti`:
# data segments, retransmissions, RTO) and what the board counted meanwhile: `wifi stats` and the
# chip's own counters (`wifi stats chip`), read before and after over a separate `ssh -T`
# session, the chip's deltas by name. Optionally a ping at typing pace first.
#
#   tools/board/echo-latency.py [--board B] [--host sos] [--count 200] [--runs 1] [--ping 1000]
#                               [--ssh-opt ObscureKeystrokeTiming=no] [--json out.json]
#
# Read-only: it changes nothing on the board (the typed characters are erased with Ctrl-U, never
# run). A shared board's slot should be yours (tools/board/lock.sh) so others' traffic doesn't
# mix in. The board is --board, or boards.conf's one shared board; its SSH address is its `host`
# there (tools/board/boardio.py pick_target()). Exits 0 when it measured, 2 when it couldn't.

import argparse
import json
import os
import pty
import random
import re
import select
import subprocess
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import boardio  # noqa: E402

# The chip's counters (`wifi stats chip`, version 10): Broadcom/Infineon's wl_cnt_t v10
# (wl_cnt_ver_ten_t in Infineon's whd_wlioctl.h, NFIFO 6), numbered as the board prints them: 0
# is the first counter after the version/length word. The board shows the first 127.
WL_CNT_V10 = (
    "txframe txbyte txretrans txerror txctl txprshort txserr txnobuf txnoassoc txrunt txchit "
    "txcmiss txuflo txphyerr txphycrs rxframe rxbyte rxerror rxctl rxnobuf rxnondata rxbadds "
    "rxbadcm rxfragerr rxrunt rxgiant rxnoscb rxbadproto rxbadsrcmac rxbadda rxfilter rxoflo "
    "rxuflo0 rxuflo1 rxuflo2 rxuflo3 rxuflo4 rxuflo5 d11cnt_txrts_off d11cnt_rxcrc_off "
    "d11cnt_txnocts_off dmade dmada dmape reset tbtt txdmawar pkt_callback_reg_fail txallfrm "
    "txrtsfrm txctsfrm txackfrm txdnlfrm txbcnfrm txfunfl0 txfunfl1 txfunfl2 txfunfl3 txfunfl4 "
    "txfunfl5 rxtoolate txfbw txtplunfl txphyerror rxfrmtoolong rxfrmtooshrt rxinvmachdr "
    "rxbadfcs rxbadplcp rxcrsglitch rxstrt rxdfrmucastmbss rxmfrmucastmbss rxcfrmucast "
    "rxrtsucast rxctsucast rxackucast rxdfrmocast rxmfrmocast rxcfrmocast rxrtsocast rxctsocast "
    "rxdfrmmcast rxmfrmmcast rxcfrmmcast rxbeaconmbss rxdfrmucastobss rxbeaconobss rxrsptmout "
    "bcntxcancl rxf0ovfl rxf1ovfl rxf2ovfl txsfovfl pmqovfl rxcgprqfrm rxcgprsqovfl txcgprsfail "
    "txcgprssuc prs_timeout rxnack frmscons txnack rxback txback txfrag txmulti txfail txretry "
    "txretrie rxdup txrts txnocts txnoack rxfrag rxmulti rxcrc txfrmsnt rxundec tkipmicfaill "
    "tkipcntrmsr tkipreplay ccmpfmterr ccmpreplay ccmpundec fourwayfail wepundec wepicverr"
).split()

# The ones that tell where frames go missing, in the order they're reported.
KEY_COUNTERS = [
    ("rxdfrmucastmbss", "data frames for us, good FCS"),
    ("rxframe", "data frames handed to the host"),
    ("rxdup", "duplicates (the AP resent: our ACK was lost)"),
    ("rxbadfcs", "frames with a bad FCS"),
    ("rxbadplcp", "bad PLCP header"),
    ("rxcrsglitch", "preamble seen, header not decoded"),
    ("rxstrt", "receptions started (good PLCP)"),
    ("rxnobuf", "dropped: chip out of receive buffers"),
    ("rxoflo", "dropped: receive FIFO overflow"),
    ("rxf0ovfl", "dropped: receive FIFO 0 overflow"),
    ("dmade", "DMA descriptor errors"),
    ("txframe", "data frames sent"),
    ("txretrans", "MAC retransmissions"),
    ("txfail", "frames given up after retries"),
    ("txrtsfrm", "RTS sent"),
    ("txnocts", "RTS without a CTS"),
    ("rxrsptmout", "response timeouts (no ACK/CTS)"),
    ("rxbeaconmbss", "our AP's beacons"),
    ("rxbeaconobss", "other networks' beacons"),
]

ECHO_TIMEOUT = 2.0                  # seconds: an echo slower than this counts as 2000 ms


def die(msg):
    print(f"echo-latency: {msg}", file=sys.stderr)
    sys.exit(2)


def board_lines(host, lines, timeout=40):
    """Runs shell lines on the board over a fresh `ssh -T` session; returns the output."""
    script = "".join(line + "\n" for line in lines) + "logout\n"
    r = subprocess.run(["ssh", "-T", "-o", "BatchMode=yes", "-o", "ConnectTimeout=10", host],
                       input=script, capture_output=True, text=True, timeout=timeout)
    return r.stdout.replace("\r", "")


def chip_counters(text):
    """`wifi stats chip`'s `index: value` pairs as {index: value}."""
    m = re.search(r"chip counters \(version (\d+).*?\n(.*?)(?:\n\s*\n|\nsos[>#] |\Z)", text, re.S)
    if not m:
        return None, {}
    pairs = {int(i): int(v) for i, v in re.findall(r"(\d+):\s+(\d+)", m.group(2))}
    return int(m.group(1)), pairs


def board_snapshot(host):
    text = board_lines(host, ["wifi", "wifi stats chip"])
    version, chip = chip_counters(text)
    return {"text": text, "chip_version": version, "chip": chip}


def chip_delta(before, after):
    keys = set(before["chip"]) | set(after["chip"])
    return {k: after["chip"].get(k, 0) - before["chip"].get(k, 0) for k in sorted(keys)}


def name(i, version):
    if version == 10 and i < len(WL_CNT_V10):
        return WL_CNT_V10[i]
    return f"#{i}"


def tcp_info(pid):
    """`ss -ti` for the connection of the ssh process `pid`: the fields that matter."""
    out = subprocess.run(["ss", "-tinp", "state", "established", "( dport = :22 )"],
                         capture_output=True, text=True).stdout
    lines = out.splitlines()
    for i, line in enumerate(lines):
        if f"pid={pid}," in line and i + 1 < len(lines):
            info = lines[i + 1]
            get = (lambda key: (re.search(rf"\b{key}:([\d./]+)", info) or [None, None])[1])
            retrans = get("retrans")       # "now/total"
            return {"data_segs_out": int(get("data_segs_out") or 0),
                    "retrans_total": int(retrans.split("/")[1]) if retrans else 0,
                    "rto_ms": float(get("rto") or 0), "rtt": get("rtt"), "raw": info.strip()}
    return None


def percentiles(values):
    s = sorted(values)
    n = len(s)
    if not n:
        return {}
    return {"p50": s[n // 2], "p90": s[int(n * 0.9)], "p99": s[min(n - 1, int(n * 0.99))],
            "max": s[-1], "min": s[0], "over_50ms": sum(x > 50 for x in s), "n": n}


def echo_run(host, count, ssh_opts):
    """One interactive session: per-character echo times (ms), and its TCP counters."""
    pid, fd = pty.fork()
    if pid == 0:
        args = ["ssh", "-tt", "-o", "BatchMode=yes"]
        for o in ssh_opts:
            args += ["-o", o]
        os.execvp("ssh", args + [host])

    def read_until(pats, t=20):
        buf = b""
        end = time.monotonic() + t
        while time.monotonic() < end:
            if select.select([fd], [], [], 0.2)[0]:
                buf += os.read(fd, 4096)
                if any(p in buf for p in pats):
                    return buf
        die(f"no prompt from {host}: {buf[-200:]!r}")

    read_until((b"sos> ", b"sos# "))             # an ordinary login's prompt, or root's
    time.sleep(1.5)                                 # the greeting's tail, a redraw
    while select.select([fd], [], [], 0.3)[0]:
        os.read(fd, 4096)
    rtts = []
    for i in range(count):
        ch = b"abcdefghij"[i % 10:i % 10 + 1]
        t0 = time.monotonic()
        os.write(fd, ch)
        got = b""
        while ch not in got:
            if not select.select([fd], [], [], ECHO_TIMEOUT)[0]:
                rtts.append(ECHO_TIMEOUT * 1000)
                break
            got += os.read(fd, 4096)
        else:
            rtts.append((time.monotonic() - t0) * 1000)
        if i % 10 == 9:                             # Ctrl-U: the line never grows
            os.write(fd, b"\x15")
            time.sleep(0.05)
            while select.select([fd], [], [], 0.05)[0]:
                os.read(fd, 4096)
        time.sleep(random.uniform(0.08, 0.25))
    tcp = tcp_info(pid)
    os.write(fd, b"\x15logout\r")
    time.sleep(0.5)
    try:
        os.waitpid(pid, 0)
    except ChildProcessError:
        pass
    return rtts, tcp


def ping_run(host, count):
    out = subprocess.run(["ping", "-c", str(count), "-i", "0.15", "-n", host],
                         capture_output=True, text=True, timeout=count * 0.2 + 60).stdout
    times = [float(t) for t in re.findall(r"time=([\d.]+) ms", out)]
    m = re.search(r"(\d+) packets transmitted, (\d+) received", out)
    sent, got = (int(m.group(1)), int(m.group(2))) if m else (count, len(times))
    return {"sent": sent, "received": got, "lost": sent - got, **percentiles(times)}


def fmt_pct(p):
    return (f"p50 {p['p50']:.1f}  p90 {p['p90']:.1f}  p99 {p['p99']:.1f}  max {p['max']:.1f}  "
            f"(>50 ms: {p['over_50ms']} of {p['n']})")


def main():
    ap = argparse.ArgumentParser(description="SSH keystroke echo latency and packet loss "
                                             "on a board (#750)")
    ap.add_argument("--board", help="the board's name in boards.conf (default: its one shared "
                    "board)")
    ap.add_argument("--host", help="the board's SSH address (default: its `host` in boards.conf, "
                    "else sos when the file lists at most one board)")
    ap.add_argument("--count", type=int, default=200, help="characters typed per run")
    ap.add_argument("--runs", type=int, default=1)
    ap.add_argument("--ping", type=int, default=0, help="first, a ping of N at 0.15 s")
    ap.add_argument("--ssh-opt", action="append", default=[],
                    help="an ssh -o option for the typing session, e.g. "
                         "ObscureKeystrokeTiming=no")
    ap.add_argument("--json", help="write every figure, raw outputs included, to this file")
    a = ap.parse_args()
    _, a.host, why = boardio.pick_target(a.board, a.host)
    if why:
        die(why)

    result = {"host": a.host, "ssh_opts": a.ssh_opt, "runs": []}
    ver = board_lines(a.host, ["version"])
    m = re.search(r"^SOS .*$", ver, re.M)
    if not m:
        die(f"no `version` from {a.host}")
    result["version"] = m.group(0)
    print(result["version"])

    if a.ping:
        before = board_snapshot(a.host)
        p = ping_run(a.host, a.ping)
        after = board_snapshot(a.host)
        p["chip_delta"] = chip_delta(before, after)
        result["ping"] = p
        print(f"ping x{p['sent']} at 0.15 s: lost {p['lost']} "
              f"({100 * p['lost'] / max(p['sent'], 1):.1f} %); ms {fmt_pct(p)}")
        report_chip(p["chip_delta"], before["chip_version"])

    for r in range(a.runs):
        before = board_snapshot(a.host)
        rtts, tcp = echo_run(a.host, a.count, a.ssh_opt)
        after = board_snapshot(a.host)
        run = {"echo_ms": rtts, "stats": percentiles(rtts), "tcp": tcp,
               "chip_version": before["chip_version"], "chip_delta": chip_delta(before, after),
               "board_before": before["text"], "board_after": after["text"]}
        result["runs"].append(run)
        opts = " ".join(a.ssh_opt) or "ssh defaults"
        print(f"\nrun {r + 1} ({opts}): echo ms {fmt_pct(run['stats'])}")
        print("  worst 10:", [round(x) for x in sorted(rtts)[-10:]])
        if tcp:
            segs = tcp["data_segs_out"]
            pct = 100 * tcp["retrans_total"] / segs if segs else 0
            print(f"  workstation TCP: {segs} data segments, {tcp['retrans_total']} retransmitted "
                  f"({pct:.1f} %), rto {tcp['rto_ms']:.0f} ms, rtt {tcp['rtt']}")
        else:
            print("  workstation TCP: connection not found in `ss`")
        report_chip(run["chip_delta"], before["chip_version"])

    if a.json:
        with open(a.json, "w") as f:
            json.dump(result, f, indent=1)
        print(f"\nwritten: {a.json}")


def report_chip(delta, version):
    if version is None:
        print("  chip counters: not read")
        return
    by_name = {name(i, version): d for i, d in delta.items()}
    if version == 10:
        parts = [f"{k} {by_name.get(k, 0):+d}" for k, _ in KEY_COUNTERS]
        print("  chip (wl_cnt v10):", ", ".join(parts))
    else:
        print(f"  chip counters version {version}: names unknown, by index")
    rest = [f"{n} {d:+d}" for n, d in by_name.items() if d and n not in dict(KEY_COUNTERS)]
    if rest:
        print("  others:", ", ".join(rest))


if __name__ == "__main__":
    main()
