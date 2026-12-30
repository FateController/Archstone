"""Controle obligatoire avant toute publication d'un zip Archstone.
Verifie :
1. Presence de tous les fichiers obligatoires.
2. Vraie installation.html (>= 38 Ko, fmtEta, poids.shad=900, banniere MAJ 24 langues).
3. Aucun chemin de dev en dur dans moteur-neuf.json, et _pour == SHA256(libSceAgcDriver.prx).
4. Aucune DLL manquante (ex. libunwind.dll) dans les imports de libSceAgcDriver.prx et libSceAjm*.prx.
5. Integrite zip (testzip) + validite JSON de lang-erreurs.json.
"""
import hashlib
import json
import os
import re
import subprocess
import sys
import tempfile
import zipfile

import shutil
OBJDUMP = shutil.which("objdump") or os.path.join(os.environ.get("ARCHSTONE_MSYS2", r"C:\msys64"), "ucrt64", "bin", "objdump.exe")
WIN_SYSTEM_DLLS = {
    "kernel32.dll", "user32.dll", "gdi32.dll", "advapi32.dll", "shell32.dll",
    "ole32.dll", "oleaut32.dll", "ws2_32.dll", "winmm.dll", "version.dll",
    "bcrypt.dll", "crypt32.dll", "wintrust.dll", "avrt.dll", "powrprof.dll",
    "setupapi.dll", "imm32.dll", "cfgmgr32.dll", "dxgi.dll", "d3d11.dll",
    "d3d12.dll", "vulkan-1.dll", "ntdll.dll", "msvcrt.dll", "ucrtbase.dll",
    "shlwapi.dll", "psapi.dll", "dbghelp.dll", "iphlpapi.dll", "secur32.dll",
    "dwmapi.dll", "uxtheme.dll", "comdlg32.dll", "comctl32.dll", "hid.dll",
    "xinput1_4.dll", "xinput9_1_0.dll", "opengl32.dll", "rpcrt4.dll",
    "winhttp.dll", "netapi32.dll", "userenv.dll", "oleacc.dll",
}


def is_windows_dll(name: str) -> bool:
    low = name.lower()
    if low in WIN_SYSTEM_DLLS:
        return True
    if low.startswith("api-ms-win-") or low.startswith("ext-ms-win-"):
        return True
    return False


