#!/usr/bin/env bash
set -euo pipefail
REPO_ROOT="$(cd "$(dirname "$0")/.." && pwd)"
WORK_DIR="${ARCHSTONE_WORK_DIR:-$REPO_ROOT/build/pont}"
cd "$WORK_DIR"
cat pont.log 2>/dev/null || true
grep -aE "error:" pont-ninja.txt 2>/dev/null | grep -av "ld.exe\|collect2\|linker" | cut -c1-240 | sort -u | head -40 || true
grep -a "undefined reference" pont-ninja.txt 2>/dev/null | sed 's/.*undefined reference to//' | sort | uniq -c | head -70 || true
grep -a "multiple definition" pont-ninja.txt 2>/dev/null | sed 's/.*multiple definition of//' | cut -c1-200 | sort | uniq -c | head -20 || true
tail -3 pont-ninja.txt 2>/dev/null | cut -c1-400 || true
ls -la pont/sortie/*.prx 2>/dev/null || true
