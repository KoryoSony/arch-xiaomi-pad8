#!/usr/bin/env bash
# Packs $WORK/rootfs (rootfs/build-rootfs.sh) as a sparse ext4 image for the
# root partition: out/userdata.img, or out/arch.img for a dual-boot build
# (ROOT_PARTLABEL=arch), which also gets out/recovery.img so Linux can put
# itself back into a recovery slot that a HyperOS update overwrote.
# Needs root (run inside the --privileged build container).
set -euo pipefail
. "$(dirname "$0")/../config.sh"
ROOT_PARTLABEL=${ROOT_PARTLABEL:-userdata}
ROOTFS=$WORK/rootfs
[ -x "$ROOTFS/usr/lib/systemd/systemd" ] || { echo "build the rootfs first" >&2; exit 1; }
if [ "$ROOT_PARTLABEL" = arch ]; then
    [ -s "$OUT/recovery.img" ] || { echo "run tools/mkimages.sh first (recovery.img)" >&2; exit 1; }
    install -Dm600 "$OUT/recovery.img" "$ROOTFS/usr/lib/yupei/recovery.img"
fi
raw=$WORK/rootfs.img
rm -f "$raw"
mkfs.ext4 -F -L arch -d "$ROOTFS" "$raw" "$ROOTFS_IMAGE_SIZE"
img2simg "$raw" "$OUT/$ROOT_PARTLABEL.img"
rm -f "$raw"
echo "rootfs: $OUT/$ROOT_PARTLABEL.img (first login over USB: alarm/alarm, change it then; root is locked)"
