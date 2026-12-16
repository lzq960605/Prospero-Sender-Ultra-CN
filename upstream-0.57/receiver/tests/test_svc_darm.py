"""Stream buffer v1: the "darm" drive op on the service port (the payload-style build, without the app's playgo_fill.c).
   cd <source folder>/receiver && gcc -O1 -DMUX_STDIN_TEST -DMUX_SVC_TEST -Dmain=mux_stdin_main -o /tmp/rx_svc mux_receiver.c rtl8157/rtl8157_hw.c -lpthread && python3 ../tests/test_svc_darm.py /tmp/rx_svc
Without the app, playgo_stream_arm isn't there: darm must answer ENOTSUP (so Sender Ultra streams the old way), refuse paths
outside /data/prospero-win/install/, and leave dopen as it was."""
import os, socket, struct, subprocess, sys, tempfile, time, pathlib
binary = sys.argv[1]
root = pathlib.Path(tempfile.mkdtemp())
(root / "data/prospero-win/install").mkdir(parents=True)
env = dict(os.environ, MUX_SVC_ROOT=str(root), MUX_SVC_PORT="19932")
p = subprocess.Popen([binary], env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
time.sleep(0.5)
def drive(body):
    s = socket.create_connection(("127.0.0.1", 19932), 3)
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
    e = drive("darm\t0\t/data/prospero-win/install/game.pkg")
    check(e[0] in (45, 95), "darm without the app's stream buffer: ENOTSUP (45 on the PS5, 95 on Linux): %r" % (e,))
    e = drive("darm\t0\t/data/elsewhere/game.pkg")
    check(e[0] == 1, "darm outside /data/prospero-win/install/ is refused (EPERM): %r" % (e,))
    e = drive("darm\t0\t/data/prospero-win/install/../x.pkg")
    check(e[0] == 1, "darm with .. is refused (EPERM): %r" % (e,))
    e = drive("dopen\t0\t/data/prospero-win/install/game.pkg")
    check(e[0] != 0 or e[2] != 0, "dopen still answers as before (here: no installer, so not opened): %r" % (e,))
finally:
    p.terminate()
print("all passed" if not fails else "%d FAILED" % fails)
