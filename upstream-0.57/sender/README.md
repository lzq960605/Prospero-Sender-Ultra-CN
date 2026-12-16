# Prospero Sender Ultra 0.46

Same app as 0.45, with Sender support for the universal CDC-NCM / CDC-ECM USB Ethernet lanes
(receiver 0.56+). Sending, installing and everything else work exactly as in 0.45.

## What's in the folder

- `prospero-sender-ultra-0.46.exe`: the app. Keep it next to the `payloads` folder.
- `payloads\launch-receiver.elf`: the payload that starts Prospero Receiver App on the PS5 when it isn't
  running (auto-launch). It is the only file the app needs beside it.
- `build-ultra-0.57.bat`, `src\`: double-click the .bat to rebuild with the C# compiler that ships in Windows;
  it runs the self-test and writes `build-log-0.46.txt` and `selftest-0.46.txt`.

## What changed since 0.45

- **Install to Internal / M.2 now actually flips the install location.** The right-click menu has
  existed since 0.33, but it only staged the pkg on the chosen drive — the game still installed to the
  PS5's system-default location, so picking M.2 didn't put the game on M.2. The sender now names the
  target (`internal`/`m2`) on the install op (`dopen` for streamed pkgs, `finst` for the standard
  install) so the receiver flips the PS5 install-location key before installing. It only does this when
  the receiver advertises support (the `iloc1` token in its status line), so older receivers behave
  exactly as before. The registry flip itself is the receiver's job — see
  `docs/INSTALL-LOCATION-FLIP-CONTRACT.md` (`src\Proto.cs`, `src\Engine.cs`, `src\Install.cs`,
  `src\MainForm.cs`).

- **NCM / ECM lanes discovered and shown.** The receiver's new CDC-NCM / CDC-ECM driver gets three
  lanes at `10.0.7.2`, `10.0.8.2`, `10.0.9.2` (the PC takes `.1` by DHCP), with link-local fallbacks
  `169.254.80.2`, `169.254.81.2`, `169.254.82.2` before a lease arrives. Sender Ultra now probes those
  addresses at Connect and, when one answers, lists it as a lane beside the Realtek and AX ones, so it
  carries file data the same way (`src\Links.cs`: `NcmLanes`, `NcmLinkLocals`, the discovery pass in
  `Detect`).
- **`CDC-NCM (…)` / `CDC-ECM (…)` labels in the Links table.** The OP_STATUS line is parsed for each
  lane's chip string — e.g. `CDC-NCM (0bda:8153 SS) at 10.0.7.2` — and the Link column shows
  `CDC-NCM (0bda:8153 SS)` (with ` #2`/` #3` when more than one is plugged in). The RTL/AX/Bridge
  labels are untouched: the status parser that keys lanes by `RTL#`/`AX#` now skips `CDC-` segments so
  the `0bda:8153` colon can't be mistaken for a name/state split (`src\Links.cs`: `NcmParts`, `NcmLane`,
  the `CDC-` guard in `LaneParts`).
- **Standard 1500-byte MTU, no jumbo required.** NCM/ECM lanes are pinned at MTU 1500, so they never
  trip the "small frames — press Configure dongles" jumbo check (that check only fires above 1500) and
  Configure dongles still touches only the Realtek 2.5/5 GbE ports. Nothing asks these lanes for 9014.

## Inherited from 0.45

- Nothing embedded; `launch-receiver.elf` ships as a file in `payloads\`.
- Quantum Slipstream code removed (the app still reads "slipstream: engaged" from an older receiver).
- Version information in File Properties > Details (`src\AssemblyInfo.cs`).
- No Microsoft.VisualBasic dependency (`src\ShellFiles.cs`).
- Not packed or obfuscated.
