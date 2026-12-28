#!/usr/bin/env bash
# EXPERIMENT: the tests on dev-3 from RAM; nothing is written to its flash. Under lock.sh run.
set -euo pipefail
cd "$(dirname "$0")/.."
ser=0952B42A617AA974
port=/dev/serial/by-id/usb-Raspberry_Pi_Pico_$ser-if00
elf=${1:-out/board/boxcall_board.elf}
info=$(picotool info -a "$elf")
grep -q 'binary start: *0x20000000' <<< "$info" || { echo "not a RAM image"; exit 1; }
picotool reboot -u -f --ser "$ser"
for _ in $(seq 40); do picotool info --ser "$ser" > /dev/null 2>&1 && break; sleep 0.5; done
picotool load -x "$elf" --ser "$ser" || { echo "load failed: back to SOS"; picotool reboot --ser "$ser"; exit 1; }
python3 - "$port" <<'PY'
import os, sys, time, serial
port, end = sys.argv[1], time.time() + 90
s = None
while time.time() < end:
    try:
        s = s or serial.Serial(port, 115200, timeout=1)
        line = s.readline()
        if line:
            t = line.decode(errors="replace").rstrip()
            print(t, flush=True)
            if t == "END": sys.exit(0)
    except (OSError, serial.SerialException):
        if s: print("(the port went away)", flush=True)
        s = None
        time.sleep(0.1)
sys.exit("no END in 90 s")
PY
