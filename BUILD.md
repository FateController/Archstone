# Building Archstone from Source (Windows)

Build in a clean source checkout. Use short absolute local paths without spaces or special characters. Do not build in an installation directory. No game installation is required.

## Prerequisites

1. **Git** (with submodules initialized):
   ```powershell
   git clone --recursive https://github.com/FateController/Archstone.git
   cd Archstone
   # or if already cloned:
   git submodule update --init --recursive
   ```
2. **MSYS2** (default `C:\msys64`, or set `ARCHSTONE_MSYS2` to your MSYS2 root) with both **UCRT64** and **CLANG64** toolchains:
   ```bash
   pacman -S --needed \
     mingw-w64-ucrt-x86_64-gcc \
     mingw-w64-ucrt-x86_64-cmake \
     mingw-w64-ucrt-x86_64-ninja \
     mingw-w64-ucrt-x86_64-python \
     mingw-w64-ucrt-x86_64-binutils \
     mingw-w64-clang-x86_64-clang \
     mingw-w64-clang-x86_64-lld
   ```
3. **.NET Framework 4** (`%WINDIR%\Microsoft.NET\Framework64\v4.0.30319\csc.exe`, pre-installed on Windows 10/11).
4. Microsoft.Web.WebView2 from NuGet (tested with 1.0.4370.26). Copy Microsoft.Web.WebView2.Core.dll and Microsoft.Web.WebView2.WinForms.dll from lib/net462, WebView2Loader.dll from runtimes/win-x64/native and LICENSE.txt to build\webview2. Record the package name and version in build\webview2\VERSION.txt.
5. Obtain the separate far-ps5pkg source by danzig666 (commit 55f7c7cde98e4842b18153f4c8b3ca4a6e9f877f of https://github.com/danzig666/far-ps5pkg). Set PS5PKG_SOURCE_DIR to its absolute source directory containing CMakeLists.txt and src/image.h. The helper build enables PS5PKG_GPL2_ONLY. The local test used a source snapshot, not an authenticated remote checkout.
6. Install Git for Windows with Bash, Windows PowerShell 5.1 and Python 3. Keep all submodule metadata. The FFmpeg submodule selects its package by commit ID. For offline use, pass -DFFMPEG_PREBUILT_DIR=... to the first CMake command with the extracted MinGW x64 release for that submodule (9ac4cfd195f1). A locally available package was used for testing.

## Build from the repository root

Use PowerShell. Stop after any nonzero exit code. Leave build directory overrides unset for this example. UCRT64 must precede CLANG64 on PATH.

### 1. System modules and relinker

~~~powershell
if (!$env:ARCHSTONE_MSYS2) { $env:ARCHSTONE_MSYS2 = 'C:\msys64' }
$env:PATH = "$env:ARCHSTONE_MSYS2\ucrt64\bin;$env:ARCHSTONE_MSYS2\clang64\bin;$env:PATH"
cmake -G Ninja -DCMAKE_BUILD_TYPE=Release -DARCHPC_GPU_BACKEND=arch -DARCHPC_ARCH_JOBS=3 -S . -B build\core
ninja -C build\core -j 6 libs relinker mimalloc
~~~

The arch backend generates the EntryGpu.cpp rule used by the bridge. The default target alone does not build all patched libraries.

### 2. Renderer and launcher shader tool

~~~powershell
powershell -NoProfile -ExecutionPolicy Bypass -File moteur-pont\compile.ps1 -PgoMode USE -Jobs 6
ninja -C build\moteur -j 3 archshaders
Get-ChildItem lanceur\moteur\shaders\*.hints | ForEach-Object {
    & .\build\moteur\archshaders.exe --check-hints $_.FullName
    if ($LASTEXITCODE) { throw "Invalid hints: $_" }
}
~~~

The archshaders target supports the two launcher operations on extracted directories, --make-seeds and --apply-hints, plus --check-hints. It does not implement the full upstream emulator CLI. The renderer and tool share the static key implementation.

### 3. Bridge and patched modules

~~~powershell
python moteur-pont\genere.py
powershell -NoProfile -ExecutionPolicy Bypass -File moteur-pont\compile-pont.ps1 -Jobs 4
powershell -NoProfile -ExecutionPolicy Bypass -File moteur-pont\nid.ps1
~~~

### 4. Helper tools

~~~powershell
cmake -G Ninja -DCMAKE_BUILD_TYPE=Release -S tools\packaging -B build\tools "-DPS5PKG_SOURCE_DIR=$env:PS5PKG_SOURCE_DIR"
ninja -C build\tools -j 3 extraire archcharge
~~~

### 5. Assemble the Release Folder (`Archstone.exe` + full tree)

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File lanceur\moteur\Assembler-Version.ps1 -Vers build\release\Archstone
```

`Assembler-Version.ps1`:
- Compiles `Archstone.exe` from `lanceur/moteur/Installation.cs` + `lanceur/fenetre/Ouverture.cs` with `lanceur/archstone.ico`.
- Copies all scripts, UI assets, configs, shader hint tables, and custom button icons directly from the repository.
- Strips debug symbols from `*.prx` modules while verifying their exports and DLL imports are unchanged.
- Automatically updates `moteur-neuf.json` (`_pour`) to match the SHA-256 prefix of the freshly built `libSceAgcDriver.prx`.
- Rejects known game and NVIDIA filenames. Review the complete file list separately before distribution.

### 6. Verify the Release Archive

```powershell
Compress-Archive build\release\Archstone build\release\Archstone-0.1.14-beta.zip
python outils\verify_release_zip.py build\release\Archstone-0.1.14-beta.zip
```

`verify_release_zip.py` validates required runtime DLLs, PRX exports/imports, moteur-neuf.json (_pour), and confirms no game or NVIDIA binaries were packaged.

---

## Build on GitHub

`.github/workflows/release-zip.yml` runs the steps above from a fresh checkout for every push to `main` and every pull request, or by hand (Actions > Release zip > Run workflow). Each run has the zip as an artifact, and its summary shows the commit, the submodule versions and the SHA-256. Pushes and pull requests that only change `.md` files are skipped. A version tag always builds.

For a release, set the new version in `Installation.cs` (`CurrentTag`) as usual, then push the tag:

```powershell
git tag v0.1.15-beta
git push origin v0.1.15-beta
```

The workflow puts `Archstone-0.1.15-beta.zip` on a draft release for that tag. Read it over and publish it by hand. Push only the tag and do not create the release by hand: that would start the workflow too and leave a second, draft release beside yours.

The MSYS2 packages are pinned in `.github/msys2-packages.sha256`. To move to newer ones, run this in an MSYS2 shell and commit the file:

```bash
mkdir -p /tmp/db && pacman -Sy --dbpath /tmp/db
pacman -Sp --dbpath /tmp/db --print-format '%h  %r/%f' \
  mingw-w64-ucrt-x86_64-{gcc,cmake,ninja,python,binutils,ccache} \
  mingw-w64-clang-x86_64-{clang,lld} > .github/msys2-packages.sha256
```

---

## Release Asset Provenance

Selected package inputs and build dependencies are listed below.

| File(s) in Release | Location in Repo | Origin / How It Is Produced |
| --- | --- | --- |
| `moteur/moteur-neuf.json` | `lanceur/moteur/moteur-neuf.json` | Plain JSON runtime configuration (environment switches for the Vulkan renderer). `_pour` is automatically stamped at assembly time with the 8-char SHA-256 prefix of `libSceAgcDriver.prx`. |
| `moteur/shaders/ordinaux.txt` | `lanceur/moteur/shaders/ordinaux.txt` | Three export ordinals (`21 41 48`) of our own `libSceAgcDriver.prx` prep module used by `archcharge.exe` to drive offline shader warmup. |
| `moteur/shaders/pass-states.json` | `lanceur/moteur/shaders/pass-states.json` | Numeric Vulkan render-pass pipeline state descriptions (from upstream `KytyPS5-DSW`, source path replaced by a neutral identifier — no game shaders or assets). Used by `archshaders.exe --make-seeds` when reading the user's own game files. |
| `moteur/shaders/complet.hints`, `depart.hints`, `essentiel.hints` | `lanceur/moteur/shaders/*.hints` | Compressed specialization records and pipeline recipes recorded during test runs (`shader-hints.cpp`). The generator replaces both code fields with lengths and hashes and retains specialization metadata. At install/launch time, `archshaders.exe --apply-hints` uses these keys to select which shaders to translate from the **user's own decrypted game copy**. |
| `moteur/icones/clavier/*.rgba`, `moteur/icones/xbox/*.rgba` | `lanceur/moteur/icones/` | 48 custom-rendered 128×128 RGBA button prompt textures (24 Xbox + 24 Keyboard & Mouse) created specifically for Archstone's live input-prompt switcher (`moteur/local/IconesBoutons.hpp`). |
| `moteur/shaders/archcharge.exe` | `tools/archcharge/archcharge.c` | Compiled from `tools/archcharge/archcharge.c` (`gcc -O2 ... -lkernel32 -luser32 -lgdi32`). |
| `moteur/outils/extraire.exe` | `tools/extraire/extraire.cpp` | Compiled from `tools/extraire/extraire.cpp` with far-ps5pkg, `3rdparty/ZArchive` and `3rdparty/zstd`. |
| `moteur/webview2/*.dll` | External (NuGet) | Official Microsoft WebView2 runtime redistributable (`Microsoft.Web.WebView2`). |
| `moteur/dll/*.dll` | Toolchain / build | MinGW UCRT64 runtime DLLs (`libgcc_s_seh-1.dll`, `libstdc++-6.dll`, `libwinpthread-1.dll`) and `mimalloc` built from `3rdparty/mimalloc`. |
