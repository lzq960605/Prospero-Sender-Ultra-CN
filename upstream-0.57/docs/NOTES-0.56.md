# Receiver app 0.56: what changed from 0.55

Built from the full 0.55 tree (`receiver-app-0.55-full.zip`). Three source files carry the changes:
`src/playgo_fill.c`, `receiver/mux_receiver.c`, and the version in `src/main.cpp`, `src/viz_ps5.cpp`
and `sce_sys/param.json` (its title said 0.52 since 0.52; it says 0.56 now).

**Not run on a PS5 yet.** Everything below was built and tested on a PC. The first installs should run
with Sender Ultra's verify level at "After the transfer: every piece": it doesn't touch the write-phase
timings, and it compares what is on the drive with the CRC32C table this version now fills from
another thread.

## Why

GTA VI, 210 GB, receiver 0.55, 2026-11-30: 939 MB/s, the stream buffer full the whole time (3836 of
4096 MB), lanes waiting for room 19211 times (20307 s over a 229 s install: about 88 lane threads
waiting at any moment), 1828 writes of 117.7 MB. The two writer threads were what everything waited
for, and each copied its run into a gather buffer and summed it (CRC32C) before one pwrite, although
0.55 had switched app.pkg to cached writes, which the kernel copies again anyway.

## 1. The stream buffer's writer (`src/playgo_fill.c`)

- **CRC32C on the lane threads.** `playgo_stream_write_path` sums a chunk's whole 64 KB pieces right
  after copying it into the buffer, from that copy (`dsb_chunk_t.crc`, `crc_n`). The values travel with
  the chunk. `pf_stream_write_in` takes them (`crcs`, `crc_n`) and puts them into `crc_buf` at the
  write, where it summed before. It still sums on its own thread what has no value: the pkg's short
  last piece, a chunk that doesn't begin on a piece, a chunk whose CRC room couldn't be had, and every
  chunk when there is no buffer (`dstream_buffer_mb = 0`). A gathered run's values are joined in the
  writer (`gcrc`) for as long as its chunks are whole pieces.
- **Cached writes: one writer, nothing gathered.** When app.pkg is opened without O_DIRECT, the
  defaults are `DSB_CACHED_WRITERS` (1) and `DSB_CACHED_GATHER_MB` (0): each chunk is written as it
  is, lowest offset first. With O_DIRECT the defaults are as 0.47 to 0.55 (2 writers, 128 MB).
  `dstream_writers` and `dstream_gather_mb` in receiver.conf still set either, both ways.
- **Writers past `dstream_writers` take nothing.** A writer thread knows its number; one at or past
  `dsb.want` waits. (Writers are never stopped, so after an O_DIRECT install two exist.) A new chunk
  wakes all of them, since a signal could land on one that may not take it.
- **`dstream_direct`.** receiver.conf: `dstream_direct = 0` cached, `dstream_direct = 1` O_DIRECT.
  0.55's `direct = 0` is still taken when there is no `dstream_direct` line, but `direct` is also a
  live key of the receiver proper (`mux_receiver.c`, `live_keys`: O_DIRECT for an ordinary send's big
  files), so that one line switched both. `dstream_direct` is the stream's alone, and wins. The
  setting is read afresh at every install; 0.55 kept `direct = 0` until the app was started again.
