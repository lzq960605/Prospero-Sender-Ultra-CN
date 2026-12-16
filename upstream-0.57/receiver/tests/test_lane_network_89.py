#!/usr/bin/env python3
"""Receiver 89's "on a network" switch for a Realtek lane, on this PC.

Builds the receiver with -DRTL_TAP_TEST: the adapter is a Linux tap, so the lane's own network
stack talks to Linux's, and a small DHCP server here plays the router. Checked:
  1  switch on, a DHCP server on the cable: the lane takes the address, says it in its status,
     answers on it (a 24 MB file read back, every byte compared), keeps its own DHCP server
     quiet, renews the lease, and gives the address up when the switch goes off
  2  switch on, no DHCP server (a cable to a PC): after three tries the lane's own DHCP server
     gives the PC 10.0.2.1 as before, and 10.0.2.2 answers
  3  switch off: the lane never asks, and its DHCP server answers at once, as before
Needs root and /dev/net/tun:
  cd ~/ps5-build && sudo python3 receiver-app-0.14/tests/test_lane_network_89.py
It checks the lane's stack, not the USB adapter or a real switch: only a PS5 run does that."""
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
TAP = "rlnet0"
MAGIC = b"\x63\x82\x53\x63"


def tap_up(name, address, mtu=1500):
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


def options(message):
    found, at = {}, 240
    while at < len(message) and message[at] != 255:
        if message[at] == 0:
            at += 1
            continue
        found[message[at]] = message[at + 2:at + 2 + message[at + 1]]
        at += 2 + message[at + 1]
    return found


class Router(threading.Thread):
    """A DHCP server on the tap: offers one address, with a short lease."""

    def __init__(self, own, lease, give):
        super().__init__(daemon=True)
        self.own, self.lease, self.give = own, lease, give
        self.seen = []                                  # (time, message type, has it the address already)
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1)
        self.sock.setsockopt(socket.SOL_SOCKET, 25, TAP.encode())       # SO_BINDTODEVICE
        self.sock.bind(("", 67))
        self.sock.settimeout(0.5)
        self.stop = False

    def run(self):
        while not self.stop:
            try:
                message, _ = self.sock.recvfrom(2048)
            except socket.timeout:
                continue
            except OSError:
                return
            if len(message) < 240 or message[0] != 1 or message[236:240] != MAGIC:
                continue
            opts = options(message)
            kind = opts.get(53, b"\0")[0]
            self.seen.append((time.time(), kind, message[12:16] != b"\0\0\0\0"))
            if kind not in (1, 3):
                continue
            reply = bytearray(300)
            reply[0:3] = b"\x02\x01\x06"
            reply[4:8] = message[4:8]
            reply[10:12] = message[10:12]
            reply[16:20] = socket.inet_aton(self.give)
            reply[20:24] = socket.inet_aton(self.own)
            reply[28:44] = message[28:44]
            reply[236:240] = MAGIC
            body = bytes([53, 1, 2 if kind == 1 else 5, 54, 4]) + socket.inet_aton(self.own)
            body += bytes([51, 4]) + struct.pack(">I", self.lease) + bytes([1, 4]) + socket.inet_aton("255.255.255.0")
            body += bytes([3, 4]) + socket.inet_aton(self.own) + b"\xff"
            reply[240:240 + len(body)] = body
            self.sock.sendto(bytes(reply), ("255.255.255.255", 68))

    def close(self):
        self.stop = True
        self.join()
        self.sock.close()


def ask_lane_for_address(wait):
    """A DHCPDISCOVER from this PC; the address a server on the cable offers, or None."""
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1)
    s.setsockopt(socket.SOL_SOCKET, 25, TAP.encode())
    s.bind(("", 68))
    s.settimeout(wait)
    message = bytearray(300)
    message[0:3] = b"\x01\x01\x06"
    message[4:8] = b"\x12\x34\x56\x78"
    message[10:12] = b"\x80\x00"
    message[28:34] = b"\x02\x11\x22\x33\x44\x55"
    message[236:240] = MAGIC
    message[240:244] = bytes([53, 1, 1, 255])
    try:
        s.sendto(bytes(message), ("255.255.255.255", 67))
        while True:
            reply, _ = s.recvfrom(2048)
            if len(reply) >= 240 and reply[0] == 2 and reply[4:8] == b"\x12\x34\x56\x78":
                return socket.inet_ntoa(reply[16:20])
    except socket.timeout:
        return None
    finally:
        s.close()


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


def connect(local, remote, timeout=10):
    s = socket.socket()
    s.settimeout(timeout)
    s.bind((local, 0))
    s.connect((remote, 9030))
    return s


def status(s):
    s.sendall(packet(4, 0, 0, ""))
    head = recv_all(s, 3)
    return recv_all(s, struct.unpack("<H", head[1:3])[0]).decode(errors="replace")


def read_back(s, path, size):
    out, piece = bytearray(), 4 << 20
    for at in range(0, size, piece):
        s.sendall(packet(7, at, piece, path))
        head = recv_all(s, 13)
        assert head[0] == 1, "the read was refused"
        out += recv_all(s, struct.unpack("<IQ", head[1:13])[0])
    return bytes(out)


