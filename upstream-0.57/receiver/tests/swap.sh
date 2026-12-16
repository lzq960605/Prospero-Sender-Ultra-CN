#!/usr/bin/env bash
# The swap test: does an installed title run when its app.pkg is a file our receiver wrote, moved
# into place by a rename (the way playgo fill puts it there), in place of the one Sony's installer
# copied? Quantum Slipstream (QSSD00001), installed the normal way, is the test title.
# First send <build-root>\slipstream.pkg with Prospero Sender Ultra to
# /data/prospero-win/install/ on the PS5, and close Quantum Slipstream. Then, in WSL:
#   cd ~/ps5-build && bash receiver-app-0.14/tests/swap.sh swap
# and launch Quantum Slipstream. To put Sony's own copy back:
#   cd ~/ps5-build && bash receiver-app-0.14/tests/swap.sh restore
# Both renames stay on /user (/data is /user/data), so nothing is copied; Sony's copy waits in
# /data/prospero-win/install/app.pkg.sony.
set -euo pipefail
case "${1:-}" in swap|restore) ;; *) echo "usage: bash receiver-app-0.14/tests/swap.sh swap|restore" >&2; exit 2 ;; esac
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../.." && pwd)
host=$(grep -E '^PS5_HOST=' "$here/.env" 2>/dev/null | cut -d= -f2 || true)
port=$(grep -E '^FTP_PORT=' "$here/.env" 2>/dev/null | cut -d= -f2 || true)
python3 - "${host:-192.168.1.55}" "${port:-2121}" "$1" <<'PY'
import ftplib, sys
host, port, what = sys.argv[1], int(sys.argv[2]), sys.argv[3]
installed = "/user/app/QSSD00001/app.pkg"
ours = "/user/data/prospero-win/install/slipstream.pkg"
sony = "/user/data/prospero-win/install/app.pkg.sony"
SIZE = 6619136
ftp = ftplib.FTP()
ftp.connect(host, port, timeout=10)
ftp.login("anonymous", "codex")
def size(path):
    try:
        ftp.voidcmd("TYPE I")
        n = ftp.size(path)
    except ftplib.all_errors:
        return None
    return None if n is None or n < 0 or n >= 1 << 62 else n     # this server says -1 for a missing file
def move(a, b):
    ftp.rename(a, b)
    print("  moved", a, "->", b)
have = {p: size(p) for p in (installed, ours, sony)}
for p, s in have.items():
    print("  %-50s %s" % (p, "missing" if s is None else "%d bytes" % s))
if what == "swap":
    if have[sony] is not None:
        sys.exit("NOT DONE: Sony's copy is set aside already (swapped before?): run restore first")
    if have[installed] != SIZE or have[ours] != SIZE:
        sys.exit("NOT DONE: both files must be there at %d bytes (send slipstream.pkg with Ultra to /data/prospero-win/install/)" % SIZE)
    move(installed, sony)
    move(ours, installed)
    print("SWAPPED: Quantum Slipstream's app.pkg is now the file our receiver wrote. Launch it.")
else:
    if have[sony] != SIZE:
        sys.exit("NOT DONE: Sony's copy isn't set aside (%s): nothing to restore" % sony)
    if have[installed] is not None:
        move(installed, ours)
    move(sony, installed)
    print("RESTORED: Quantum Slipstream has Sony's own app.pkg again.")
ftp.quit()
PY