def check_zip(zip_path: str) -> int:
    errors = []
    with zipfile.ZipFile(zip_path, "r") as z:
        bad = z.testzip()
        if bad is not None:
            errors.append(f"ZIP CORROMPU: {bad}")

        names = set(z.namelist())
        bundled_dlls = {
            os.path.basename(n).lower()
            for n in names
            if n.lower().endswith(".dll") or n.lower().endswith(".prx")
        }

        # 1. Fichiers obligatoires
        required = [
            "Archstone/Archstone.exe",
            "Archstone/recomplauncher.json",
            "Archstone/moteur/ui/installation.html",
            "Archstone/moteur/Shaders.ps1",
            "Archstone/moteur/Installer.ps1",
            "Archstone/moteur/Jouer.ps1",
            "Archstone/moteur/Detecter.ps1",
            "Archstone/moteur/lang-erreurs.json",
            "Archstone/moteur/moteur-neuf.json",
            "Archstone/moteur/libs/libSceAgcDriver.prx",
            "Archstone/moteur/libs/libSceAjm.prx",
            "Archstone/moteur/libs/libSceAjm.native.prx",
            "Archstone/LICENSE",
            "Archstone/CREDITS.md",
            "Archstone/LICENSES/INDEX.md",
            "Archstone/LICENSES/Kyty-MIT.txt",
            "Archstone/LICENSES/mimalloc-MIT.txt",
            "Archstone/LICENSES/AMD-FidelityFX-MIT.txt",
            "Archstone/LICENSES/FFmpeg-SOURCE.txt",
            "Archstone/LICENSES/FFmpeg-copyright.txt",
            "Archstone/LICENSES/LGPL-2.1.txt",
            "Archstone/LICENSES/libjpeg-turbo-README.ijg",
        ]
        for r in required:
            if r not in names:
                errors.append(f"MANQUANT: {r}")

        # 2. installation.html
        if "Archstone/moteur/ui/installation.html" in names:
            html = z.read("Archstone/moteur/ui/installation.html").decode("utf-8", "replace")
            for marker in [
                "fmtEta",
                "poids={dlss:20,ext:200,prep:6,conv:62,shad:900}",
                "MAJ_T",
                "peindreMaj",
                "updateProgress",
            ]:
                if marker not in html:
                    errors.append(f"REGRESSION installation.html: marqueur absent -> {marker}")
            if len(html.encode("utf-8")) < 38000:
                errors.append(f"REGRESSION installation.html: trop petit ({len(html.encode('utf-8'))} o < 38000 o)")

        # 3. moteur-neuf.json + _pour match
        agc_sha = None
        if "Archstone/moteur/libs/libSceAgcDriver.prx" in names:
            agc_sha = hashlib.sha256(z.read("Archstone/moteur/libs/libSceAgcDriver.prx")).hexdigest()[:8].upper()
        if "Archstone/moteur/moteur-neuf.json" in names:
            mn_raw = z.read("Archstone/moteur/moteur-neuf.json").decode("utf-8-sig", "replace")
            if "Archstone essai" in mn_raw or "DS-Remake-Recomp" in mn_raw:
                errors.append("CHEMIN DEV EN DUR dans moteur-neuf.json")
            try:
                mn = json.loads(mn_raw)
                if agc_sha and mn.get("_pour") != agc_sha:
                    errors.append(f"MISMATCH moteur-neuf.json _pour={mn.get('_pour')} != AgcDriver={agc_sha}")
            except Exception as exc:
                errors.append(f"moteur-neuf.json JSON invalide: {exc}")

        # 4. lang-erreurs.json
        if "Archstone/moteur/lang-erreurs.json" in names:
            try:
                data = json.loads(z.read("Archstone/moteur/lang-erreurs.json").decode("utf-8"))
                if len(data) < 20:
                    errors.append(f"lang-erreurs.json incomplet ({len(data)} langues)")
            except Exception as exc:
                errors.append(f"lang-erreurs.json invalide: {exc}")

        # 5. Imports DLL de libSceAgcDriver.prx et libSceAjm*.prx
        if os.path.isfile(OBJDUMP):
            with tempfile.TemporaryDirectory() as td:
                for prx in [
                    "Archstone/moteur/libs/libSceAgcDriver.prx",
                    "Archstone/moteur/libs/libSceAjm.prx",
                    "Archstone/moteur/libs/libSceAjm.native.prx",
                ]:
                    if prx not in names:
                        continue
                    lp = os.path.join(td, os.path.basename(prx))
                    with open(lp, "wb") as f:
                        f.write(z.read(prx))
                    out = subprocess.check_output([OBJDUMP, "-p", lp], text=True, errors="replace")
                    for dll in sorted(set(re.findall(r"DLL Name:\s+(\S+)", out))):
                        if not is_windows_dll(dll) and dll.lower() not in bundled_dlls:
                            errors.append(f"DLL MANQUANTE POUR {os.path.basename(prx)}: {dll}")

        # 5b. Modules exclus (retires depuis 0.1.9)
        excluded_prx = {
            "libscevideodec2.prx",
            "libscenkwebkitrequirements.prx",
            "libscevideodec.prx",
            "libscevdecsw.prx",
        }
        for n in sorted(names):
            if os.path.basename(n).lower() in excluded_prx:
                errors.append(f"MODULE EXCLU PRESENT: {n}")

        # 5c. Absence SPIRV-Tools (Apache 2.0) dans les binaires du moteur
        spirv_needles = (b"spvtools", b"SPIR-V Tools", b"Invalid SPIR-V magic number")
        for bin_entry in (
            "Archstone/moteur/libs/libSceAgcDriver.prx",
            "Archstone/moteur/shaders/libSceAgcDriver.prx",
            "Archstone/moteur/shaders/archshaders.exe",
        ):
            if bin_entry in names:
                blob = z.read(bin_entry)
                found = [s.decode() for s in spirv_needles if s in blob]
                if found:
                    errors.append(f"SPIRV-TOOLS PRESENT DANS {bin_entry}: {found}")

        # 6. SHA256
        h = hashlib.sha256()
        with open(zip_path, "rb") as f:
            for chunk in iter(lambda: f.read(1 << 20), b""):
                h.update(chunk)
        print(f"ZIP: {zip_path}")
        print(f"SHA256: {h.hexdigest()[:8].upper()}")

    if errors:
        print(f"ECHEC ({len(errors)} probleme(s)):")
        for e in errors:
            print("  -", e)
        return 1
    print("OK: tous les controles de stabilite sont passes.")
    return 0


if __name__ == "__main__":
    if len(sys.argv) != 2:
        print("Usage: python verify_release_zip.py <chemin-du-zip>")
        sys.exit(2)
    sys.exit(check_zip(sys.argv[1]))
