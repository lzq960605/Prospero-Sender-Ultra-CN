<p align="center"><img src="upstream-0.57/receiver/sce_sys/icon0.png" width="160" alt="Prospero Sender Ultra"></p>

<h1 align="center">Prospero Sender Ultra</h1>

<p align="center">High-speed PC&nbsp;⇄&nbsp;PS5 file transfer, stream installer and storage manager for PS5 homebrew.<br>
Bonds several USB Ethernet links at once and sustains <b>850+&nbsp;MB/s</b> from a Windows PC to the PS5's M.2 drive.</p>

<p align="center">
  <a href="https://gitea.com/Sloppysteaks/Prospero-Sender-Ultra/releases/latest"><img src="https://img.shields.io/gitea/v/release/Sloppysteaks/Prospero-Sender-Ultra?gitea_url=https%3A%2F%2Fgitea.com&label=release&color=00c853" alt="Latest release"></a>
  <img src="https://img.shields.io/badge/PC-Windows%2010%20%7C%2011-0078d6" alt="Windows 10 | 11">
  <img src="https://img.shields.io/badge/console-PS5-003791" alt="PS5">
  <a href="#license"><img src="https://img.shields.io/badge/license-LGPL--2.1%20%7C%20GPL-blue" alt="License"></a>
</p>

---

The project has two halves that talk to each other:

| | Runs on | What it is |
|---|---|---|
| **Prospero Sender Ultra** (`sender/`) | Windows PC | Split-screen file manager (PC beside PS5), multi-link transfer engine, PKG installer, link tuning and live graphs. Pure C# WinForms, no runtime to install. |
| **Prospero Receiver** (`receiver/`) | PS5 | Either a homebrew app (`PPSA99999`) with a 3D visualizer and up to 10&nbsp;GB of write buffering, or a lightweight payload ELF for quick jobs. |


## 本仓库的中文修改

本仓库为基于上游 0.57 的非官方修改版。

- 中文界面、安装与传输提示。
- 双端链路显示、大文件分块调度与测速预热。
- 双网卡候选链路按独立本地地址及有线速率判断，取消绑定特定主机地址。
- 可选流量监测面板，显示网卡流量。
- 提供接收端画面关闭排查补丁与配置。

