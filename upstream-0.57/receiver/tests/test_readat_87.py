#!/usr/bin/env python3
"""Receiver 87's OP_READAT (a piece of a file sent back over a Realtek lane), on this PC.

Builds the receiver with -DRTL_TAP_TEST: the adapter is a Linux tap, so the lane's own TCP
stack talks to Linux's. Reads a 96 MB file back over 4 connections in 4 MB pieces and compares
every byte, first on a clean link, then with frames lost. Needs root and /dev/net/tun:
  cd ~/ps5-build && sudo bash receiver-app-0.5/tests/run-readat-test-87.sh
It checks the sending side of the stack, not the USB adapter: only a PS5 run does that."""
import fcntl
import os
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
SOURCE = HERE.parent / "receiver"
PIECE = 4 << 20


def tap_up(name, address, mtu):
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    request = struct.pack("16sH2s4s8s", name.encode(), socket.AF_INET, b"\0\0", socket.inet_aton(address), b"\0" * 8)
    for _ in range(50):
        try:
            fcntl.ioctl(s, 0x8916, request)
            break
        except OSError:
            time.sleep(0.1)
    mask = struct.pack("16sH2s4s8s", name.encode(), socket.AF_INET, b"\0\0", socket.inet_aton("255.255.255.0"), b"\0" * 8)
    fcntl.ioctl(s, 0x891C, mask)
    fcntl.ioctl(s, 0x8922, struct.pack("16si", name.encode(), mtu))
    flags = struct.unpack("16sh", fcntl.ioctl(s, 0x8913, struct.pack("16sh", name.encode(), 0)))[1]
    fcntl.ioctl(s, 0x8914, struct.pack("16sh", name.encode(), flags | 0x41))


def packet(op, offset, raw, path):
    p = path.encode()
    return struct.pack("<IBBQQIIHH", 0x5053354D, op, 0, offset, 0, 0, raw, len(p), 0) + p


def recv_all(s, n):
    parts, got = [], 0
    while got < n:
        b = s.recv(min(1 << 20, n - got))
        if not b:
            raise IOError("the connection ended after %d of %d bytes" % (got, n))
        parts.append(b)
        got += len(b)
    return b"".join(parts)


def connect():
    s = socket.socket()
    s.settimeout(40)
    s.bind(("10.0.2.1", 0))
    s.connect(("10.0.2.2", 9030))
    return s


def readat(s, path, offset, want):
    s.sendall(packet(7, offset, want, path))
    head = recv_all(s, 13)
    word, size = struct.unpack("<IQ", head[1:13])
    if head[0] != 1:
        return None, word, size
    return recv_all(s, word), 0, size


def one_run(binary, tmp, data, path, env_extra, label):
    env = dict(os.environ, RL_TAP="rltest0", **env_extra)
    process = subprocess.Popen([str(binary)], cwd=tmp, env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    try:
        time.sleep(1)
        tap_up("rltest0", "10.0.2.1", 9000)
        time.sleep(1)
        s = connect()
        s.sendall(packet(4, 0, 0, ""))                      # OP_STATUS
        head = recv_all(s, 3)
        line = recv_all(s, struct.unpack("<H", head[1:3])[0]).decode(errors="replace")
        assert "receiver 87" in line, line
        # refusals: a file that isn't there, a path that isn't absolute
        got, err, _ = readat(s, path + ".missing", 0, 1000)
        assert got is None and err == 2, (got, err)
        got, err, _ = readat(s, "relative/name", 0, 1000)
        assert got is None and err == 1, (got, err)
        # a small read, a read past the end, and the file's size
        got, _, size = readat(s, path, 5, 1000)
        assert got == data[5:1005] and size == len(data), (len(got or b""), size)
        got, _, size = readat(s, path, len(data) - 10, 1000)
        assert got == data[-10:], len(got)
        got, _, _ = readat(s, path, len(data) + 5, 1000)
        assert got == b""
        s.close()
        # the whole file, 4 connections, 4 MB pieces
        offsets = list(range(0, len(data), PIECE))
        lock = threading.Lock()
        out = bytearray(len(data))
        errors = []

        def worker():
            try:
                c = connect()
                while True:
                    with lock:
                        if not offsets:
                            break
                        at = offsets.pop()
                    piece, err, _ = readat(c, path, at, PIECE)
                    if piece is None:
                        raise IOError("refused: errno %d" % err)
                    out[at:at + len(piece)] = piece
                c.close()
            except Exception as e:      # noqa: BLE001
                errors.append(repr(e))

        began = time.time()
        threads = [threading.Thread(target=worker) for _ in range(4)]
        for t in threads:
            t.start()
        for t in threads:
            t.join()
        took = time.time() - began
        assert not errors, errors
        assert bytes(out) == data, "the bytes read back differ"
        print("ok    %s: %d MB read back over 4 connections, every byte right, %.0f MB/s" % (label, len(data) >> 20, len(data) / 1048576 / took))
    finally:
        process.terminate()
        process.wait()
        log = Path(tmp) / "rtl-link.log"
        if log.exists():
            text = log.read_text(errors="replace")
            for row in text.splitlines():
                if "receiver 87" in row or "file piece" in row:
                    print("      log: " + row[-150:])


def main():
    if os.geteuid() != 0 or not os.path.exists("/dev/net/tun") or not shutil.which("gcc"):
        print("SKIPPED: needs root (sudo), /dev/net/tun and gcc")
        return 1
    with tempfile.TemporaryDirectory() as tmp:
        binary = Path(tmp) / "mux_rtl_tap"
        subprocess.run(["gcc", "-O2", "-DRTL_TAP_TEST", "-o", str(binary), str(SOURCE / "mux_receiver.c"),
                        str(SOURCE / "rtl8157/rtl8157_hw.c"), "-lpthread"], check=True, capture_output=True)
        data = os.urandom((96 << 20) + 12345)
        path = str(Path(tmp) / "readback.bin")
        Path(path).write_bytes(data)
        one_run(binary, tmp, data, path, {}, "clean link")
        time.sleep(1)
        one_run(binary, tmp, data, path, {"RL_TAP_DROP": "400", "RL_TAP_BADSUM": "7"}, "the PC's frames lost on the way (its acknowledgements)")
        time.sleep(1)
        one_run(binary, tmp, data, path, {"RL_TAP_TXDROP": "300"}, "the lane's frames lost on the way (file data, resent)")
    print("\nALL PASSED")
    return 0


if __name__ == "__main__":
    sys.exit(main())
