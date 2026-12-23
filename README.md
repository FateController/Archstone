# Archstone

**Demon's Souls (PS5) on PC, native Windows port. Version 0.1, beta.**

Archstone converts *your own copy* of the game into a Windows program, on your PC, and replaces the console's graphics driver with a Vulkan renderer.

**This repository contains no game files.** No executable, shader, texture, sound or key from the game is included, and none will be provided. You need your own copy of Demon's Souls, version 01.007.000, already decrypted.

## Download

**[Download Archstone 0.1 beta](https://github.com/FateController/Archstone/blob/telechargement/Archstone-0.1-beta.zip?raw=true)** (84 MB)

This is a first test version. Known problem: the game can freeze in Boletaria. If it does, wait 15 seconds, close it and send the report from Help.

## What you need

- Windows 10 or 11, 64-bit, on an NTFS drive
- A Vulkan graphics card. NVIDIA is the only brand tested so far. AMD and Intel are untested.
- Your copy of the game (`PPSA01341`, version `01.007.000`), decrypted: `eboot.bin` must be a plain ELF file

## Install

1. [Download Archstone](https://github.com/FateController/Archstone/blob/telechargement/Archstone-0.1-beta.zip?raw=true) and unzip it anywhere on an NTFS drive.
2. Open `Archstone.exe`. It looks for the game on all your drives, or you can choose it yourself.
3. Archstone checks the copy, then builds the Windows version. Your copy is only read, never changed.

| Copy of the game | State |
|---|---|
| Folder | Tested |
| `.zar` `.pkg` `.ffpkg` `.ffpfs` `.ffpfsc` `.exfat` | Recognised and extracted first. Not yet tested with a complete real copy |
| `.zip` `.rar` `.7z` | Not supported: unzip it first |

## Options

Press **F1** in game: DLSS, FSR or the game's own anti-aliasing, 3D resolution, frame generation, shadows, textures and more.

DLSS files are not in this repository. On RTX cards, Archstone offers to download them from NVIDIA after you accept NVIDIA's licence.

## Known limits

- First beta: expect bugs. Please attach the report made by the launcher when you open an issue.
- The first launch prepares the shaders, which takes longer. A new graphics driver makes it start again.

## Source code

| Folder | Content |
|---|---|
| `lanceur/` | Launcher and installer |
| `moteur/` | Graphics engine |
| `moteur-pont/` | Link between the game and the engine |
| `tp/`, `3rdparty/` | Open-source libraries |
| `core/` | Executable converter and system libraries |

## Licence and credits

GPL-2.0, see `LICENSE`. Archstone builds on open-source projects: see `CREDITS.md`.

Archstone is an independent project. It is not affiliated with Sony Interactive Entertainment, Bluepoint Games or FromSoftware.
