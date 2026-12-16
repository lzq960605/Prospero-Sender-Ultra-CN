#!/usr/bin/env bash
# Asks Prospero Receiver App 0.14's playgo tool (src/playgo_fill.c) for one step, over the PS5's FTP
# server, and prints what it reported. Run in WSL:
#   cd ~/ps5-build && bash receiver-app-0.14/tests/playgo.sh report
# Steps: report, fill (the source moved onto the staging file by a rename, every piece marked done),
#        done (the task's byte counters set to the totals), filldone (both), undo (moved back, maps restored).
# receiver.conf keeps its other lines; only the two playgo_ lines are replaced.
set -euo pipefail
case "${1:-}" in
    report) op=1 ;; fill) op=2 ;; done) op=3 ;; filldone) op=4 ;; undo) op=5 ;;
    *) echo "usage: bash receiver-app-0.14/tests/playgo.sh report|fill|done|filldone|undo" >&2; exit 2 ;;
esac
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../.." && pwd)
host=$(grep -E '^PS5_HOST=' "$here/.env" 2>/dev/null | cut -d= -f2 || true)
port=$(grep -E '^FTP_PORT=' "$here/.env" 2>/dev/null | cut -d= -f2 || true)
python3 - "${host:-192.168.1.55}" "${port:-2121}" "$op" <<'PY'
import ftplib, io, sys, time
host, port, op = sys.argv[1], int(sys.argv[2]), sys.argv[3]
conf, report = "/data/prospero-win/receiver.conf", "/data/prospero-win/playgo-report.txt"
ftp = ftplib.FTP()
ftp.connect(host, port, timeout=10)
ftp.login("anonymous", "codex")
def get(path):
    out = io.BytesIO()
    try:
        ftp.retrbinary("RETR " + path, out.write)
    except ftplib.all_errors:
        return b""
    return out.getvalue()
before = len(get(report))
lines = [l for l in get(conf).decode(errors="replace").splitlines() if l.strip() and not l.startswith("playgo_")]
lines += ["playgo_op = " + op, "playgo_go = %d" % int(time.time())]
ftp.storbinary("STOR " + conf + ".upload", io.BytesIO(("\n".join(lines) + "\n").encode()))
try:
    ftp.rename(conf + ".upload", conf)          # whole, never half: the app reads it every second
except ftplib.all_errors:
    ftp.delete(conf)
    ftp.rename(conf + ".upload", conf)
print("asked:", ["report", "fill", "done", "fill and done", "undo"][int(op) - 1])
for _ in range(10):
    time.sleep(1)
    text = get(report)
    if len(text) > before:
        time.sleep(1)
        print(get(report)[before:].decode(errors="replace"))
        break
else:
    print("no answer in 10 s: is Prospero Receiver App 0.14 running? (" + report + ")")
ftp.quit()
PY
