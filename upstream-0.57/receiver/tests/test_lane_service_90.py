#!/usr/bin/env python3
"""Receiver 90: the service port (9031: listings, files, settings) over a Realtek lane, on this PC.

Builds the receiver with -DRTL_TAP_TEST (the adapter is a Linux tap) and talks to port 9031 on the
lane's own TCP, with nothing going through a socket of the receiver's:
  1  at the lane's fixed address (a cable to the PC): a folder listed, a 24 MB file read back in
     4 MB pieces with every byte compared, 200 requests on one connection (their rate), a write
     outside /data/prospero-win refused, and a transfer connection (9030) still answering beside it
  2  at an address from a DHCP server (the adapter on a switch): the same folder listed there
Needs root and /dev/net/tun:
  cd ~/ps5-build && sudo python3 receiver-app-0.14/tests/test_lane_service_90.py
It checks the lane's stack, not the USB adapter: only a PS5 run does that."""
import os
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import test_lane_network_89 as net          # noqa: E402  (the tap, the DHCP server, the transfer port's packets)

SOURCE = net.SOURCE


def unpack(data, raw):
    """An LZ4 block."""
    out, at = bytearray(), 0
    while at < len(data):
        token = data[at]
        at += 1
        n = token >> 4
        if n == 15:
            while True:
                n += data[at]
                at += 1
                if data[at - 1] != 255:
                    break
        out += data[at:at + n]
        at += n
        if at >= len(data):
            break
        back = data[at] | data[at + 1] << 8
        at += 2
        n = token & 15
        if n == 15:
            while True:
                n += data[at]
                at += 1
                if data[at - 1] != 255:
                    break
        for _ in range(n + 4):
            out.append(out[-back])
    assert len(out) == raw, (len(out), raw)
    return bytes(out)


def ask(s, op, body):
    s.sendall(b"PWS1" + bytes([op]) + struct.pack("<I", len(body)) + body)


def listing(s, folder):
    ask(s, 2, folder.encode() + b"\0")
    raw, packed = struct.unpack("<II", net.recv_all(s, 8))
    data = net.recv_all(s, packed)
    return (unpack(data, raw) if packed != raw else data).decode()


def read_at(s, path, at, want):
    ask(s, 10, ("%d\t%d\t%s" % (at, want, path)).encode())
    err, size, got = struct.unpack("<iQI", net.recv_all(s, 16))
    assert err == 0, "read refused: errno %d" % err
    return net.recv_all(s, got), size


def service(local, remote, timeout=20):
    s = socket.socket()
    s.settimeout(timeout)
    s.bind((local, 0))
    s.connect((remote, 9031))
    return s


def main():
    if os.geteuid() != 0 or not os.path.exists("/dev/net/tun") or not shutil.which("gcc"):
        print("SKIPPED: needs root (sudo), /dev/net/tun and gcc")
        return 1
    with tempfile.TemporaryDirectory() as tmp:
        binary = Path(tmp) / "mux_rtl_tap"
        subprocess.run(["gcc", "-O2", "-DRTL_TAP_TEST", "-o", str(binary), str(SOURCE / "mux_receiver.c"),
                        str(SOURCE / "rtl8157/rtl8157_hw.c"), "-lpthread"], check=True, capture_output=True)
        folder = Path(tmp) / "games"
        folder.mkdir()
        data = os.urandom((24 << 20) + 777)
        (folder / "big.bin").write_bytes(data)
        for i in range(40):
            (folder / ("file-number-%02d.dat" % i)).write_bytes(b"x" * i)

        def check_listing(text):
            rows = text.splitlines()
            assert rows[0] == "D\t0\t%s" % folder, rows[0]
            names = sorted(row.split("\t")[3] for row in rows[1:])
            assert names == sorted(p.name for p in folder.iterdir()), names
            sizes = {row.split("\t")[3]: int(row.split("\t")[1]) for row in rows[1:]}
            assert sizes["big.bin"] == len(data) and sizes["file-number-07.dat"] == 7, sizes

        def cable():
            net.tap_up(net.TAP, "10.0.2.1")
            time.sleep(1)
            s = service("10.0.2.1", "10.0.2.2")
            check_listing(listing(s, str(folder)))
            print("ok    1a  a folder of 41 files listed over the lane's service port")
            out, began = bytearray(), time.time()
            for at in range(0, len(data), 4 << 20):
                piece, size = read_at(s, str(folder / "big.bin"), at, 4 << 20)
                assert size == len(data)
                out += piece
            took = time.time() - began
            assert bytes(out) == data, "the bytes read back differ"
            print("ok    1b  %d MB read back over it, every byte right (%.0f MB/s)" % (len(data) >> 20, len(data) / 1048576 / took))
            began = time.time()
            for _ in range(200):
                check_listing(listing(s, str(folder)))
            took = time.time() - began
            assert took < 20, "200 listings took %.1f s" % took
            print("ok    1c  200 listings on one connection in %.1f s (%.0f a second)" % (took, 200 / took))
            ask(s, 4, b"/etc/prospero-test.conf\0network = 1\n")
            assert net.recv_all(s, 1) == b"\0", "a write outside /data/prospero-win was taken"
            assert not os.path.exists("/etc/prospero-test.conf")
            print("ok    1d  a write outside /data/prospero-win is refused, as on a socket")
            t = net.connect("10.0.2.1", "10.0.2.2")
            line = net.status(t)
            t.close()
            assert "receiver 90" in line, line
            check_listing(listing(s, str(folder)))
            s.close()
            print("ok    1e  the transfer port answers beside it, and the service connection carries on")

        def on_a_network():
            net.tap_up(net.TAP, "192.168.77.1")
            router = net.Router("192.168.77.1", 600, "192.168.77.50")
            router.start()
            try:
                def reach():
                    try:
                        return service("192.168.77.1", "192.168.77.50", 3)
                    except OSError:
                        return None
                s = net.wait_for(reach, 15)
                assert s, "the service port doesn't answer at the address the DHCP server gave"
                check_listing(listing(s, str(folder)))
                s.close()
                print("ok    2   the same folder listed at the address a DHCP server gave the lane (192.168.77.50:9031)")
            finally:
                router.close()

        net.run(binary, tmp, 0, cable)
        net.run(binary, tmp, 1, on_a_network)
    print("\nALL PASSED")
    return 0


if __name__ == "__main__":
    sys.exit(main())
