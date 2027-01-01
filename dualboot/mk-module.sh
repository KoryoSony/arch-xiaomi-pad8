#!/usr/bin/env bash
# Packs out/yupei-dualboot-module.zip (Magisk / KernelSU module for HyperOS)
# with the current out/recovery.img.
set -euo pipefail
. "$(dirname "$0")/../config.sh"
[ -s "$OUT/recovery.img" ] || { echo "missing $OUT/recovery.img" >&2; exit 1; }
T=$(mktemp -d)
cp -a "$TOP/dualboot/android-module/." "$T/"
cp "$OUT/recovery.img" "$T/recovery.img"
rm -f "$OUT/yupei-dualboot-module.zip"
(cd "$T" && zip -qr -X "$OUT/yupei-dualboot-module.zip" .)
rm -rf "$T"
echo "module: $OUT/yupei-dualboot-module.zip"