最新版本见 [R3.2 发行版](https://github.com/lzq960605/Prospero-Sender-Ultra-CN/releases/tag/v0.57-cn-r3.2)。中文发送端源码位于 `R3.2/Source`，使用说明见 `R3.2/先读我.txt`。R3.2 已通过本地离线自测，实际双网卡吞吐需在主机上验证。发行包不含 PS5 接收端。

### R3.2 退出修复版

PS5 接收端关闭时等待 USB 通道释放，清理完成后从主循环返回，避免提前释放仍可能被使用的直接内存。固件 13.60 上已测试空闲退出，以及约 70 GB 文件传输完成后的受控退出。测试后主机保持在线，主界面未出现错误弹窗。传输中退出和长期稳定性仍待验证。

[下载 PC 和 PS5 发行包](https://github.com/lzq960605/Prospero-Sender-Ultra-CN/releases/tag/v0.57-cn-r3.2-exitfix) · [中文新手使用教程](中文新手使用教程.md)

### 双网卡实测

2026-12-15 的 R3 传输测试中，发送端显示合计约 **381 MB/s**，当时两条链路分别约 **278 MB/s** 和 **103 MB/s**。截图中任务已传输 90.94 GB / 140.19 GB，发送端显示平均 382 MB/s。

![R3 双链路传输曲线](docs/images/r3-transfer.png)

可选监测面板中，2.5G 网卡当时显示约 301.1 MB/s。面板采集整张网卡流量，可能包含其他程序流量，因此与发送端统计存在差异。

![R3 网卡监测曲线](docs/images/r3-monitor.png)

以上为当时设备与网络环境下的观测值，实际速度受存储、网络和缓存影响。R3.2 的离线自测已通过，尚未完成相同条件的主机实测。图片已裁切并遮盖地址及文件名。
## Features

- **Bond up to 6 links at once:** up to 4 USB Ethernet / USB bridge lanes (RTL8159 10&nbsp;GbE, RTL8157 5&nbsp;GbE, RTL8156B 2.5&nbsp;GbE, AX88179 1&nbsp;GbE, any CDC-NCM/ECM adapter, USB 3.0 bridge cables), plus the PS5's own Ethernet port and Wi-Fi. The USB lanes run on a custom userland USB + TCP stack inside the PS5.
- **Stream-install PKGs while they transfer:** game packages are written straight into the installer's staging file, so the install finishes moments after the transfer. Install location can be switched between internal SSD and M.2.
- **Both directions:** PC → PS5 bonded sends (optional LZ4) and PS5 → PC multi-link downloads with parallel `O_DIRECT` reads and an in-order writer on the PC.
- **Explorer-style PS5 browsing:** internal drive, M.2 and USB drives shown as drives; copy, paste, rename, delete, drag and drop.
- **Built-in link doctor:** flags MTU mismatches and USB 2.0-capped dongles on connect, and **Configure dongles** fixes jumbo frames, offloads and power saving in one click.
- **Live telemetry:** per-link speed graph in fixed neon colours, PS5 CPU temperature, M.2 temperature and free space on both drives.
- **Safe by design:** read-back verification of installs, USB lanes released 250&nbsp;ms after leaving the app so closing it can't race the kernel, and a firmware-update blocker check over FTP.
- **Zero-SDK Windows build:** compiles with the `csc.exe` that ships with Windows; no Visual Studio or .NET SDK needed.

## Requirements

- A PS5 with homebrew support: an ELF loader (port `9021`) and an FTP server for the app install.
- Windows 10 or 11 PC.
- For full speed: USB 3.x Ethernet adapters plugged directly into USB 3.x ports on both ends (a 2.5/5/10&nbsp;GbE dongle on a USB 2.0 port is capped near 40&nbsp;MB/s).

## Download

Prebuilt packages are on the **[Releases page](https://gitea.com/Sloppysteaks/Prospero-Sender-Ultra/releases/latest)**. Each release lists file sizes and SHA-256 checksums. You can also build everything yourself (see below).

## Quick start

1. Copy the receiver app folder `PPSA99999` to `/data/homebrew/PPSA99999` on the PS5 (or send the receiver payload ELF to port `9021`).
2. Plug your USB Ethernet adapters between the PC and the PS5's rear USB 3.x ports.
3. Start `prospero-sender-ultra-0.57.exe`, type the PS5's IP address and click **Connect**.
4. If the sender warns about an MTU mismatch, click **Configure dongles** (one Windows admin prompt).
5. Drag games or files from the PC pane to the PS5 pane, or pick a `.pkg` and choose install.

## Building from source

**Sender (Windows):** double-click `sender\build-ultra-0.57.bat`. It builds with the system `csc.exe` and runs the built-in self-test.

**Receiver (WSL / Linux):** needs the [ps5-payload-sdk](https://github.com/ps5-payload-dev/sdk), `clang-18`, `python3` and `zip`.

```bash
cd ~/ps5-build                      # workspace containing the PS5 SDK
bash receiver/build-receiver-app-0.56.sh       # PPSA99999 app
bash receiver/build-receiver-payload-0.56.sh   # standalone payload ELF
```

Full instructions and the test suite are in [docs/BUILDING.md](upstream-0.57/docs/BUILDING.md).

## Documentation

| Document | Contents |
|---|---|
| [ARCHITECTURE.md](upstream-0.57/docs/ARCHITECTURE.md) | System design, wire protocol, USB drivers, safety model |
| [BUILDING.md](upstream-0.57/docs/BUILDING.md) | Building the sender, receiver app and payload; tests |
| [CHANGELOG.md](upstream-0.57/docs/CHANGELOG.md) | What changed in each version |
| [INSTALL-LOCATION-FLIP-CONTRACT.md](upstream-0.57/docs/INSTALL-LOCATION-FLIP-CONTRACT.md) | Internal SSD / M.2 install-location switching |
| [NCM-SENDER-WIRING-0.46.md](upstream-0.57/docs/NCM-SENDER-WIRING-0.46.md) | Universal CDC-NCM / CDC-ECM lanes |
| [NOTES-0.56.md](upstream-0.57/docs/NOTES-0.56.md), [NOTES-USB16-TUNING.md](upstream-0.57/docs/NOTES-USB16-TUNING.md) | Receiver engineering notes |

## Repository layout

```text
sender/            Windows sender: C# WinForms source + one-click build script
receiver/
  receiver/        core C receiver: USB Ethernet drivers, TCP stack, service port, FTP
  src/             PS5 app: game-memory buffer, stream installer, visualizer, Datapede mini-game
  payload/         standalone payload ELF entry point
  helper/          install helper ELF
  launcher/        auto-launch payload
  sce_sys/         app metadata and artwork
  tests/           PC/WSL unit and integration tests
docs/              architecture, build guide, changelog, design notes
licenses/          full license texts
```

## Security Note

The receiver listens without authentication on TCP ports `9030` (data mux), `9031` (service/control), and `2122` (FTP) with full read/write access to PS5 storage. Only run it on a trusted home LAN or direct PC-to-PS5 USB/Ethernet link — never expose these ports to an untrusted or public network.

## Credits

- [ps5-payload-sdk](https://github.com/ps5-payload-dev/sdk): the PS5 toolchain everything is built with.
- **ps5-native-app-boilerplate** by BlackBearReloaded: app wrapper and Lapy elevation client.
- **Linux `r8152.c`**: Realtek RTL8157/RTL8159 chip setup (GPL-2.0-only).
- **FreeBSD `if_axge.c`** by Kevin Lo: AX88179 register values and frame layout (BSD-2-Clause).
- [minimp3](https://github.com/lieff/minimp3) by lieff: visualizer audio (CC0).

## Disclaimer

This is an independent homebrew project. It is not affiliated with or endorsed by Sony Interactive Entertainment. It requires a console with homebrew support and is provided as-is, without warranty. Only use it with content you own.

## License

- Sender (`sender/`) and the core receiver (`receiver/receiver/`): **LGPL-2.1-or-later**. See [LICENSE](upstream-0.57/LICENSE).
- Receiver app (`receiver/src/`, `receiver/helper/`, app boilerplate): **GPL-3.0-or-later**. See [licenses/GPL-3.0-or-later.txt](upstream-0.57/licenses/GPL-3.0-or-later.txt).
- Realtek chip code (`receiver/receiver/rtl8157/`): **GPL-2.0-only**. See [licenses/GPL-2.0-only.txt](upstream-0.57/licenses/GPL-2.0-only.txt).
- AX88179 code derived from FreeBSD: **BSD-2-Clause** notice in [licenses/FreeBSD-if_axge-BSD-2-Clause.txt](upstream-0.57/licenses/FreeBSD-if_axge-BSD-2-Clause.txt).

Each source file carries its own `SPDX-License-Identifier`.
