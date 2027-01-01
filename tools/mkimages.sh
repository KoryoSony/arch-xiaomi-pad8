#!/usr/bin/env bash
# Packs boot.img (our kernel) and init_boot.img (our ramdisk) as header v4
# images, reusing the stock OS version / patch level. vendor_boot, dtbo and
# vbmeta stay stock: they carry the device tree and first-stage modules.
set -euo pipefail
. "$(dirname "$0")/../config.sh"

arg() { { grep -o -- "--$1 [^ ]*" "$STOCK/boot.args" || true; } | head -n1 | cut -d' ' -f2 | tr -d "'"; }
hdr=$(arg header_version); osv=$(arg os_version); ospl=$(arg os_patch_level)
[ "$hdr" = 4 ] || { echo "stock boot.img is header v$hdr; this script only handles v4" >&2; exit 1; }
# Xiaomi leaves these unset (0) in boot.img; only pass what the stock image has.
ver=()
[ -n "$osv" ] && ver+=(--os_version "$osv")
[ -n "$ospl" ] && ver+=(--os_patch_level "$ospl")

# Appended to the vendor_boot cmdline by the bootloader.
CMDLINE="firmware_class.path=/vendor/firmware_mnt/image mem_sleep_default=s2idle printk.devkmsg=on loglevel=7 ${EXTRA_CMDLINE:-}"
# Dual boot (dualboot/PLAN.md): the root file system is on its own "arch"
# partition; the initramfs only looks there with this argument.
[ "${ROOT_PARTLABEL:-userdata}" = arch ] && CMDLINE="yupei.root=arch $CMDLINE"

mkbootimg --header_version 4 "${ver[@]}" \
    --kernel "$OUT/Image" --cmdline "$CMDLINE" -o "$OUT/boot.img"
mkbootimg --header_version 4 "${ver[@]}" \
    --ramdisk "$OUT/initramfs.cpio.lz4" -o "$OUT/init_boot.img"

# Kernel + ramdisk in one image for "./flash.sh --test" (fastboot boot, RAM only).
# yupei.debug brings up the USB telnet shell and waits before switching root.
mkbootimg --header_version 4 "${ver[@]}" \
    --kernel "$OUT/Image" --ramdisk "$OUT/initramfs.cpio.lz4" \
    --cmdline "yupei.debug $CMDLINE" -o "$OUT/boot-test.img"

# Dual boot (dualboot/PLAN.md). This bootloader boots no kernel from
# recovery: kernel and command line always come from boot_X. So
#   boot-dualboot.img       our kernel, rdinit=/yupei-init (HyperOS runs on it too)
#   init_boot-dualboot.img  HyperOS's init_boot (Magisk-patched if out/
#                           init_boot-magisk.img exists) + /yupei-init, which
#                           starts /init, or Linux when the recovery ramdisk is there
#   recovery.img            Linux first-stage ramdisk only (+ first-stage modules)
DB_CMDLINE="rdinit=/yupei-init firmware_class.path=/vendor/firmware_mnt/image mem_sleep_default=s2idle printk.devkmsg=on ${EXTRA_CMDLINE:-}"
mkbootimg --header_version 4 "${ver[@]}" --kernel "$OUT/Image" --cmdline "$DB_CMDLINE" -o "$OUT/boot-dualboot.img"
# "yupei.dualboot" in the (unused) recovery command line marks a Linux image.
mkbootimg --header_version 4 "${ver[@]}" --ramdisk "$OUT/initramfs-recovery.cpio.lz4" \
    --cmdline "yupei.dualboot" -o "$OUT/recovery.img"
ib=$STOCK_IMG/init_boot.img
[ -s "$OUT/init_boot-magisk.img" ] && ib=$OUT/init_boot-magisk.img
T=$(mktemp -d)
unpack_bootimg --boot_img "$ib" --out "$T/u" >/dev/null
mkdir -p "$T/d" && install -m750 "$OUT/yupei-dispatch" "$T/d/yupei-init"
# /yupei-init must be inside HyperOS's archive itself: a second archive
# appended after it (compressed or not) is not unpacked on this tablet, and
# the kernel then finds no /yupei-init. Unpack, add, repack (as root, so
# owners and modes are kept).
mkdir -p "$T/r"
lz4 -dc "$T/u/ramdisk" | (cd "$T/r" && cpio -idm --quiet --no-absolute-filenames)
install -m750 "$OUT/yupei-dispatch" "$T/r/yupei-init"
(cd "$T/r" && find . -mindepth 1 | sed 's|^\./||' | LC_ALL=C sort | cpio -o -H newc --quiet) |
    lz4 -l -12 --favor-decSpeed -f - "$T/ramdisk"
mkbootimg --header_version 4 "${ver[@]}" --ramdisk "$T/ramdisk" -o "$OUT/init_boot-dualboot.img"
rm -rf "$T"
echo "dual boot: boot-dualboot.img, init_boot-dualboot.img (from ${ib##*/}), recovery.img"

for i in boot init_boot; do
    stock=$(stat -c %s "$STOCK_IMG/$i.img")
    ours=$(stat -c %s "$OUT/$i.img")
    [ "$ours" -le "$stock" ] || { echo "$i.img ($ours bytes) is larger than the stock partition image ($stock)" >&2; exit 1; }
done
echo "images: $OUT/boot.img $OUT/init_boot.img (os ${osv:-unset}, patch ${ospl:-unset})"
