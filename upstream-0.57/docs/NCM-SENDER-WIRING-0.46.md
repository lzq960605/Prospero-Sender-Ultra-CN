# Sender Ultra 0.46 — NCM / ECM lane wiring (sender side)

Completes part 3 of the universal CDC-NCM / CDC-ECM integration. Receiver side (ncm_link.c in
receiver-app-0.56, wired into mux_receiver.c) was reviewed and needs no sender-driven changes.

## What the sender now does (all in src\Links.cs unless noted)

1. **Lane addresses.** `NcmLanes = {10.0.7.2, 10.0.8.2, 10.0.9.2}` and
   `NcmLinkLocals = {169.254.80.2, 169.254.81.2, 169.254.82.2}`. The PC side takes `.1` by DHCP;
   the link-locals are the pre-lease fallback. Lane number = third octet minus 6 (7->#1, 8->#2, 9->#3).

2. **Discovery (`Detect`).** After the RTL/AX pass, a third pass walks the three NCM lanes:
   `LocalFor(10.0.N.2)` first; if there is no lease yet it probes that lane's own link-local
   (`AnswersFrom` over the PC's 169.254 ports, then `SourceFor` as a last resort). A lane that answers
   is added via `NcmLane(...)` with `r.Lane = true`, so `Choose`/`ForDrive` treat it like any USB
   adapter lane and it carries file data without the Ethernet/Wi-Fi checkboxes.

3. **Status parsing (`NcmParts`).** The OP_STATUS line is scanned for segments of the form
   `CDC-NCM (0bda:8153 SS) at 10.0.7.2` / `CDC-ECM (…) at 10.0.9.2`, keyed by lane number. The existing
   `LaneParts` (which keys RTL#/AX# by splitting on the first colon) now skips `CDC-` segments, so the
   `0bda:8153` colon is never mistaken for a name/state split — RTL/AX/Bridge labels are unchanged.

4. **Links table label.** `NcmLane` sets `r.Name` to the chip string (`CDC-NCM (0bda:8153 SS)`, plus
   ` #2`/` #3` for extra units). The Link column shows that; Type is the PC line rate (or "USB Ethernet"
   when unknown); PS5 address is `10.0.N.2`.

5. **MTU 1500, no jumbo.** `NcmLane` pins `r.Mtu = 1500`. `SmallFrames` only fires above 1500, so NCM
   lanes never raise the "press Configure dongles" warning, and Configure dongles still touches only the
   Realtek 2.5/5 GbE ports. Nothing asks an NCM/ECM lane for 9014.

## Build

Double-click `build-ultra-0.57.bat` (Windows csc, no VS/SDK). It writes `prospero-sender-ultra-0.46.exe`,
`build-log-0.46.txt`, `selftest-0.46.txt`. Keep the exe next to `payloads\`.
