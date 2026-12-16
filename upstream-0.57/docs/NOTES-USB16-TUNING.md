# USB transfer-count cap (usb16) — receiver/rtl_link.c

One change, in the shared receiver source, so both the app pkg and the
standalone payload pick it up when rebuilt.

## What changed
`receiver/rtl_link.c`:
- `RL_RX_MAX`: 64 -> 16
- default `rx_inflight`: 24 -> 16 (the 3rd field of the `rl_cfg` initializer)

Backup of the pre-change file: `receiver/rtl_link.c.bak-pre-usb16`.

## Why (from usb_usbfs_limits_v2.md, the 11.40 kernel RE report)
- The PS5 xHCI driver caps outstanding transfers per bulk endpoint at
  **16** (`XHCI_MAX_TRANSFERS`, ktext 0xa5d01c). Queuing a 17th hits the
  `"out of XHCI transfer descriptors"` panic path (ktext 0x90ad65).
- The RTL lane opens one USB_FS transfer per RX slot on the single bulk-IN
  endpoint (`rl_link.c`: `init.ep_index_max = rx_n + tx_n`, then a
  USB_FS_OPEN + USB_FS_START per slot). With `rx_inflight = 24`, that is 24
  outstanding transfers on one endpoint — 8 past the hardware limit.
- Capping at 16 also cuts the contiguous-DMA pressure behind the RTL8159
  USB_FS_OPEN ENOMEM: each RX buffer is a `contigmalloc` of up to 128 KB
  (32 contiguous pages); 16 x 128 KB = 2 MB instead of 24 x 128 KB = 3 MB.

## What was already correct (left alone)
- Bridge `BR_RX_N = 16` (usb_link.c) — already at the cap.
- `tx_inflight = 4` (bulk-OUT endpoint) — under 16.
- RX buffer sizes: `rx_kb = 32` (8157 base), `rx_kb_8156 = 48`,
  `rx_kb_8159 = 128`. The report says 256 KB is the OPEN cap but 128 KB
  (32 pages) allocates far more reliably, so the 8159's 128 KB is the sweet
  spot and the others sit below it. Not raised: no data that 32/48 KB limits
  the 8157/8156, and bigger buffers reintroduce the ENOMEM risk.

## Expected effect
- Stops the RTL lane exceeding the documented 16-transfer hardware limit;
  removes the latent TRB-exhaustion panic and lowers the ENOMEM risk.
- Throughput: 16 transfers x (32-128 KB) is 0.5-2 MB in flight, which at
  5 Gbit (~590 MB/s) is ~0.9-3.4 ms of pipeline with IMOD=0 (immediate
  interrupts), so line rate should hold. Not measured on hardware.

## Untested
Built only; not run on a PS5. If a lane needs more than 16 to saturate (it
should not), that would mean the 16-transfer reading is wrong, not that the
cap should be raised past the hardware limit.

---

# Jumbo frames: prefer/accept up to 9014 (2026-12-09)

`receiver/rtl_link.c`, `rl_cfg` default `mtu_chip`: `{0, 16000, 16000}` -> `{0, 9000, 9000}`.

- Index 1 (RTL8157, 5 GbE) and index 2 (RTL8159, 10 GbE) now default to a 9000
  MTU = 9014-byte frames on the wire; index 0 (RTL8156, 2.5 GbE) already used
  the 9000 base.
- Why: 9014 is the largest jumbo that PC NICs and network switches reliably
  carry. The 16000 default (receiver 0.51) needed the PC port's Jumbo Packet at
  16K, which switches drop and many NICs cap below, so those lanes fell back to
  standard frames and lost throughput.
- The receiver now advertises MSS 8960 and accepts up to 9014. The sender's
  Configure dongles, which sets the PC port's Jumbo Packet from the lane's MTU,
  will now set 9014 to match.
- Reversible per lane in receiver.conf: `mtu_8157 = 16000` / `mtu_8159 = 16000`
  for a direct link where both ends and the path pass 16K frames.
