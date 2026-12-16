"""Receiver app 0.49: the limit on the frames a connection holds (pump_held_mb), on a PC.
   cd <source folder>/receiver && gcc -O1 -DMUX_STDIN_TEST -o /tmp/rx_stdin mux_receiver.c rtl8157/rtl8157_hw.c -lpthread && python3 ../tests/test_pump_held_49.py /tmp/rx_stdin
One connection (stdin) sends a 320 MB file in 8 MB chunks to a drive made slow (MUX_OPEN_DELAY_MS). Without a limit the
connection holds 8 frames read ahead plus one per writer (about 96 MB); with pump_held_mb = 64 it must never hold more
than 64 MB plus the one frame a connection always gets, must wait for room, and the file must arrive whole."""
import os, struct, subprocess, sys, tempfile, pathlib, hashlib
binary = sys.argv[1]
CH, N = (8 << 20), int(os.environ.get("TN", "40"))
fails = 0
def check(c, what):
    global fails
    print(("  ok   " if c else "  FAIL ") + what)
    fails += 0 if c else 1
def run(limit_mb):
    root = pathlib.Path(tempfile.mkdtemp())
    conf = root / "receiver.conf"
    conf.write_text("" if limit_mb is None else "pump_held_mb=%d\n" % limit_mb)
    out = root / "big.bin"
    path = str(out).encode()
    data = os.urandom(CH)
    stream = bytearray()
    for i in range(N):
        body = bytes([i]) + data[1:]
        hdr = struct.pack("<IBBQQIIHH", 0x5053354D, 1, 0, i * CH, N * CH, CH, CH, len(path), 0)
        frame = hdr + path + body
        stream += frame + (b"\0" if len(frame) % 512 == 0 else b"")
    env = dict(os.environ, MUX_RECEIVER_CONF=str(conf), MUX_OPEN_DELAY_MS=os.environ.get("TD", "1500"), MUX_PUMP_HELD_PRINT="1",
               MUX_LAN_LOG=str(root / "lan.log"))
    p = subprocess.run([binary], input=bytes(stream), env=env, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, timeout=120)
    line = [l for l in p.stderr.decode(errors="replace").splitlines() if l.startswith("pump held:")]
    want = hashlib.sha256(b"".join(bytes([i]) + data[1:] for i in range(N))).hexdigest()
    got = hashlib.sha256(out.read_bytes()).hexdigest() if out.exists() else ""
    nums = [int(w) for w in line[0].replace(",", " ").split() if w.isdigit()] if line else [0, 0, 0, 0]
    return got == want, nums
ok, (now, peak, waits, limit) = run(None)
print("no pump_held_mb line (the default, 1024 MB):")
check(ok, "the file arrived whole")
check(limit == 1024 and waits == 0 and now == 0, "limit 1024 MB, never waited, nothing held at the end (peak %.0f MB)" % (peak / 1048576))
free_peak = peak
ok, (now, peak, waits, limit) = run(64)
print("pump_held_mb=64:")
check(ok, "the file arrived whole")
check(limit == 64 and waits > 0, "the connection waited for room (%d times)" % waits)
check(peak <= (64 << 20) + CH + 4096 and peak < free_peak, "never more than 64 MB and one frame held: %.0f MB (without the limit: %.0f MB)" % (peak / 1048576, free_peak / 1048576))
check(now == 0, "nothing held at the end")
print("\nALL CHECKS PASSED" if not fails else "\n%d FAILED" % fails)
sys.exit(1 if fails else 0)
