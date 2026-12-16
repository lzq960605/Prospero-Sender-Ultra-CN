"""Receiver 91: finst / fstat on the service port (the payload-style build, without the app).
   cd ~/ps5-build/receiver-app-0.17/receiver && gcc -O1 -DMUX_STDIN_TEST -DMUX_SVC_TEST -Dmain=mux_stdin_main -o /tmp/rx_svc mux_receiver.c rtl8157/rtl8157_hw.c -lpthread && python3 ../tests/test_svc_finst_91.py /tmp/rx_svc"""
import os, socket, struct, subprocess, sys, tempfile, time, pathlib
binary = sys.argv[1]
root = pathlib.Path(tempfile.mkdtemp())
inst = root / "data/prospero-win/install"; inst.mkdir(parents=True)
pkg = inst / "game.pkg"; pkg.write_bytes(b"\x7fCNT" + os.urandom(5000))
slip = root / "slip"; slip.mkdir()
env = dict(os.environ, MUX_SVC_ROOT=str(root), MUX_SVC_PORT="19931", MUX_SLIP_DIR=str(slip), MUX_SLIPSTREAM="games",
           MUX_SLIP_FAKE="0", MUX_LOCAL_FAKE_OUT=str(root / "installed.pkg"))
p = subprocess.Popen([binary], env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
time.sleep(0.5)
def drive(body):
    s = socket.create_connection(("127.0.0.1", 19931), 3)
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
    e = drive("finst\t0\t/data/elsewhere/game.pkg")
    check(e[0] == 1, "finst outside /data/prospero-win/install/ is refused (EPERM): %r" % (e,))
    e = drive("finst\t0\t" + str(pkg).replace(str(root), "") )
    check(e[0] in (45, 95), "finst in /data/prospero-win/install/ without the app's fast install: ENOTSUP (45 on the PS5, 95 on Linux): %r" % (e,))
    # the svc test root: paths inside it are taken by linst; finst needs the install prefix, so check linst still works
    e = drive("linst\t0\t" + str(pkg))
    check(e[0] == 0 and e[1] == 0, "linst still asks the (pretend) installer in games mode: %r" % (e,))
    e = drive("fstat\t0\t/data/prospero-win/install/game.pkg")
    check(e[0] in (45, 95), "fstat without the app's fast install answers ENOTSUP: %r" % (e,))
finally:
    p.terminate()
print("all passed" if not fails else "%d FAILED" % fails)
