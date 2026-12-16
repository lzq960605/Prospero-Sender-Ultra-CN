# Architecture & Technical Notes

This document describes the end-to-end architecture of **Prospero Sender Ultra** (Windows C# WinForms) and **Prospero Receiver** (PS5 C/C++ homebrew title + standalone ELF payload).

---

## 1. High-Level Topology

The system bonds up to **6 independent network links** simultaneously between the PC and PS5:

| Link Class | Default PS5 IP | PC IP | Driver / Stack on PS5 | Typical Speed |
|---|---|---|---|---|
| **USB Lane 1–4 (Realtek)** | `10.0.2.2`, `10.0.3.2`, `10.0.4.2`, `10.0.11.2` | `10.0.x.1` | Custom userland USB + TCP (`rtl_link.c`) | 300–550+ MB/s each |
| **USB Lane (AX88179)** | `10.0.1.2`, `10.0.5.2`, `10.0.6.2`, `10.0.10.2` | `10.0.x.1` | Custom userland USB + TCP (`ax_link.c`) | ~110 MB/s |
| **USB Lane (CDC-NCM/ECM)** | `10.0.7.2`, `10.0.8.2`, `10.0.9.2`, `10.0.12.2` | `10.0.x.1` | Universal USB CDC-NCM/ECM (`ncm_link.c`) | 100–300 MB/s |
| **PS5 Ethernet NIC** | `10.0.0.2` (direct) | `10.0.0.1` | PS5 FreeBSD/OrbisOS TCP stack | ~110 MB/s |
| **Home Network / Wi-Fi** | LAN DHCP IP (e.g. `192.168.1.x`) | LAN DHCP IP | PS5 FreeBSD/OrbisOS TCP stack | 40–110 MB/s |

- Link-local `169.254.x.x` fallbacks are supported before DHCP leases or static IPs are assigned.
- When **"Dongles on a network switch"** is enabled, Realtek lanes request a LAN IP via DHCP (`lane-network.conf`) and cap Jumbo Frames to the switch-safe maximum (`9014` bytes).

---

## 2. Wire Protocols

### Transfer Port (`TCP 9030`) — `Proto.cs` / `mux_receiver.c`
Handles high-throughput data frames and status queries on **all** links (PS5 stack + custom userland USB lanes):
- **`OP_STATUS`:** Returns receiver version (currently `91`), active USB lane summaries (chip name, link speed, USB 2/3 speed, MTU, average received frame size), `iloc1` capability token, and PID.
- **Chunked PC → PS5 writes (`OP_WRITE` / `OP_BUNDLE`):**
  - Large files are split into **8–12 MB pieces** (12 MB on 5 GbE `RTL8157`/`RTL8159`, 8 MB on 2.5 GbE `RTL8156B`).
  - Small files are packed into bundles to eliminate per-file round-trip latency.
  - Optional **LZ4** compression (`Lz4.cs`) when wire bandwidth is lower than CPU throughput.
  - **One huge file profile:** When sending a single large file (e.g., a 25 GB `.pkg`), slow 1 GbE / Wi-Fi links sit out so they don't stall the PS5's in-order write queue; fast USB 3.x lanes saturate the PS5 M.2 SSD cleanly.
- **Chunked PS5 → PC reads (`OP_READAT`, opcode `7`):**
  - Available on both PS5 sockets and Realtek USB lanes (`rl_reply_big` in `rtl_link.c`).
  - Uses `read_fast.c` (`O_DIRECT`, 1 MB aligned reads, max 8 concurrent reads) to read the PS5 M.2 at up to **3,200+ MB/s** without polluting the PS5 page cache.
  - PC sender (`MainForm.cs`) uses 2-deep pipelining per Realtek connection (`8 MB` pieces) feeding a **64-slot (512 MB) sequential reorder writer** so Windows NTFS writes sequentially from offset `0 → EOF` without `ValidDataLength` zero-fill stalls.

### Service Port (`TCP 9031`) — `Svc.cs` / `svc_port.c`
Handles control-plane operations (answered on PS5 sockets *and* Realtek USB lanes via `svc_serve_lane`):
- `SVC_LIST` (`2`): Directory listing (batched, LZ4-compressed).
- `SVC_DELETE` (`1`), `SVC_RENAME` (`7`), `SVC_COPY` (`8`), `SVC_COPYSTAT` (`9`): On-PS5 file management.
- `SVC_READ` (`3`), `SVC_READAT` (`10`), `SVC_WRITE` (`4`): Small config reads/writes and range reads.
- `SVC_DRIVE` (`5`): Drive operations — `statfs` (free/total space), `health` (CPU & M.2 SMART temp), `dverify` (stream verification), `finst`/`linst` (PKG install with `internal`/`m2` install-location flip).
- `SVC_QUIT` (`99`): Loopback-only hot-swap shutdown for the standalone payload ELF when the Receiver App launches.

---

## 3. PS5 Receiver App vs. Standalone Payload ELF

| Feature | Prospero Receiver App (`PPSA99999`) | Standalone Payload ELF (`receiver-payload-0.57.elf`) |
|---|---|---|
| **Launch method** | PS5 Home Screen (via ShadowMountPlus / `/data/homebrew`) or auto-launched via `launch-receiver.elf` | Sent to ELF loader on port `9021` |
| **Game-memory write buffer** | Up to **10 GB** direct memory (`app_memory.cpp`, 32 pieces ahead) | Standard heap only |
| **CPU mask** | 13 CPUs (`0x1fff`, PS5 game title limit) | All 16 CPUs (`0xffff`) |
| **Visuals / Audio** | Real-time 3D planet city visualizer (`viz.c`, `viz_ps5.cpp`) + 5-stem reactive audio | Headless |
| **Best for** | Maximum sustained **PC → PS5** writes & direct PKG installs | Quick headless use & maximum **PS5 → PC** read speed |

---

## 4. Hardware Diagnostics (PC Sender)

### MTU Mismatch Detection (`Links.cs`, `MainForm.cs`)
- `Links.Adapters()` records each Windows NIC's live `IPv4InterfaceProperties.Mtu` as `Route.LocalMtu`.
- At connect time, `MtuMismatch(Route r)` compares `r.LocalMtu` against the PS5 lane's reported `r.Mtu`.
- If `|LocalMtu - Mtu| > 64` (tolerating the 14-byte Ethernet header difference between `9000` and `9014`), the sender:
  1. Highlights the link in warning amber in the Links table and status bar.
  2. Logs a `WARNING:` line.
  3. Shows a one-time alert dialog offering to launch **Configure dongles** directly.

### PC USB Bus-Speed Detection (`Links.cs`)
- `Links.QueryUsbSpeed(netId)` resolves the adapter's `PnpInstanceID` from the Windows registry, locates its parent USB hub via `cfgmgr32.dll` (`CM_Locate_DevNodeW` / `CM_Get_Parent` / `CM_Get_Device_IDW`), and issues `IOCTL_USB_GET_NODE_CONNECTION_INFORMATION_EX_V2` (`0x22045C`).
- Decodes the negotiated USB protocol (`USB 3.2` SuperSpeedPlus, `USB 3.0` SuperSpeed, or `USB 2.0` High-Speed) and alerts the user if a 1G+ USB Ethernet dongle is capped at USB 2.0 (480 Mbps / ~40 MB/s — e.g., a one-sided USB-C-to-A adapter plugged in upside down).

---

## 5. PS5 Telemetry & Exit Safety

### Telemetry (`svc_port.c`, `FilePane.cs`)
- **CPU temperature:** Resolved via `dlsym(RTLD_DEFAULT, "sceKernelGetCpuTemperature")` with fallback to `sceKernelDlsym(0x2001, ...)` / `sceKernelDlsym(1, ...)` (no `dlopen` inside the PS5 title sandbox).
- **M.2 Expansion NVMe temperature & wear:** Queries `/dev/nvme1` via FreeBSD `NVME_PASSTHROUGH_CMD` (Admin Get Log Page `0x02`).
  - *Note:* The PS5's soldered internal SSD (`/dev/ssd0`, Sony CXD90062GG) is not a standard NVMe controller and does not expose a SMART temperature log.
- **Polling cadence:** Polled every **15 seconds** while idle, paused automatically during active PS5 → PC `O_DIRECT` reads, and skipped completely on the PS5 whenever `receiver_lanes_parked_flag` is set.

### USB Lane Parking & Kernel Panic Prevention (`park_policy.h`, `bug2_suspend_exit.cpp`)
- Holding active USB DMA/IOMMU mappings while the PS5 suspends or terminates a title can trigger `A53MM_STATE_PROC_SUSPEND / MapperFromIo`.
- `bug2_suspend_exit.cpp` monitors `sceSystemServiceGetStatus()` (`isSystemUiOverlaid` / `isInBackgroundExecution`).
- When the user presses the PS button while idle, `park_policy.h` parks all USB lanes within **`250 ms`** (`idle_ms = 250`), releasing USB adapters cleanly before the user can select **Close Game**, while still protecting active transfers from accidental interruption.
