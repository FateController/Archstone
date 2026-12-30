# Changelog

All notable releases of **Archstone** are documented here.

## v0.1.15-beta — 2026-12-30

### License compliance & packaging
- Removed `SPIRV-Tools` (Apache 2.0 debug shader validation, unused at runtime) from the distributed graphics driver (`-28.6 MB` unstripped) and shader tool for full GPL-2.0 compatibility.
- Bundled complete verbatim third-party licenses and notices in `LICENSES/` (47 files, including Kyty MIT, mimalloc MIT, AMD FidelityFX MIT, FFmpeg LGPL-2.1+ with source pointers, and libjpeg-turbo / IJG).
- Updated `README.md`, `CREDITS.md`, and `moteur/CREDITS.txt` with clear upfront attribution and dated modification notes.
- Hardened local and GitHub Actions ZIP packaging (`Assembler-Version.ps1` and `verify_release_zip.py`) to require `LICENSES/`, exclude the 4 unused runtime PRX modules, and reject any `SPIRV-Tools` linkage.

### Performance & stability
- Removed unnecessary CPU label waits on ready visibility masks (`vis8`), eliminating multi-millisecond CPU wait spikes.
- Added native game exposure texture forwarding to DLSS Super Resolution (`KYTY_DLSS_GAME_EXPOSURE=1`, with automatic fallback to auto-exposure and multi-view cache preservation across menus).
- Fixed `KYTY_PRESENT_MODE` (`Immediate` / `Mailbox` / `Fifo`) parsing in the renderer bridge.
- Measured A/B improvement vs `v0.1.14-beta` (1440p DLSS Quality, 0 generated frames, Nexus): `+2.3 fps` (`69.7 -> 72.0 fps`), lower CPU render time (`7.9 -> 7.4 ms`), and `0` DLSS re-creations when opening/closing menus.

---

## v0.1.14-beta — 2026-12-29

**SHA-256 (`Archstone-0.1.14-beta.zip`):** `933DEAC7100B848801211034B83F316C274AB5BCD513B2BED6387AC7CE548E09`

### What's improved
- Improved memory management when Windows is running low on available memory (`pression-en-jeu-v2` proactive texture-pool trimming and shorter stale-image retention below 3 GiB Windows commit margin).
- More proactive cleanup of unused graphical resources with no performance penalty when headroom is normal.
- Reduced shader preparation overhead after a memory-related shutdown (`ARCHSTONE_PRETS=4500` on subsequent launch after a memory close).
- Improved memory diagnostics and clearer error messages distinguishing physical RAM from the Windows commit / page-file limit.
- Additional logging (`limite=` and `prive=`) on emergency memory shutdowns to help investigate memory-related issues.

### Known issues
- Memory-related shutdowns may still occur on some configurations.
- Longer play sessions and demanding areas require further testing.
- Memory safety protections remain enabled to help prevent system instability.

---

## v0.1.13-beta — 2026-12-28

**SHA-256 (`Archstone-0.1.13-beta.zip`):** `15623AAF669DF8A8478ACB213A545969CF2AE2E4E3DA03C9689F5B70E0807BFF`

- Reduced memory-related shutdowns: low free RAM alone no longer triggers emergency shutdown when read guards are active; Windows commit limit remains guarded.
- Texture auto-stepdown option after a memory shutdown, faster world startup, improved save backup retention (one daily copy kept for a week), and SHA-256 verified auto-updates with automatic rollback.
- Fixed intro skip flash, F1/F2/F3/Insert background key handling, and folder-move link repair.

## v0.1.12-beta — 2026-12-27

- Faster rendering across scenes (triangle-sorting fix applied for all players) and fewer hitches.
- Fixed controller/keyboard prompt hitching and stencil/image re-creation after archstones.

## v0.1.11-beta — 2026-12-27

- Fixed premature emergency memory shutdowns on 16 GB PCs.

## v0.1.10-beta — 2026-12-27

- Added keyboard and controller rebinding inside the in-game F1 menu, faster world loading, smoother frame pacing, 16 GB protection, and safer shutdown.

## v0.1.9-beta — 2026-12-27

- Cloth crash fix, full shader preparation at first launch, lower memory usage on smaller PCs, and clean exit handling.

## v0.1.8-beta — 2026-12-26

- Restored PGO + ThinLTO optimized graphics module and expanded NVIDIA startup safeguard.

## v0.1.7-beta — 2026-12-26

- Improved game copy detection (including empty optional `misc` files), shader preparation retry/recovery, and NVIDIA pipeline-key safeguard.

## v0.1.6-beta — 2026-12-25

- Added unencrypted (fake-signed) SELF support, audio fix, WebView2 auto-updater UI-thread fix, and strict DLL import verification.

## v0.1.5-beta / v0.1.4-beta — 2026-12-25

- Localized crash and update errors in 24 languages, appended last crash log line, live update progress %, and version fixes.

## v0.1.3-beta — 2026-12-25

- Prefer ELF eboot over SELF, relaxed root size checks, encrypted PRX detection, OneDrive/junction warning, and 24-language update banner.

## v0.1.2-beta — 2026-12-25

- Dynamic PE patching across all `01.007.000` dumps, all 4 regions (`PPSA01340`–`PPSA01343`), and all 24 launcher languages.

## v0.1.1-beta — 2026-12-25

- Accept any decrypted `01.007.000` ELF eboot (including `eboot.bin.elf`).

## v0.1-beta — 2026-12-25

- Initial public beta release with 13-language in-game F1 menu, live DLSS/FSR/TAA switching, and automated Windows installer.
