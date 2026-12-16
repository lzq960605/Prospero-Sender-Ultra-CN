"""Receiver App 0.16: the install helper payload and the app's side of it, on the PC.
   cd ~/ps5-build/receiver-app-0.22 && python3 tests/test_install_helper.py
A pretend ELF loader takes what the app sends it and starts the Linux build of the helper, whose
Sony calls are stand-ins (HELPER_FAKE=<answer>)."""
import os, socket, subprocess, sys, tempfile, threading, time, pathlib
here = pathlib.Path(__file__).resolve().parent.parent
tmp = pathlib.Path(tempfile.mkdtemp())
helper, client = tmp / "install_helper", tmp / "client"
subprocess.run(["gcc", "-O1", "-Wall", "-DHELPER_TEST", "-o", str(helper), str(here / "helper/install_helper.c")], check=True)
subprocess.run(["gcc", "-std=c11", "-O1", "-pthread", "-w", "-o", str(client), str(here / "tests/install_helper_client.c")], check=True)
elf = tmp / "install-helper-3.elf"
elf.write_bytes(b"\x7fELF" + os.urandom(3000))      # what the app sends (the loader checks it arrived whole)
fails = 0
def check(cond, what):
    global fails
    print(("  ok   " if cond else "  FAIL ") + what)
    fails += 0 if cond else 1

class Loader(threading.Thread):
    def __init__(self, port, fake):
        super().__init__(daemon=True)
        self.port, self.fake, self.got, self.procs = port, fake, [], []
        self.sock = socket.socket(); self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.sock.bind(("127.0.0.1", port)); self.sock.listen(4)
    def run(self):
        while True:
            try: c, _ = self.sock.accept()
            except OSError: return
            data = b""
            while True:
                b = c.recv(65536)
                if not b: break
                data += b
            c.close()
            self.got.append(data)
            env = dict(os.environ, HELPER_PORT=str(HPORT), HELPER_LOG=str(tmp / "helper.log"), HELPER_TEST_ROOT=str(tmp))
            if self.fake is not None: env["HELPER_FAKE"] = self.fake
            self.procs.append(subprocess.Popen([str(helper)], env=env))

def run_client(loader_port=None, links=False):
    out = subprocess.run([str(client), str(tmp), str(HPORT), str(loader_port or LPORT), str(elf)] + ([str(tmp)] if links else []), capture_output=True, text=True, timeout=60).stdout
    return dict((l.split(" ", 1)[0], l.split(" ", 1)[1]) for l in out.strip().splitlines())

def quit_helper():
    try:
        s = socket.create_connection(("127.0.0.1", HPORT), 2); s.sendall(b"quit\n"); s.recv(10); s.close()
    except OSError: pass
    time.sleep(0.3)

print("the helper isn't running: the app sends it to the loader, then installs, pauses and resumes through it")
HPORT, LPORT = 19935, 19921
loader = Loader(LPORT, "0"); loader.start()
r = run_client()
check(len(loader.got) == 1 and loader.got[0] == elf.read_bytes(), "the loader got the helper's ELF, whole, once")
check(r.get("install") == "0 0", "the install request went through it: answered 0 (%r)" % r.get("install"))
check(r.get("pause") == "0" and r.get("resume") == "0", "pause and resume went through it")
check(r.get("hello", "").startswith("0 helper 3 installer 0x00000000 bgft 0x00000000 pause 1"), "hello says what it has: %r" % r.get("hello"))
print("0.19: links, made and read by the helper (a title's symlink() and readlink() jump to address 0)")
r = run_client(links=True)
check(r.get("symlink") == "0" and os.path.islink(tmp / "the-link") and os.readlink(tmp / "the-link") == "/mnt/ext1/prospero-win/install/game.pkg",
      "the helper made the link (%r)" % r.get("symlink"))
check(r.get("readlink") == "39 /mnt/ext1/prospero-win/install/game.pkg", "and read it back (%r)" % r.get("readlink"))
check(r.get("readlink_outside") == "-1" and r.get("symlink_outside") == "1", "nothing outside /data, /user and /mnt (EPERM): %r %r" % (r.get("readlink_outside"), r.get("symlink_outside")))
print("it is running already: nothing is sent again")
r = run_client()
check(len(loader.got) == 1, "the loader wasn't asked again")
check(r.get("install") == "0 0", "the install went through the running helper")
print("a second helper started finds the port taken and ends")
p = subprocess.Popen([str(helper)], env=dict(os.environ, HELPER_PORT=str(HPORT), HELPER_LOG=str(tmp / "helper.log"), HELPER_FAKE="0"))
check(p.wait(timeout=10) == 0, "it ended by itself")
quit_helper()
print("a helper that has no installer (Sony's library missing): the app is told ENOSYS")
loader.fake = None
r = run_client()
check(r.get("install", "").split()[0] == "78" or r.get("install", "").split()[0] == "38", "install answers ENOSYS (%r)" % r.get("install"))
check(r.get("pause") == "-1", "pause can't be had (%r)" % r.get("pause"))
quit_helper()
print("an older helper (2) on the port: it is asked to end, and helper 3 is started")
class Old(threading.Thread):
    def __init__(self):
        super().__init__(daemon=True); self.sock = socket.socket(); self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.sock.bind(("127.0.0.1", HPORT)); self.sock.listen(8); self.quit = False
    def run(self):
        while not self.quit:
            c, _ = self.sock.accept(); line = c.recv(200)
            if line.startswith(b"quit"):
                c.sendall(b"bye\n"); self.quit = True; self.sock.close()
            else:
                c.sendall(b"helper 2 installer 0x00000000 bgft 0x00000000 pause 1\n")
            c.close()
old = Old(); old.start()
before = len(loader.got)
r = run_client()
check(old.quit, "the old helper was asked to end")
check(len(loader.got) == before + 1, "helper 3 was sent to the loader")
check(r.get("hello", "").startswith("0 helper 3"), "and answers (%r)" % r.get("hello"))
quit_helper()
print("something else on the helper's port that never answers a line (0.16/0.17's mistake): no hang")
class Mute(threading.Thread):
    def __init__(self):
        super().__init__(daemon=True); self.sock = socket.socket(); self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.sock.bind(("127.0.0.1", HPORT)); self.sock.listen(8); self.held = []
    def run(self):
        while True:
            c, _ = self.sock.accept(); self.held.append(c)          # takes it, says nothing
mute = Mute(); mute.start()
t0 = time.time(); r = run_client(19923); took = time.time() - t0
check(r.get("install", "").split()[0] in ("78", "38"), "install answers ENOSYS (%r)" % r.get("install"))
check(took < 40, "it gave up in %.0f s (5 s a try, not 30)" % took)
mute.sock.close()
for c in mute.held: c.close()
HPORT += 1
print("no loader at all: ENOSYS, and the report says so")
r = run_client(19922)          # nothing listens there
check(r.get("install", "").split()[0] in ("78", "38"), "install answers ENOSYS (%r)" % r.get("install"))
report = (tmp / "playgo-report.txt").read_text()
check("the ELF loader on port" in report, "the report says the loader didn't answer")
print("\n" + ("all passed" if not fails else "%d FAILED" % fails))
quit_helper()
sys.exit(1 if fails else 0)
