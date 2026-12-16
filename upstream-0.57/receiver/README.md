# Prospero Receiver App 0.22 (title PPSA99999)

Receiver 86, unchanged, built as a PS5 title so that its buffers come from the game memory pool.
The first launch is a test: it writes what the title was given to
`/data/prospero-win/receiver-app-report.txt` before it starts the receiver.

Build (WSL Ubuntu):

    cd ~/ps5-build && bash receiver-app-0.22/build-receiver-app-0.22.sh

Output: `<build-root>\prospero-receiver-app-0.22\PPSA99999\`. Copy that folder to
`/data/homebrew/PPSA99999` on the PS5; ShadowMountPlus lists it on the home screen.

Needs the ELF loader on port 9021 (the one the receiver payload is sent to). A payload receiver
that is running is ended by the app, which then takes port 9030 itself.

Sources: `src/main.cpp` (start-up checks), `src/app_memory.cpp` (large blocks from direct memory),
`src/receiver_unit.c` + `receiver/` (receiver 86), `src/elevation.cpp` (the boilerplate's Lapy client).
Licence: GPL-3.0-or-later (boilerplate, Lapy client); the RTL chip code is GPL-2.0-only.

## 0.3: receiver 87

- `receiver/rtl_link.c`: a sending side on the Realtek lanes (`rl_reply_big`, `rl_big_pump`), so a
  piece of a file can go back to the PC over them.
- `receiver/mux_receiver.c`: `OP_READAT` (7) on the transfer port.
- `src/drive_bench.c`: the M.2 write test (0.2).

Checked on the PC, without a PS5 (WSL, as root; the lane's TCP stack against Linux's, with frames lost):

    cd ~/ps5-build && sudo bash receiver-app-0.16/tests/run-readat-test-87.sh

## 0.8: the city on a tiny planet

`src/viz.c` is new: the same see-through towers with the files' names, on a planet 400 units in
radius, so the streets curve away and the towers beyond the horizon lean back.

- The camera starts in orbit, flies down into a street, follows the streets, and every 40 to 70
  seconds climbs back to orbit and comes down again. When a connection arrives the view cuts to
  orbit and flies down from there.
- Stars, fixed in the sky. Fireworks (a file over 100 MB is whole) go up beyond the horizon.
- Tower heights follow the speed in four kinds, a quarter of the towers each; "full" is 2000 MB/s
  (`RATE_FULL` in `src/viz.c`): 0 to 100 %, 100 to 0 %, 50 to 0 %, 50 to 100 %.
- The ground is a circuit board: glowing tracks along every street and from them to every tower's
  foot, with pulses running along them, faster as more data arrives.
- The writing on the walls is half the size it was, in four kinds: rows typed out a letter at a
  time (the newest letter white hot, the few before it still glowing), columns of letters with a
  head running down them, scrolling lists, and the tower's own name. Walls too far away to read
  show blocks in place of letters.
- Drawn on five threads (was four); it costs about three times what the flat city did.

Frames on the PC, without a PS5 (PPM files, and the time one frame takes on one thread):

    cd ~/ps5-build/receiver-app-0.14 && gcc -O2 -Isrc -o /tmp/viz_preview tests/viz_preview.c src/viz.c -lm && /tmp/viz_preview 1500 4500 /tmp/planet 5 9 16 30

The receiver itself is receiver 88, as in 0.7.

## 0.9: receiver 89, a Realtek adapter on a network switch

With `network = 1` in `/data/prospero-win/lane-network.conf` (Prospero Sender Ultra 0.30 writes it:
the box "Dongles on a network switch") each Realtek lane asks for an address by DHCP when its
adapter comes up (`rl_net` in `receiver/rtl_link.c`).

- A DHCP server answers: the adapter is on a switch or router. The lane takes the address beside
  its fixed 10.0.x.2, renews it, says it in the status line (", network 192.168.1.57"), and keeps
  its own DHCP server quiet. Ultra 0.30 reads the address there and adds the link.
- None answers in three tries (6 seconds): a cable to a PC. Everything is as before, and the lane
  asks again every 15 seconds.
- The box off (or no file): as receiver 88.

Not done for the AX88179 lanes. Checked on the PC, without a PS5 (WSL, as root; the lane's stack
against Linux's, with a small DHCP server as the router):

    cd ~/ps5-build && sudo python3 receiver-app-0.16/tests/test_lane_network_89.py

## 0.10: the towers move all the time

In 0.8 and 0.9 a tower's height was set by the speed, so at a steady speed, or with nothing
arriving, the city stood still. Now every tower goes between its two heights and back all the
time (the same four kinds), in about 13 seconds with nothing arriving and about 4 at 1500 MB/s
(`kind_part` and `v_swing` in `src/viz.c`). The receiver is receiver 89, as in 0.9.

## 0.11: receiver 90, an adapter alone; the adapters' addresses on the screen

- A Realtek lane takes connections to the service port (9031) as well as the transfer port
  (`svc_serve_lane` in `receiver/svc_port.c`, called from the lane's own thread for the connection).
  With Prospero Sender Ultra 0.31 a PS5 can be worked over an adapter alone, the PS5's Wi-Fi and
  Ethernet off: type the adapter's address in Ultra.
- The bottom of the picture has a line for each adapter that is plugged in: its chip, its link
  speed and the address it answers at ("RTL8156B  1000 MBIT  192.168.1.173  (CABLE 10.0.2.2)").

Checked on the PC, without a PS5 (WSL, as root):

    cd ~/ps5-build && sudo python3 receiver-app-0.16/tests/test_lane_service_90.py

## 0.12: the send's end

- Every tower has an inner light that grows as the send goes on. The size of the send comes from
  Prospero Sender Ultra 0.32 (`send_bytes` in the profile it writes at each send's start); with an
  older sender there is no light and no finish.
- About 14 seconds before the end the camera climbs to orbit and waits. When the last byte is
  written the planet shakes and the light leaves the towers as a starburst (`viz_finale`,
  `starburst` in `src/viz.c`; the send is followed in `src/viz_ps5.cpp`).
- Every tower is 22 to 32 units a side and nearly square; the wide ones near the poles and the two
  wide spires are gone.

## 0.13: a pkg install without Sony's slow copy (an experiment)

`src/playgo_fill.c`. Sony's installer registers a title, copies the pkg into a full-size staging
file at ~77 MB/s, then moves it into /user/app. The copy is the only slow part, and the pkg's source
(/data = /user/data) is on the same filesystem as the staging file, so it can be a hardlink instead.

Asked through /data/prospero-win/receiver.conf (the probe's `ps5_receiver_set`):
`playgo_op` = 1 report, 2 fill (the source hardlinked in place of the staging file, every piece
marked in the piece maps), 3 done (the task's byte counters set to the totals), 4 fill and done;
then `playgo_go` = any new number. Results: /data/prospero-win/playgo-report.txt. It only touches
download tasks whose source is a pkg in /data/prospero-win/install/.

Checked on the PC against the files of the 2026-11-24 install: the filled piece map is byte for byte
the one Sony's installer wrote when its own copy finished.

    cd ~/ps5-build/receiver-app-0.14 && gcc -O2 -DPLAYGO_TEST -o /tmp/pgtest src/playgo_fill.c && /tmp/pgtest <folder standing in for /> 1

## 0.14: a rename, not a hardlink

0.13's fill crashed the app (CE-108255-1, a jump to address 0 inside the system library): a game
title's hardlink call is a stub on this firmware. 0.14 moves the source onto the staging file's name
with rename(), which works in a title, copies nothing, and leaves no second copy to delete. The
piece maps are filled only when the move worked, their original contents are kept as
<map>.pgsave, and `playgo.sh undo` moves the pkg back to its source name and puts the maps back.


## 0.15: receiver 91, the fast install

- `src/app_memory.cpp`: `MUX_SLIPSTREAM` is `games` (was `0`). The Quantum Slipstream pkg is still never
  installed, but Sony's installer is loaded the first time a sender asks for a game install
  (`receiver/slipstream.c`, `slip_load`). Should that take the app down, `trying.txt` keeps the next
  start of the same boot from trying again, and the status line says so. The status still starts
  "slipstream: off", which is how a sender knows the app from a payload receiver.
- `receiver/svc_port.c`: drive ops `finst` (ask Sony's installer, then start the fast install) and
  `fstat` (its state). Only for pkgs in `/data/prospero-win/install/`.
- `src/playgo_fill.c`: the fast install. It finds Sony's download task for the pkg, pauses it with the
  download service's own call (`libSceBgft`; if that can't be had, the status asks for the pause in
  Downloads), moves the pkg onto the staging file (a rename on one drive; a copy across drives), marks
  every piece in, resumes, and waits for Sony's `app.json`. State and message:
  `/data/prospero-win/fast-install.txt`; every step: `/data/prospero-win/playgo-report.txt`.
  Should loading `libSceBgft` take the app down, `bgft-trying.txt` keeps it from being tried again that boot.
- The 0.14 test switch (`playgo_op` / `playgo_go` in `receiver.conf`, `tests/playgo.sh`) still works.

Checked on the PC against a pretend download service (rename, decimal task ids, by hand, across
drives, the M.2's link, a map of an unknown layout, a pkg Sony finishes first):

    cd ~/ps5-build/receiver-app-0.22 && gcc -std=c11 -O1 -pthread -o /tmp/test_fast_install tests/test_fast_install.c && /tmp/test_fast_install


## 0.16: the install helper

0.15 on the PS5 (2026-11-25): a game title can't load Sony's installer ("Ipmi missing, AppInstUtil
missing"). A payload can, so the calls a title may not make moved into one:

- `helper/install_helper.c`: install helper 1, a payload. It loads Sony's installer and the download
  service's library and answers, one line a request, on 127.0.0.1:9035 only: `hello`, `install`,
  `pause`, `resume`, `quit`. One copy at a time; it ends after an hour with no request. Log:
  `/data/prospero-win/install-helper.log`.
- The build compiles it with the PS5 payload SDK into `assets/install-helper-1.elf`, which goes into the
  app as `/app0/assets/install-helper-1.elf`.
- `src/playgo_fill.c`: the first time a sender asks for an install, the app sends the helper to the ELF
  loader (127.0.0.1:9021) and asks it from then on. The fast install pauses and resumes through it too.
- `receiver/slipstream.c`: in the app, the install request goes to the helper (`playgo_helper_install`).

Checked on the PC (a pretend ELF loader starts the Linux build of the helper, with stand-ins for
Sony's calls):

    cd ~/ps5-build/receiver-app-0.22 && python3 tests/test_install_helper.py


## 0.17: where the helper is

0.16 on the PS5: the app couldn't read `/app0/assets/install-helper-1.elf` (No such file or directory),
though the file is in `/data/homebrew/PPSA99999/assets/`: a ShadowMountPlus title sees its top-level
files (it reads `/app0/lapy.elf`) but not that folder. The helper now goes beside `lapy.elf` as
`/app0/install-helper-1.elf`, and the app also tries its folder on `/data`.


## 0.18: the helper's own port

0.17 on the PS5: the app found its helper on /data and sent it, but the helper ended at once ("port 9035
taken"): 9035 is the receiver's own pkg stream server (`STREAM_PORT`), which takes a connection and waits
for a web request, so the app's "hello" waited 30 s a try. Install helper 2 (`install-helper-2.elf`)
listens on 127.0.0.1:9038; the app waits 5 s for its answers (60 for an install) and takes only an answer
that starts "helper". The helper's log says which step failed, and why, when it can't listen.
After elevation the app's `/app0` paths aren't there; the helper is read from `/data/homebrew/PPSA99999/`.


## 0.19: links by the helper

0.18 on the PS5: the internal-drive install ran start to end on its own (8.2 GB sent in 38 s at 219 MB/s,
installed 4 s later), but the M.2 install crashed the app (SIGSEGV, rip 0) before Sony was asked: an
M.2 pkg goes in through a link in /data, and a title's symlink() is a stub that jumps to address 0, as
its link() is (0.13). Install helper 3 makes and reads links (`symlink`, `readlink`, only under /data,
/user and /mnt), and every link the app's receiver makes or reads goes through it: the M.2 install's
(`llink`), a sent folder's links (OP_SYMLINK) and a PS5 copy's (`file_ops.c`). A helper 2 still running
is asked to end, and helper 3 started.


## 0.20: a stand-in for the M.2's pkg

0.19 on the PS5: no crash, but the helper's symlink() in /data answered 0 and nothing was there (twice,
checked from the probe as well): `/data` is a nullfs mount, and the link doesn't hold. So the M.2 install
no longer links. `llink` makes a stand-in in `/data/prospero-win/install/`: a sparse file of the pkg's size
with its first and last 64 MB (the header and tables the installer reads when asked), and beside it
`<name>.m2` with the M.2 file's path. Sony's installer is asked with the stand-in; the download is paused
a second or two later, and the M.2's file replaces the staging file whole: renamed when Sony stages on the
M.2, copied when it stages on the internal drive. The stand-in, its note and the M.2's file go once the
game is installed.


## 0.21: a copy when the rename can't

0.20 on the PS5: the stand-in worked (Sony took it, the download paused), but Sony staged the M.2 pkg's
install on the internal drive (`/user/playgo/app/...`), and the rename from the M.2 answered EXDEV: the
app's `st_dev` had taken both for one drive (the sandbox's mounts). 0.20 then fell back to filling the
stand-in and letting Sony copy at its own speed. 0.21 tries the rename and, on EXDEV, copies the M.2's
file onto the staging file (the internal drive's speed, about 48 s for 8.2 GB), marks every piece in and
resumes, so Sony finishes at once.


## 0.22: the M.2's own download tasks

0.21 on the PS5, with PS4 games set to install on the M.2: Sony staged on the M.2
(`/mnt/ext1/user/playgo/app/<content id>/00/app.pkg`) and kept the download task there too
(`/mnt/ext1/user/bgft/task/20000001`). 0.21 looked for tasks on the internal drive only, so it never paused
it; Sony copied from the stand-in, stopped at 64 MB (where its bytes end: it checks what it copies) and
said it can't install. 0.22 looks in both task folders (the M.2's staging folder first for an M.2 task),
and the stand-in holds the pkg's first 256 MB (was 64) and its last 64 MB, so Sony is paused well before
it reaches the empty middle.