- **Four timers, on the finish.** Two new lines in `/data/prospero-win/playgo-report.txt`:

      stream buffer: the writer's time, app.pkg open 229.2 s, 1 writer (their seconds added up), app.pkg written through the system's cache: in pwrite 151.0 s (1392 MB/s while in it), gathering 0.0 s, CRC32C on the writer 0.0 s, waiting for a chunk 78.1 s
      stream buffer: on the lane threads (their seconds added up): copying the chunks in 61.2 s, their CRC32C 44.0 s (26340 of 26340 chunks summed there)

  (Numbers made up.) With one writer, pwrite + gathering + CRC + waiting is about the time app.pkg
  was open. Read it like this:
  - "MB/s while in it" is what the drive and the kernel take from one thread: the writer's ceiling.
  - "waiting for a chunk" large, and lanes not waiting for room: the links are the limit.
  - "waiting for a chunk" near 0, lanes waiting for room: the write is the limit, at that MB/s.
  The armed line now says the mode too ("1 writer, each chunk written as it is, app.pkg through the
  system's cache, CRC32C taken on the lane threads").

## 2. Frames are used again (`receiver/mux_receiver.c`)

Every frame (one per piece, 8 to 12 MB) was a `malloc` and a `free`, which in the app is direct memory
mapped and unmapped each time (`src/app_memory.cpp`): about 100 of each a second at 1000 MB/s.
`pump_pool_get` / `pump_pool_put` keep freed frames of 1 MB and more and hand them to the next frame
that fits (a block no more than a quarter larger than needed).

- At most `pump_pool_mb` in the pool (receiver.conf, live, 0 to 2048; 256 in the app, 0 in the payload
  receiver; 0: no pool, as 0.55). That is beside `pump_held_mb`, not part of it.
- Emptied when no frame has been asked for in 5 s (`pump_pool_trim`, called by the 2-second settings
  thread), with a line in ax-link.log: "frame pool: of N large frames M took a block used before".
- `KEEP_BUFFER` is as it was (8 MB + 64 KB). Sender Ultra 0.41 sends a fast install in 8 MB pieces on
  every link, so a writer's piece buffer is kept between pieces; an older sender's 12 MB pieces still
  have theirs given back after each, as before.

## Tests (PC)

New, from this folder:

    gcc -std=gnu11 -O1 -msse4.2 -Wall -Wextra -pthread -o /tmp/test_stream_writer_056 tests/test_stream_writer_056.c && /tmp/test_stream_writer_056
    cd receiver && gcc -O1 -DMUX_STDIN_TEST -o /tmp/rx_stdin mux_receiver.c rtl8157/rtl8157_hw.c -lpthread && python3 ../tests/test_pump_pool_56.py /tmp/rx_stdin

- `test_stream_writer_056.c`, 151 checks: ten runs of a 200 MB pkg from 8 lane threads (O_DIRECT
  defaults; `dstream_direct = 0`; 0.55's `direct = 0`; `dstream_direct = 1` over `direct = 0`; the
  line taken out; cached with 2 writers and 64 MB asked for; a 48 MB buffer so the lanes wait; a chunk
  that isn't whole pieces and a gap, gathered and not; no buffer at all). Each checks app.pkg byte for
  byte below the tail and untouched from it on, and every CRC32C against a bit-by-bit CRC32C that
  shares nothing with `pg_crc32c_hw`, the tail's pieces and the short last piece included.
- `test_pump_pool_56.py`, 28 checks: reuse (65 of 68 frames), the cap, two sizes, the pool off, small
  frames.

Results: both pass, also under ASan/UBSan; the pool test also under TSan. The 0.55 tests are as on
0.55: `test_stream_verify`, `test_stream_install`, `test_stream_buffer`, `test_park_policy`,
`test_svc_dverify`, `test_svc_darm`, `test_drive_space`, `test_svc_finst_91`, `test_pump_held_49`
pass; `test_fast_install` has its one old failure ("the stand-in is the whole pkg now"). Under TSan
`test_stream_buffer` and `test_stream_install` show what 0.55 shows (the `pf_direct_write_probed`
flag in `pf_pwrite_all`, and `test_stream_buffer`'s time limit), nothing new.

## Build

    cd ~/ps5-build && USE_CCACHE=0 bash receiver-app-0.56/build-receiver-app-0.56.sh

Built 2026-11-30 with the tree's own SDKs (clang 18). The same machine built 0.55 from
`receiver-app-0.55-full.zip` first: its eboot.bin came out with the sha256 in 0.55's own build log
(9561d141...f0ab), so the toolchain is the one 0.55 was made with. 0.56's eboot.bin: 820466 bytes,
sha256 07649ec70a8f67b841000de79a19d7550eba58bf3ac0118c746a56a70e71576b. Title import check: 199
imports, none libkernel_sys-only.

## Not done

- A piece still goes ring -> frame -> the writer's piece buffer -> stream chunk before the kernel's own
  copy. Reading a stream piece from the ring straight into a stream chunk would take two copies out.
- The writers take the lowest chunk held, which isn't always the next in the file: a lower one can
  still be with a lane that waits for room, and lanes are woken in no order.
- `pg_crc32c_hw` sums one stream at a time (3 cycles a step). Three interleaved would be about three
  times as fast; with 176 lane threads to spread it over, it wasn't needed for this.
