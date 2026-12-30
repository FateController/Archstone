# Archstone Credits

Fate leads the Archstone project and its PC port.

Archstone is an unofficial Windows port based on **AnyPS5** and **KytyPS5**, built on the original **Kyty** project.

## Core Foundations

- **[AnyPS5](https://github.com/boykopovar/AnyPS5)** (AnyKyty branch) — binary relinking port foundation, PS5 compatibility layer, and engine integration.
- **[KytyPS5](https://github.com/chenxiao07/KytyPS5)** by **chenxiao07** and contributors, including **DevList1454** (`KytyPS5-DSW` build `v20261221`, commit `342b776c619771e1db5b3a21e6186b3709e94668`) — Vulkan graphics engine and shader tools.
- **InoriRus** — original **Kyty** codebase distributed under the [MIT License](LICENSES/Kyty-MIT.txt).

## Additional Open-Source Contributions

- **Xarishark** — GitHub Actions CI and automated release packaging (PR #14).
- **[todojuegos67-bot/KytyPS5](https://github.com/todojuegos67-bot/KytyPS5)** — free-block reuse in memory management.
- **Fyzenon** (`rwwo8/yotei-port`) — GPU transfer saturation fix.
- **danzig666** — `far-ps5pkg` package reader.
- **[shadPS4](https://github.com/shadps4-emu/shadPS4)** — compatibility components inherited via AnyPS5.
- **IFreemz**, **bbport**, and **KytyPS5** contributors — DLSS/NGX bridge header interface.

## Licenses & Third-Party Components

- Archstone is distributed under the [GNU General Public License v2.0](LICENSE).
- Verbatim license texts and notices for bundled and linked third-party libraries — including **Kyty** (MIT), **mimalloc** (MIT), **AMD FidelityFX SDK** (MIT), **FFmpeg** (LGPL-2.1+), **libjpeg-turbo / IJG**, **SDL2**, **VMA**, **fmt**, **Tracy**, **xxHash**, **zstd**, **Zydis**, and others — are included in [`LICENSES/`](LICENSES/INDEX.md).
- **FFmpeg** is built under LGPL-2.1+ from `KytyPS5/ext-ffmpeg-core` (`9ac4cfd195f1`, see `LICENSES/FFmpeg-SOURCE.txt`).

All rights to *Demon's Souls* and its game content belong to their respective owners.
