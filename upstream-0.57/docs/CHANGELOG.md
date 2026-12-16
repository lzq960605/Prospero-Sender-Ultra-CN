# Changelog

## 0.57 (2026-12-10)

### PC Sender (`sender/`)
- **MTU mismatch detection & alert (`Links.cs`, `MainForm.cs`):** Stores each PC adapter's `LocalMtu` and compares it against the PS5 lane's reported MTU on connect. Highlights mismatched links in amber, logs a `WARNING:`, and pops up a one-time alert offering to launch **Configure dongles** directly.
- **PC USB 2.0 / 3.0 / 3.2 bus-speed reporting (`Links.cs`, `MainForm.cs`):** Queries Windows via `cfgmgr32.dll` + `IOCTL_USB_GET_NODE_CONNECTION_INFORMATION_EX_V2` (`0x22045C`) to report actual negotiated USB speed in the log and Links table, and alerts if a 1G+ USB Ethernet dongle is capped at USB 2.0 (480 Mbps).
- **Per-link PS5 → PC graphing & neon ROYGBV colors (`Theme.cs`, `Graph.cs`, `MainForm.cs`):**
  - Replaced the single combined `"From PS5"` green download line with per-link live metering on each `Route` (graph + Links table).
  - Assigned fixed vibrant neon ROYGBV link colors: USB 1–4 = Red (`#FF2A54`), Orange (`#FF7A00`), Yellow (`#FFE600`), Green (`#00FF85`); Wi-Fi = Blue (`#00C8FF`); PS5 NIC = Violet (`#C84BFF`).
  - Unchecking a link now immediately excludes it from `DownloadHost()` and hides it from the graph.
- **Smoother PS5 → PC disk writer (`MainForm.cs`):**
  - Expanded `writeQueue` from `16` to `64` slots (512 MB) and added a sequential in-order reorder buffer (`NextSeqOffset` + `Pending` + `Written`) writing to a 4 MB `FileOptions.SequentialScan` stream to avoid NTFS `ValidDataLength` zero-fill stalls.
  - Lets fast USB 3.x Realtek lanes carry large downloads without slow 1G/Wi-Fi stragglers holding up sequential ordering.
- **Telemetry bar formatting & cadence (`FilePane.cs`, `MainForm.cs`):**
  - Fixed GDI+ trailing-space clipping on the `CPU | Internal | M.2` telemetry bar using `StringFormat.GenericTypographic | MeasureTrailingSpaces` and explicit pixel padding.
  - Reduced idle telemetry polling from `5s` to `15s` and paused it during active PS5 → PC `O_DIRECT` reads.

### PS5 Receiver (`receiver/`)
- **PKG App CPU temperature support (`receiver/svc_port.c`):** Added `sceKernelDlsym(0x2001 / 1, "sceKernelGetCpuTemperature")` fallback without `dlopen`, enabling CPU temp reporting inside `PPSA99999` as well as the standalone payload ELF.
- **Exit / kernel-panic hardening (`src/park_policy.h`, `receiver/svc_port.c`):**
  - Lowered idle USB lane-parking delay from `2000 ms` to `250 ms` so pressing the PS button releases USB DMA/IOMMU mappings before Close Game can race kernel teardown.
  - Guarded `svc_read_health()` with `if (receiver_lanes_parked_flag) return 0;` so no `/dev/nvme1` SMART ioctl executes while parked or exiting.

## 0.46 (2026-12-09)
- Added universal `CDC-NCM` / `CDC-ECM` USB Ethernet lane discovery (`10.0.7.2`–`10.0.9.2`, `10.0.12.2`) pinned at MTU 1500.
- Implemented real Internal / M.2 install-location flipping (`iloc1` contract).
- Removed embedded payloads (`launch-receiver.elf` ships beside the exe in `payloads\`).