def wait_for(what, seconds, step=0.25):
    until = time.time() + seconds
    while time.time() < until:
        value = what()
        if value:
            return value
        time.sleep(step)
    return None


def log_lines(tmp):
    log = Path(tmp) / "rtl-link.log"
    return [row for row in log.read_text(errors="replace").splitlines() if "network" in row or "DHCP" in row] if log.exists() else []


def run(binary, tmp, switch, body):
    for name in ("rtl-link.log", "lane-network.conf"):
        if (Path(tmp) / name).exists():
            (Path(tmp) / name).unlink()
    if switch is not None:
        (Path(tmp) / "lane-network.conf").write_text("network = %d\n" % switch)
    process = subprocess.Popen([str(binary)], cwd=tmp, env=dict(os.environ, RL_TAP=TAP), stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    try:
        time.sleep(1)
        body()
    except BaseException:
        for row in log_lines(tmp):
            print("      log: " + row[-170:])
        raise
    finally:
        process.terminate()
        process.wait()
        time.sleep(1)


def main():
    if os.geteuid() != 0 or not os.path.exists("/dev/net/tun") or not shutil.which("gcc"):
        print("SKIPPED: needs root (sudo), /dev/net/tun and gcc")
        return 1
    with tempfile.TemporaryDirectory() as tmp:
        binary = Path(tmp) / "mux_rtl_tap"
        subprocess.run(["gcc", "-O2", "-DRTL_TAP_TEST", "-o", str(binary), str(SOURCE / "mux_receiver.c"),
                        str(SOURCE / "rtl8157/rtl8157_hw.c"), "-lpthread"], check=True, capture_output=True)
        data = os.urandom((24 << 20) + 321)
        path = str(Path(tmp) / "readback.bin")
        Path(path).write_bytes(data)

        def on_a_network():
            tap_up(TAP, "192.168.77.1")
            router = Router("192.168.77.1", 60, "192.168.77.50")
            router.start()
            try:
                def bound():
                    try:
                        s = connect("192.168.77.1", "192.168.77.50", 2)
                    except OSError:
                        return None
                    return s
                s = wait_for(bound, 15)
                assert s, "nothing answers at 192.168.77.50, the address the DHCP server gave"
                line = status(s)
                assert "receiver 9" in line and "network 192.168.77.50" in line, line
                print("ok    1a  the lane took 192.168.77.50 from the DHCP server and says so: ..." + line[line.find("RTL"):][:110])
                assert read_back(s, path, len(data)) == data, "the bytes read back over the network address differ"
                print("ok    1b  %d MB read back over the network address, every byte right" % (len(data) >> 20))
                s.close()
                # this PC asks for an address: only the router may answer (with .50), never the lane's own server (10.0.2.1)
                offered = ask_lane_for_address(3)
                assert offered != "10.0.2.1", "the lane's own DHCP server answered on a network"
                print("ok    1c  the lane's own DHCP server stays quiet on a network")
                # the lease is 60 s: the lane asks to keep it at 30 s
                started = time.time()
                renewed = wait_for(lambda: [m for m in router.seen if m[1] == 3 and m[2]], 40, 1)
                assert renewed, "the lane didn't renew its lease: %r" % router.seen
                print("ok    1d  the lease was renewed (asked %.0f s after the wait began)" % (renewed[0][0] - started))
                # the switch goes off: the address is given up
                (Path(tmp) / "lane-network.conf").write_text("network = 0\n")
                time.sleep(4)
                try:
                    connect("192.168.77.1", "192.168.77.50", 3).close()
                    raise AssertionError("192.168.77.50 still answers with the switch off")
                except OSError:
                    pass
                print("ok    1e  with the switch off the address is given up")
            finally:
                router.close()

        def cable_to_a_pc():
            tap_up(TAP, "10.0.2.1")
            early = ask_lane_for_address(2)
            assert early is None, "the lane's DHCP server answered before its own asking had failed (%s)" % early
            offered = wait_for(lambda: ask_lane_for_address(2), 14, 0.1)
            assert offered == "10.0.2.1", "the lane's DHCP server gave %r, not 10.0.2.1" % offered
            s = connect("10.0.2.1", "10.0.2.2")
            line = status(s)
            s.close()
            assert "receiver 9" in line and "network" not in line, line
            print("ok    2   no DHCP server on the cable: the lane's own gives the PC 10.0.2.1 after three tries, 10.0.2.2 answers")

        def switch_off():
            tap_up(TAP, "10.0.2.1")
            time.sleep(1)
            offered = ask_lane_for_address(3)
            assert offered == "10.0.2.1", "the lane's DHCP server gave %r, not 10.0.2.1" % offered
            s = connect("10.0.2.1", "10.0.2.2")
            line = status(s)
            s.close()
            assert "network" not in line, line
            asked = [row for row in log_lines(tmp) if "asking for an address" in row]
            assert not asked, asked
            print("ok    3   switch off: as before (the lane's DHCP server answers at once, the lane never asks)")

        run(binary, tmp, 1, on_a_network)
        run(binary, tmp, 1, cable_to_a_pc)
        run(binary, tmp, 0, switch_off)
        run(binary, tmp, None, switch_off)
    print("\nALL PASSED")
    return 0


if __name__ == "__main__":
    sys.exit(main())
