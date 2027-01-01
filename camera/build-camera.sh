#!/usr/bin/env bash
# Builds out/yupei-camerad: both cameras as ordinary V4L2 cameras for every
# program. The colour tuning comes from the stock ROM's own tuning files, so
# tools/extract-stock.sh has to run first. Run inside the build container.
set -euo pipefail
. "$(dirname "$0")/../config.sh"
C=$TOP/camera G=$(mktemp -d)
pacman -S --noconfirm --needed libglvnd mesa >/dev/null
cp "$STOCK/odm/lib64/camera/com.qti.tuned.yupei_ofilm_ov13b10_wide.bin" "$G/wide.bin"
cp "$STOCK/odm/lib64/camera/com.qti.tuned.yupei_aac_ov08d10_front.bin" "$G/front.bin"
python3 -I "$C/gentune.py" "$G/tune.h" "$G"
gcc -O2 -Wall -Wno-unused-function -I"$G" -I"$C/uapi" -o "$OUT/yupei-camerad" "$C/camerad.c" -lEGL -lGLESv2 -lm
rm -rf "$G"
echo "camera service: $OUT/yupei-camerad"
