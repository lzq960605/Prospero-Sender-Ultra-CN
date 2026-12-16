#!/usr/bin/env python3
"""Receiver app 0.44: parking a Realtek lane (the app minimised), on this PC.

Builds the receiver with -DRTL_TAP_TEST (the adapter is a Linux tap). The lanes are parked while
the file named by RL_PARK_FILE exists (on the PS5 the app's watch thread sets the same flag).
  1  the lane serves; parked, it lets go of the adapter within a second and looks for none;
     unparked, it opens the adapter again and serves, every byte of a 24 MB file right
  2  parked in the middle of reads: they carry on after the park or end, never with a wrong byte;
     the receiver lives and serves again after
  3  parked and unparked ten times in a row, then serves
Needs root and /dev/net/tun:
  cd ~/ps5-build && sudo python3 receiver-app-0.44/tests/test_lane_park_44.py
It checks the lane's own open/close path, not the USB adapter: only a PS5 run does that."""
import os
import shutil
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import test_lane_network_89 as net          # noqa: E402


def log_text(tmp):
    log = Path(tmp) / "rtl-link.log"
    return log.read_text(errors="replace") if log.exists() else ""


def serving(tmp):
    """The tap is new after every open: give it its address again, then ask the lane for its status."""
    def once():
        try:
            net.tap_up(net.TAP, "10.0.2.1")
            s = net.connect("10.0.2.1", "10.0.2.2", 2)
            line = net.status(s)
            return s if "receiver 9" in line else None
        except OSError:
            return None
    return net.wait_for(once, 20, 0.3)


def main():
    if os.geteuid() != 0 or not os.path.exists("/dev/net/tun") or not shutil.which("gcc"):
        print("SKIPPED: needs root (sudo), /dev/net/tun and gcc")
        return 1
    with tempfile.TemporaryDirectory() as tmp:
        binary = Path(tmp) / "mux_rtl_tap"
        subprocess.run(["gcc", "-O2", "-DRTL_TAP_TEST", "-o", str(binary), str(net.SOURCE / "mux_receiver.c"),
                        str(net.SOURCE / "rtl8157/rtl8157_hw.c"), "-lpthread"], check=True, capture_output=True)
        data = os.urandom((24 << 20) + 321)
        path = str(Path(tmp) / "readback.bin")
        Path(path).write_bytes(data)
        park = Path(tmp) / "park-now"
        os.environ["RL_PARK_FILE"] = str(park)

        def body():
            s = serving(tmp)
            assert s, "the lane does not serve at the start"
            assert net.read_back(s, path, len(data)) == data
            s.close()

            # 1: park while idle
            park.touch()
            t0 = time.time()
            said = net.wait_for(lambda: "parking:" in log_text(tmp) and "parked: the app is in the background" in log_text(tmp), 3, 0.05)
            assert said, "the lane did not park:\n" + log_text(tmp)[-800:]
            took = time.time() - t0
            opens_before = log_text(tmp).count("link up")
            time.sleep(3)
            assert log_text(tmp).count("link up") == opens_before, "a parked lane opened its adapter"
            try:
                net.connect("10.0.2.1", "10.0.2.2", 2).close()
                raise AssertionError("a parked lane still answers")
            except OSError:
                pass
            park.unlink()
            assert net.wait_for(lambda: "no longer parked" in log_text(tmp), 3, 0.05), "the lane did not unpark"
            s = serving(tmp)
            assert s, "the lane does not serve after the unpark:\n" + log_text(tmp)[-800:]
            assert net.read_back(s, path, len(data)) == data, "bytes differ after the unpark"
            s.close()
            print("ok    1   parked in %.2f s, nothing opened while parked, unparked and served 24 MB, every byte right" % took)

            # 2: park in the middle of reads
            s = serving(tmp)
            assert s
            result = {}

            def reader():
                result["wrong"] = 0
                try:
                    for _ in range(60):
                        if net.read_back(s, path, len(data)) != data:
                            result["wrong"] += 1
                    result["end"] = "carried on through the park and finished"
                except Exception as e:      # or the connection died with the lane: both are fine
                    result["end"] = "ended with " + type(e).__name__
            th = threading.Thread(target=reader, daemon=True)
            th.start()
            time.sleep(0.5)
            before = log_text(tmp).count("parking:")
            park.touch()
            assert net.wait_for(lambda: log_text(tmp).count("parking:") > before, 3, 0.05), "no park during a read"
            time.sleep(1.5)
            park.unlink()
            th.join(15)
            assert result.get("end"), "the reads neither finished nor ended: %r" % result
            assert not result["wrong"], "bytes read across a park were wrong %d times" % result["wrong"]
            s2 = serving(tmp)
            assert s2, "the receiver does not serve after a park in the middle of a read:\n" + log_text(tmp)[-800:]
            assert net.read_back(s2, path, len(data)) == data
            s2.close()
            print("ok    2   parked in the middle of reads (they %s, no wrong byte); the lane served after, every byte right" % result["end"])

            # 3: ten times in a row
            for i in range(10):
                park.touch()
                time.sleep(0.15 + 0.1 * (i % 3))
                park.unlink()
                time.sleep(0.1 + 0.2 * (i % 2))
            s3 = serving(tmp)
            assert s3, "the lane does not serve after ten parks:\n" + log_text(tmp)[-800:]
            assert net.read_back(s3, path, len(data)) == data
            s3.close()
            print("ok    3   parked and unparked ten times in a row, then served, every byte right")

        net.run(binary, tmp, 0, body)
    print("\nALL PASSED")
    return 0


if __name__ == "__main__":
    sys.exit(main())
