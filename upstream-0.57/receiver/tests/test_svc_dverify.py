"""Stream verify v1: the "dverify" drive op on the service port (the payload-style build, without the app's playgo_fill.c).
   cd <source folder>/receiver && gcc -O1 -DMUX_STDIN_TEST -DMUX_SVC_TEST -Dmain=mux_stdin_main -o /tmp/rx_svc mux_receiver.c rtl8157/rtl8157_hw.c -lpthread && python3 ../tests/test_svc_dverify.py /tmp/rx_svc
Without the app, playgo_stream_verify isn't there: dverify must answer ENOTSUP with no ranges after it, and EINVAL for a
range it can't read. (With the app and no stream open it answers EBADF, 9: that is how Sender Ultra 0.39 knows the check
is there. tests/test_stream_verify.c covers the check itself.)"""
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
    s.settimeout(0.5)
    try: extra = s.recv(64)
    except socket.timeout: extra = b""
    s.close()
    return struct.unpack("<iII", a), extra
fails = 0
def check(c, what):
    global fails
    print(("  ok   " if c else "  FAIL ") + what); fails += 0 if c else 1
try:
    e, extra = drive("dverify\t0\t0:0")
    check(e[0] in (45, 95) and e[1] == 0 and extra == b"", "dverify without the app: ENOTSUP (45 on the PS5, 95 on Linux), no ranges: %r" % (e,))
    e, extra = drive("dverify\t0\t65536:1048576")
    check(e[0] in (45, 95) and e[1] == 0 and extra == b"", "with a byte range: the same: %r" % (e,))
    e, extra = drive("dverify\t0\tsomething")
    check(e[0] == 22 and e[1] == 0 and extra == b"", "a range it can't read: EINVAL, no ranges: %r" % (e,))
    e, extra = drive("dabort\t0\t")
    check(len(extra) == 0, "dabort still answers 12 bytes as before: %r" % (e,))
finally:
    p.terminate()
print("all passed" if not fails else "%d FAILED" % fails)
sys.exit(1 if fails else 0)
