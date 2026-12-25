"""Controle obligatoire avant toute publication d'un zip Archstone.
Verifie que le zip contient la vraie installation.html (ETA + % global + % par etape + banniere MAJ),
aucun chemin de dev en dur (D:\\Games\\Archstone essai), et la presence de lang-erreurs.json.
"""
import hashlib
import json
import sys
import zipfile


def check_zip(zip_path: str) -> int:
    errors = []
    with zipfile.ZipFile(zip_path, "r") as z:
        names = set(z.namelist())

        # 1. Fichiers obligatoires
        required = [
            "Archstone/Archstone.exe",
            "Archstone/moteur/ui/installation.html",
            "Archstone/moteur/Shaders.ps1",
            "Archstone/moteur/Installer.ps1",
            "Archstone/moteur/Jouer.ps1",
            "Archstone/moteur/Detecter.ps1",
            "Archstone/moteur/lang-erreurs.json",
            "Archstone/moteur/moteur-neuf.json",
        ]
        for r in required:
            if r not in names:
                errors.append(f"MANQUANT: {r}")

        # 2. installation.html doit avoir ETA + % global + % par etape + banniere MAJ 24 langues
        if "Archstone/moteur/ui/installation.html" in names:
            html = z.read("Archstone/moteur/ui/installation.html").decode("utf-8", "replace")
            for marker in ["fmtEta", "poids={dlss:20,ext:200,prep:6,conv:62,shad:900}", "MAJ_T", "peindreMaj", "updateProgress"]:
                if marker not in html:
                    errors.append(f"REGRESSION installation.html: marqueur absent -> {marker}")
            if len(html.encode("utf-8")) < 38000:
                errors.append(f"REGRESSION installation.html: trop petit ({len(html.encode('utf-8'))} o < 38000 o)")

        # 3. Aucun chemin de dev en dur dans moteur-neuf.json
        if "Archstone/moteur/moteur-neuf.json" in names:
            mn = z.read("Archstone/moteur/moteur-neuf.json").decode("utf-8", "replace")
            if "Archstone essai" in mn or "DS-Remake-Recomp" in mn:
                errors.append("CHEMIN DEV EN DUR dans moteur-neuf.json")

        # 4. lang-erreurs.json valide JSON
        if "Archstone/moteur/lang-erreurs.json" in names:
            try:
                data = json.loads(z.read("Archstone/moteur/lang-erreurs.json").decode("utf-8"))
                if len(data) < 20:
                    errors.append(f"lang-erreurs.json incomplet ({len(data)} langues)")
            except Exception as exc:
                errors.append(f"lang-erreurs.json invalide: {exc}")

        # 5. Resume SHA256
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
