#!/usr/bin/env python3
"""Receiver app 0.56: the frame pool (mux_receiver.c, pump_pool_*).

Frames of 1 MB and more are used again instead of a malloc() and a free() each (in the app: a direct-memory
map and unmap each). Checked here, on a PC, through the receiver's stdin test build:
  - with the pool on, most frames take a block used before, the pool never holds more than pump_pool_mb,
    and every file arrives byte for byte, the answers in order;
  - frames of two sizes don't take each other's blocks when those are much larger;
  - with pump_pool_mb = 0 (the payload receiver's default) nothing is pooled, as before.

    cd receiver && gcc -O1 -DMUX_STDIN_TEST -o /tmp/rx_stdin mux_receiver.c rtl8157/rtl8157_hw.c -lpthread
    python3 ../tests/test_pump_pool_56.py /tmp/rx_stdin
"""
import os, re, struct, subprocess, sys, tempfile, hashlib

PAD_UNIT = 512      # USB_PAD_UNIT: a frame whose length is a multiple of it is followed by one pad byte
MB = 1 << 20
checks = failed = 0

def check(ok, text):
    global checks, failed
    checks += 1
    if not ok:
        failed += 1
        print("FAIL ", text)

def frame(path, offset, total, data):
    p = path.encode()
    head = struct.pack("<IBBQQIIHH", 0x5053354D, 1, 0, offset, total, len(data), len(data), len(p), 0)
    out = head + p + data
    if len(out) % PAD_UNIT == 0:
        out += b"\0"
    return out

def run(rx, conf_text, sizes, label):
    with tempfile.TemporaryDirectory() as root:
        conf = os.path.join(root, "receiver.conf")
        with open(conf, "w") as f:
            f.write(conf_text)
        target = os.path.join(root, "out", "big.bin")
        os.makedirs(os.path.dirname(target))
        body = os.urandom(sum(sizes))
        stream, at = [], 0
        for n in sizes:
            stream.append(frame(target, at, len(body), body[at:at + n]))
            at += n
        # some pieces go nowhere (the link test's /dev/null/): frames all the same
        for i in range(8):
            stream.append(frame("/dev/null/pool-test/x.bin", i * 2 * MB, 16 * MB, body[:2 * MB]))
        env = dict(os.environ, MUX_RECEIVER_CONF=conf, MUX_PUMP_POOL_PRINT="1", MUX_RECEIVER_PROFILE=os.path.join(root, "none.conf"))
        done = subprocess.run([rx], input=b"".join(stream), stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=env, timeout=120)
        want = len(sizes) + 8
        check(done.returncode == 0, "%s: the receiver ended with %d" % (label, done.returncode))
        check(done.stdout == b"\x01" * want, "%s: %d answers of %d, all 'done'" % (label, done.stdout.count(b"\x01"), want))
        got = open(target, "rb").read() if os.path.exists(target) else b""
        check(hashlib.sha256(got).digest() == hashlib.sha256(body).digest(), "%s: the file arrived byte for byte (%d of %d bytes)" % (label, len(got), len(body)))
        m = re.search(rb"pump pool: (\d+) bytes in it, (\d+) frames took a block used before, (\d+) a new one, limit (\d+) MB", done.stderr)
        check(m is not None, "%s: the pool's line is printed" % label)
        return [int(x) for x in m.groups()] if m else [0, 0, 0, 0]

def main():
    rx = sys.argv[1] if len(sys.argv) > 1 else "/tmp/rx_stdin"
    # pool on: 60 frames of 2 MB
    held, taken, made, limit = run(rx, "pump_pool_mb = 64\n", [2 * MB] * 60, "pool 64 MB")
    print("   pool 64 MB: %d bytes held at the end, %d frames took a used block, %d a new one" % (held, taken, made))
    check(limit == 64 and taken + made == 68, "pool 64 MB: 68 large frames counted (%d + %d)" % (taken, made))
    check(taken >= 40, "pool 64 MB: most frames took a block used before (%d of %d)" % (taken, taken + made))
    check(held <= 64 * MB, "pool 64 MB: it holds %d bytes at the end" % held)
    # a pool that holds one block only
    held, taken, made, limit = run(rx, "pump_pool_mb = 3\n", [2 * MB] * 40, "pool 3 MB")
    check(held <= 3 * MB, "pool 3 MB: it holds %d bytes at the end" % held)
    check(taken + made == 48, "pool 3 MB: 48 large frames counted (%d + %d)" % (taken, made))
    # two sizes: 2 MB frames may not sit in 6 MB blocks (more than a quarter larger), and the other way round can't be
    held, taken, made, limit = run(rx, "pump_pool_mb = 64\n", [6 * MB, 2 * MB] * 20, "two sizes")
    check(taken >= 20, "two sizes: frames still took blocks used before (%d of %d)" % (taken, taken + made))
    # the pool off: as 0.55
    held, taken, made, limit = run(rx, "pump_pool_mb = 0\n", [2 * MB] * 30, "pool off")
    check(held == 0 and taken == 0 and made == 0, "pool off: nothing pooled (%d bytes, %d, %d)" % (held, taken, made))
    # frames under 1 MB never go through it
    held, taken, made, limit = run(rx, "pump_pool_mb = 64\n", [512 * 1024] * 30, "small frames")
    check(taken + made == 8, "small frames: only the eight 2 MB ones went through the pool (%d + %d)" % (taken, made))
    print("%d checks, %d failed" % (checks, failed))
    return 1 if failed else 0

if __name__ == "__main__":
    sys.exit(main())
