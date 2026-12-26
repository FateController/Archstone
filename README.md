# Archstone

**Demon's Souls (PS5) on PC — native Windows port (v0.1 beta).**

Archstone converts *your own decrypted copy* of the game into a native Windows executable on your PC and replaces the console's graphics driver with a high-performance Vulkan renderer.

> **No game files are included in this repository or in any release.** No executable, shader, texture, audio, or encryption key from the game is distributed. You must provide your own legally obtained, decrypted copy of Demon's Souls (`PPSA01341`, version `01.007.000`).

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
- **Parallel Shader Precompilation & Auto-Updater** — Multi-core precompilation from your own game files to eliminate gameplay shader stutter, plus built-in GitHub Release update checking and one-click in-launcher updates.
- **ThinLTO + Native Windows PGO Engine** — Optimized Vulkan translation layer (`~21 MB` driver module) with multi-threaded command weaving and CPU visibility culling.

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
- **Game copy:** Your own **decrypted (ELF)** or **unencrypted (fake-signed) SELF** copy of Demon's Souls (`PPSA01340` / `PPSA01341` / `PPSA01342` / `PPSA01343`, version `01.007.000`). Truly Sony-encrypted retail SELF files cannot be decrypted on PC.

---

## Installation

**[Download Archstone 0.1.6 beta (`Archstone-0.1.6-beta.zip`, 83.7 MB)](https://github.com/FateController/Archstone/releases/download/v0.1.6-beta/Archstone-0.1.6-beta.zip)** — SHA-256 prefix: `73D190FA`

1. Download `Archstone-0.1.6-beta.zip` above (or from the [Releases page](https://github.com/FateController/Archstone/releases/tag/v0.1.6-beta)).
2. Extract the archive anywhere on an **NTFS** drive.
3. Run `Archstone.exe`. The launcher detects your game copy automatically (or lets you select its folder).
4. Archstone verifies your copy and builds the native Windows executable locally. Your original game files are only read and never modified.

| Game Copy Format | Status |
| --- | --- |
| Extracted folder | Tested |
| `.zar`, `.pkg`, `.ffpkg`, `.ffpfs`, `.ffpfsc`, `.exfat` | Detected and extracted automatically (untested on full retail dumps) |
| `.zip`, `.rar`, `.7z` | Extract first |

> **NVIDIA DLSS:** DLSS binaries are not redistributed in Archstone. On RTX cards, the launcher offers to download them directly from NVIDIA after you accept NVIDIA's license.

---

## Troubleshooting & Known Limits

- **Windows SmartScreen warning:** `Archstone.exe` is unsigned in beta. Click *More info → Run anyway* after verifying the release SHA-256.
- **First launch / shader preparation:** Preparing shaders on first launch takes several minutes depending on your CPU. Updating your GPU driver will trigger shader re-preparation.
- **Bug reports:** This is an early beta (`v0.1`). When opening an issue, please include your CPU, GPU, VRAM, Windows version, and attach the log file generated by the launcher (`donnees/journaux/`).

---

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
