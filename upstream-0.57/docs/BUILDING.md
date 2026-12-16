# Building from Source

## 1. Windows Sender (`sender/`)

No Visual Studio or .NET SDK is required — it compiles using the C# compiler (`csc.exe`) included with Windows (.NET Framework 4.x).

### One-Click Build
Double-click `sender\build-ultra-0.57.bat`, or run from Command Prompt:

```bat
cd sender
set NOPAUSE=1
build-ultra-0.57.bat
```

### Manual Build Command
```bat
%WINDIR%\Microsoft.NET\Framework64\v4.0.30319\csc.exe /nologo /target:winexe /platform:x64 /optimize+ /warn:3 /out:prospero-sender-ultra-0.57.exe /r:System.dll /r:System.Core.dll /r:System.Drawing.dll /r:System.Windows.Forms.dll src\*.cs
```

### Self-Test
The sender includes a built-in loopback transfer & bundling self-test:
```bat
prospero-sender-ultra-0.57.exe --selftest selftest.txt
```
Confirm the last line prints `ALL PASSED`.

---

## 2. PS5 Receiver App (`PPSA99999`) & Standalone Payload ELF (`receiver/`)

Building the PS5 binaries requires **Linux or WSL Ubuntu** with:
- [ps5-payload-sdk](https://github.com/ps5-payload-dev/sdk) (`bin/prospero-clang`)
- `clang-18` (for C++ files with `<atomic>` such as `src/bug2_suspend_exit.cpp`)
- `python3` and `zip`

### Build the PS5 Receiver App (`PPSA99999`)
From your PS5 build workspace root (containing `tools/build.sh` and the PS5 SDK):
```bash
bash receiver/build-receiver-app-0.56.sh
```
This builds:
1. `install-helper-9.elf` (nocache mount / BYFSID unmount / force delete helper)
2. `PPSA99999/eboot.bin` and `PPSA99999/libc.prx`
3. Runs `check-title-imports.py` to guarantee zero `libkernel_sys`-only symbols are linked directly
4. Packages `PPSA99999-receiver-app-0.57.zip`

Copy the resulting `PPSA99999` folder to `/data/homebrew/PPSA99999` on your PS5 (or pass `deploy` as an argument to upload via FTP on port `2121`).

### Build the Standalone Payload ELF (`receiver-payload-0.57.elf`)
```bash
bash receiver/build-receiver-payload-0.56.sh
```
Outputs `receiver-payload-0.57.elf`, which can be sent directly to your PS5's ELF loader on port `9021`.

---

## 3. Running the PC/WSL Receiver Tests

See `receiver/tests/` for standalone C and Python tests covering:
- `test_park_policy.c` — USB lane parking state machine
- `run-readat-test-87.sh` — `OP_READAT` over simulated packet loss
- `test_lane_network_89.py` — DHCP switch mode
- `test_lane_service_90.py` — Service port over Realtek USB lanes
- `viz_preview.c` — Offline PPM frame renderer for the 3D planet visualizer
