# Archstone

**Demon's Souls (PS5) on PC — unofficial native Windows port (v0.1.15 beta).**

[![Latest Release](https://img.shields.io/github/v/release/FateController/Archstone?label=release)](https://github.com/FateController/Archstone/releases/tag/v0.1.15-beta) [![License: GPL-2.0](https://img.shields.io/badge/license-GPL--2.0-blue.svg)](LICENSE)

Unofficial Windows port based on [AnyPS5](https://github.com/boykopovar/AnyPS5) (AnyKyty branch) and [KytyPS5](https://github.com/chenxiao07/KytyPS5), built on the original [Kyty](LICENSES/Kyty-MIT.txt) project by InoriRus. See [CREDITS.md](CREDITS.md) and [LICENSES/](LICENSES/INDEX.md) for full attribution and third-party license texts.

Archstone converts *your own decrypted copy* of the game into a native Windows executable on your PC and replaces the console's graphics driver with a high-performance Vulkan renderer.

> **No game files are included in this repository or in any release.** No executable, shader, texture, audio, or encryption key from the game is distributed. You must provide your own legally obtained, decrypted copy of Demon's Souls, version `01.007.000`.

---

## Screenshots

| 1440p Native Gameplay (Boletaria 1-1) | Live In-Game PC Settings Menu (`F1`) |
| :---: | :---: |
| ![1440p Native Gameplay](docs/screenshots/gameplay-1440p.jpg) | ![In-Game F1 Menu](docs/screenshots/menu-f1.jpg) |

---

## Key Features

- **Native PC Settings Menu (`F1` / `Start + Select`)** — Real-time graphics, display, audio, controls, and session controls (Restart / Quit with two-step confirmation). Available in **13 in-game languages**, displaying as a live side-panel over gameplay and switching to a clean opaque view over in-game menus.
- **Live Upscaling & Frame Generation** — Hot-switch between native TAA, **NVIDIA DLSS** (with selectable models), and **AMD FSR 3**, plus **DLSS Frame Generation** (up to Multi-Frame Gen on RTX 50 series) and **FSR 3 Frame Generation**, without restarting.
- **Automatic Controller & Keyboard Prompts** — All 24 in-game button icons switch live between **PlayStation**, **Xbox**, and **Keyboard & Mouse** based on your last input, styled to match the original UI.
- **4 VRAM Texture Quality Tiers** — `Max (PS5)`, `High (8 GB)`, `Medium (6 GB, -3.8 GB VRAM)`, and `Low (4 GB, -4.0 GB VRAM)` alongside synchronized presets (`Low / Medium / High / Ultra`) for both high-end and modest GPUs.
- **Clean FPS Overlay** — Minimalist corner FPS counter with color-coded `Base XX` real frame rate, frame time, 1% lows, and clean `DLSS FG / FSR 3 FG` display when Frame Generation is active.
- **Shader Preparation & Auto-Updater** — Prepares shaders from your own game files, using several CPU cores, to reduce stutter in game. Interrupted work resumes where it stopped. Archstone checks GitHub Releases for updates and installs them when you click **Update**.
- **ThinLTO + Native Windows PGO Engine** — Optimized Vulkan translation layer with multi-threaded command weaving and CPU visibility culling.

---

## Measured Performance

Measured in Boletaria Palace (1-1), **1440p native Ultra** (no upscaling, 0 generated frames) on **Ryzen 5 7600X + RTX 5060 Ti 16 GB** (Windows 11):

| Scenario | Resolution / Mode | Real FPS | 1% Low | Notes |
| --- | --- | --- | --- | --- |
| Walking (14 s) | 1440p Native (TAA, Ultra) | **62.8 fps** | 36.6 fps | 0 frames > 50 ms, CPU `7.6 ms` |
| Camera pan (12 s) | 1440p Native (TAA, Ultra) | **58.3 fps** | — | 0 frames > 50 ms, CPU `9.1 ms` |
| Static castle view (10 s) | 1440p Native (TAA, Ultra) | **52.6 fps** | 42.1 fps | GPU-bound at **94 %** (134 W) |
| Gameplay with DLSS | 1440p (DLSS Performance) | **65–75+ fps** | — | Large CPU headroom (`85–130 fps` cap) |

*Performance on AMD and Intel GPUs has not been benchmarked yet.*

---

## Requirements

- **OS:** Windows 10 or Windows 11 (64-bit) on an **NTFS** drive.
- **GPU:** Vulkan-capable GPU with up-to-date drivers (4–6 GB VRAM minimum with Medium/Low texture tiers; 8–12 GB+ recommended for High/Max). Currently tested on **NVIDIA**; AMD and Intel are untested.
- **RAM:** 32 GB recommended, with the Windows page file left on. Large levels such as Boletaria need a lot of memory, especially with Max textures. **16 GB PCs can run out of memory and blue-screen:** use Medium or Low textures and close other programs. 8 GB is not supported.
- **Game copy:** Your own **decrypted (ELF)** or **unencrypted (fake-signed) SELF** copy of Demon's Souls (`PPSA01340` / `PPSA01341` / `PPSA01342` / `PPSA01343`, version `01.007.000`). Truly Sony-encrypted retail SELF files cannot be decrypted on PC.

---

## Installation

**[Download Archstone 0.1.14 beta (`Archstone-0.1.14-beta.zip`, 77.6 MB)](https://github.com/FateController/Archstone/releases/download/v0.1.14-beta/Archstone-0.1.14-beta.zip)**

SHA-256: `933DEAC7100B848801211034B83F316C274AB5BCD513B2BED6387AC7CE548E09`

1. Download `Archstone-0.1.14-beta.zip` above (or from the [Releases page](https://github.com/FateController/Archstone/releases)).
2. Extract the archive anywhere on an **NTFS** drive.
3. Run `Archstone.exe`. The launcher detects your game copy automatically (or lets you select its folder).
4. Archstone verifies your copy and builds the native Windows executable locally. Your original game files are only read and never modified. Keep them in place: the installed game still reads its data from that folder.
5. Archstone prepares the shaders. **Prepare every world now** gives the smoothest result but takes longer (about 55 minutes on a Ryzen 5 7600X). Leave it unchecked for a shorter setup.

### What's New in v0.1.14-beta

- Improved memory management when Windows is running low on available memory, with more proactive cleanup of unused graphical resources.
- Reduced shader preparation overhead after a memory-related shutdown.
- Improved memory diagnostics, clearer error messages distinguishing RAM from the Windows page file / commit limit, and additional logging (`limite=` / `prive=`).
- Full version history is in [CHANGELOG.md](CHANGELOG.md); build instructions are in [BUILD.md](BUILD.md).

| Game Copy Format | Status |
| --- | --- |
| Extracted folder | Tested (EU). A US copy was confirmed working by a player. |
| `.zar`, `.pkg`, `.ffpkg`, `.ffpfs`, `.ffpfsc`, `.exfat` | Detected and extracted automatically (untested on full retail dumps) |
| `.zip`, `.rar`, `.7z` | Extract first |

### Updating (from v0.1.13-beta or earlier)

Open `Archstone.exe` and click **Update** when the banner appears, or use **Help → Check for updates** in the launcher (the update is checked against the published SHA-256 and rolls back automatically if interrupted). You can also extract `Archstone-0.1.14-beta.zip` directly over your existing Archstone folder while the launcher and game are closed. Your converted game, saves, settings, shaders and DLSS files are kept.

> **NVIDIA DLSS:** DLSS binaries are not redistributed in Archstone. On RTX cards, the launcher offers to download them directly from NVIDIA after you accept NVIDIA's license.

---

## Troubleshooting

- **"Game copy is incomplete" (`misc`):** Fixed in v0.1.7 for a common case. Some extraction tools skip empty files, and earlier versions required one inside `misc`. Update, then select the same folder again. If a file is really missing, the message now names it.
- **Crash before the first image on NVIDIA:** v0.1.7 adds a safeguard for a driver fault seen on some cards. If the game still closes at startup, please report it with your driver version and logs.
- **Shader preparation failed:** Click **Try again**. Finished work is kept. **Play anyway** opens the launcher without the prepared shaders, so expect more stutter.
- **Encrypted game files:** Archstone cannot decrypt retail files and does not provide any decryption tool.
- **Windows SmartScreen warning:** `Archstone.exe` is not signed. Check the SHA-256 above before choosing *More info → Run anyway*.
- **GPU driver updates:** A new driver may require the shaders to be prepared again.

## Known Issues

- Memory-related shutdowns may still occur on some configurations, especially during longer play sessions or demanding areas. Memory safety protections remain enabled to help prevent system instability — keep the Windows page file set to system-managed and use Medium or Low textures if memory is tight.
- Scenery can be missing at first when an area loads for the first time on a new install.
- A freeze reported on some NVIDIA laptops.
- The world preview video at an archstone can look corrupted the first time it opens.
- Flickering in Soul Form and when collecting souls.
- Black screen or freeze reported by a player in world 3-2 (Tower of Latria).
- Short stutters when loading a level or entering a new area.
- AMD and Intel GPUs have not been tested. Archstone is Windows-only.

## Reporting a Bug

[Open an issue](https://github.com/FateController/Archstone/issues) with your Archstone version, game ID (`PPSA…`), CPU, GPU, driver version and Windows version. For a crash, attach the matching `jeu-*.err` **and** `jeu-*.out` files from `donnees/journaux/`. Remove personal paths first, and never upload game files.

> **Stay safe:** Archstone is only distributed through this repository. Never run a command posted in a comment, even if it claims to fix a bug.

---

## Contributing

Want to help improve Archstone? I welcome bug reports, testing on different PCs, documentation improvements, and code contributions. If you can reproduce a crash or a frame rate drop, sharing the exact spot and the steps that trigger it is a great place to start.

Read the [contribution guide](CONTRIBUTING.md) or [browse open issues](https://github.com/FateController/Archstone/issues).

## Source Layout

| Folder | Description |
| --- | --- |
| `lanceur/` | Windows launcher, installer, and WebView2 UI |
| `moteur/` | Vulkan graphics engine and shader recompiler |
| `moteur-pont/` | Bridge between the recompiled game and the graphics engine |
| `core/` | Executable relinker and PS5 system library shims |
| `tp/`, `3rdparty/` | Open-source third-party libraries |

---

## License & Credits

Licensed under **GPL-2.0** — see [LICENSE](LICENSE).  
Archstone builds upon the work of several open-source projects — see [CREDITS.md](CREDITS.md).

Archstone is an independent project and is not affiliated with Sony Interactive Entertainment, Bluepoint Games, or FromSoftware.
