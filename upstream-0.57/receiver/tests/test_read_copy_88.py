# Receiver 88: OP_READAT, SVC_READAT and SVC_COPY checked on a PC. Build first, in receiver-app-0.14/receiver:
#   gcc -O2 -w -DMUX_STDIN_TEST -DMUX_SVC_TEST -Dmain=mux_stdin_main -DFO_DIRECT_TO=\"$HOME/t88\" -o /tmp/mux88t mux_receiver.c rtl8157/rtl8157_hw.c -lpthread
# then run this file from $HOME/t88 (it makes root/ there).
import os, socket, struct, subprocess, sys, time, hashlib
root = os.path.abspath("root")
data = os.urandom(21 * 1024 * 1024 + 12345)
src = root + "/a/b/big.bin"
open(src, "wb").write(data)
open(root + "/a/b/small.bin", "wb").write(data[:777])
env = dict(os.environ, MUX_SVC_ROOT=root, MUX_SVC_PORT="19031", MUX_DATA_PORT="19030", MUX_FTP_PORT="12122", MUX_STREAM_PORT="19032", MUX_NO_ADAPTER="1")
p = subprocess.Popen(["/tmp/mux88t"], env=env, cwd=root, stdin=subprocess.PIPE, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
time.sleep(1.5)
def ra(s, n):
    b = b""
    while len(b) < n:
        c = s.recv(n - len(b))
        if not c: raise IOError("closed at %d of %d" % (len(b), n))
        b += c
    return b
ok = True
def say(c, t):
    global ok
    ok &= bool(c); print("PASS" if c else "FAIL", t)
try:
    s = socket.create_connection(("127.0.0.1", 19030), timeout=20)
    def readat(path, off, want):
        pb = path.encode()
        s.sendall(struct.pack("<IBBQQIIHH", 0x5053354D, 7, 0, off, 0, 0, want, len(pb), 0) + pb)
        h = ra(s, 13); word, size = struct.unpack("<IQ", h[1:13])
        return (ra(s, word), size) if h[0] == 1 else (None, word)
    got = b""; off = 0
    while off < len(data) + 1:
        d, size = readat(src, off, 4 << 20)
        if d is None: say(False, "lane readat error %d" % size); break
        if not d: break
        got += d; off += len(d)
    say(got == data, "OP_READAT: %d bytes back whole in 4 MB pieces" % len(got))
    d, size = readat(src, 1234567, 3000001); say(d == data[1234567:1234567+3000001] and size == len(data), "OP_READAT: an odd offset and length")
    d, size = readat(root + "/a/b/small.bin", 0, 1 << 20); say(d == data[:777], "OP_READAT: a 777-byte file")
    d, e = readat(root + "/a/b/none.bin", 0, 100); say(d is None and e == 2, "OP_READAT: a missing file is errno 2")
    v = socket.create_connection(("127.0.0.1", 19031), timeout=20)
    def svc(op, body):
        v.sendall(b"PWS1" + bytes([op]) + struct.pack("<I", len(body)) + body)
    svc(10, b"5000000\t9000001\t" + src.encode())
    err, size, n = struct.unpack("<iQI", ra(v, 16)); d = ra(v, n)
    say(err == 0 and d == data[5000000:14000001], "SVC_READAT: an odd offset and length")
    svc(10, b"%d\t4194304\t" % (len(data) - 100) + src.encode())
    err, size, n = struct.unpack("<iQI", ra(v, 16)); d = ra(v, n)
    say(err == 0 and d == data[-100:], "SVC_READAT: the file's last 100 bytes")
    for name in ("big.bin", "small.bin"):
        svc(8, (root + "/a/b/" + name).encode() + b"\0" + (root + "/a/b/copy-" + name).encode() + b"\0")
        err, files, nbytes = struct.unpack("<iIQ", ra(v, 16))
        state = 1
        for _ in range(100):
            svc(9, b""); st = ra(v, 29); state = st[0]
            if state != 1: break
            time.sleep(0.1)
        want = open(root + "/a/b/" + name, "rb").read()
        have = open(root + "/a/b/copy-" + name, "rb").read() if os.path.exists(root + "/a/b/copy-" + name) else b""
        say(err == 0 and state == 2 and have == want, "SVC_COPY: %s copied whole (state %d, err %d)" % (name, state, err))
finally:
    p.kill()
print("ALL PASS" if ok else "FAILURES")
