"""drive space v1: the "statfs" drive op on the service port.
   cd <source folder>/receiver && gcc -O1 -DMUX_STDIN_TEST -DMUX_SVC_TEST -Dmain=mux_stdin_main -o /tmp/rx_svc mux_receiver.c rtl8157/rtl8157_hw.c -lpthread && python3 ../tests/test_drive_space.py /tmp/rx_svc"""
import os, socket, struct, subprocess, sys, tempfile, time, pathlib
binary = sys.argv[1]
root = pathlib.Path(tempfile.mkdtemp())
(root / "data/prospero-win/install").mkdir(parents=True)
env = dict(os.environ, MUX_SVC_ROOT=str(root), MUX_SVC_PORT="19933")
p = subprocess.Popen([binary], env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
time.sleep(0.5)
def drive(body):
    s = socket.create_connection(("127.0.0.1", 19933), 3)
    b = body.encode()
    s.sendall(b"PWS1" + bytes([5]) + struct.pack("<I", len(b)) + b)
    a = b""
    while len(a) < 12: a += s.recv(12 - len(a))
    s.close()
    return struct.unpack("<iII", a)
fails = 0
def check(c, what):
    global fails
    print(("  ok   " if c else "  FAIL ") + what); fails += 0 if c else 1
try:
    st = os.statvfs(root)
    free, total = st.f_bavail * st.f_frsize >> 20, st.f_blocks * st.f_frsize >> 20
    e = drive("statfs\t0\t/data/prospero-win/install")
    check(e[0] == 0 and abs(e[1] - free) < 256 and abs(e[2] - total) < 2, "an existing folder: free %d MiB of %d (statvfs: %d of %d): %r" % (e[1], e[2], free, total, e))
    e = drive("statfs\t0\t/data/prospero-win/install/not made yet/game.pkg")
    check(e[0] == 0 and abs(e[2] - total) < 2, "a folder not made yet: its drive's: %r" % (e,))
    e = drive("statfs\t0\t/etc")
    check(e[0] == 1, "outside /data, /user and /mnt: refused (EPERM): %r" % (e,))
    e = drive("statfs\t0\t/data/../etc")
    check(e[0] == 1, "with ..: refused (EPERM): %r" % (e,))
    e = drive("wake\t0\t/data/prospero-win/x")
    check(e[0] != 0, "the other drive ops answer as before (wake with 0 MB: refused): %r" % (e,))
finally:
    p.terminate()
print("all passed" if not fails else "%d FAILED" % fails)
