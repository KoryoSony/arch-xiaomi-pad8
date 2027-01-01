#!/system/bin/sh
# After every HyperOS boot: a system update rewrites the recovery partition
# of the slot it installs to, which held Linux. Put Linux back in both slots
# (only where the partition no longer holds a Linux image).
MODDIR=${0%/*}
IMG=$MODDIR/recovery.img
[ -s "$IMG" ] || exit 0
for s in _a _b; do
    dev=/dev/block/by-name/recovery$s
    [ -b "$dev" ] || continue
    if dd if="$dev" bs=1 skip=44 count=1536 2>/dev/null | grep -q yupei.dualboot; then
        continue
    fi
    dd if="$IMG" of="$dev" bs=1048576 2>/dev/null && log -t yupei-dualboot "Linux restored to recovery$s"
done
# Shortcut for a terminal (as root): boot-linux

# Linux also needs this slot's boot (our kernel, rdinit=/yupei-init) and
# init_boot (the /yupei-init dispatcher). A HyperOS update installs stock ones
# into the other slot and switches to it: Linux cannot start from there until
# dualboot/install.sh is run again for the new ROM (our kernel must match its
# vendor modules, so this is not repaired automatically). Say so once per boot.
slot=$(getprop ro.boot.slot_suffix)
boot=/dev/block/by-name/boot$slot
if [ -b "$boot" ] && ! dd if="$boot" bs=1 skip=44 count=1536 2>/dev/null | grep -q 'rdinit=/yupei-init'; then
    log -t yupei-dualboot "boot$slot holds no dual-boot kernel (HyperOS update?)"
    until [ "$(getprop sys.boot_completed)" = 1 ]; do sleep 5; done
    sleep 20
    cmd notification post -S bigtext -t "Arch Linux dual boot" yupei-dualboot \
        "A HyperOS update replaced the dual-boot kernel, so Linux cannot start from this slot. Connect a computer and run dualboot/install.sh again (with Linux rebuilt for the new HyperOS version). Turning off automatic HyperOS updates avoids this." \
        > /dev/null 2>&1
fi
