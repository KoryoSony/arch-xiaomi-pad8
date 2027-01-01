#!/usr/bin/env bash
# Removes the dual boot: deletes the "arch" partition, gives its space back to
# userdata and puts the stock recovery into both slots. ERASES HyperOS data
# (userdata is reformatted) and of course Linux. Tablet in fastboot mode.
#   dualboot/uninstall.sh            env: TWRP=path/to/twrp.img
set -euo pipefail
cd "$(dirname "$0")/.."
. ./config.sh
TWRP=${TWRP:-$HOME/Downloads/XiaomiPad8-yupei-twrp-3.7.1-A16.img}
die() { printf '\n!! %s\n' "$*" >&2; exit 1; }
var() { fastboot getvar "$1" 2>&1 | sed -n "s/^$1: *//p" | head -n1; }
wait_fastboot() { for i in $(seq 1 120); do fastboot devices | grep -q fastboot && return 0; sleep 1; done; die "no fastboot device"; }
wait_recovery() { for i in $(seq 1 180); do adb devices | grep -qw recovery && return 0; sleep 1; done; die "TWRP not reachable over adb"; }

[ -s "$STOCK_IMG/recovery.img" ] || die "missing $STOCK_IMG/recovery.img (tools/extract-stock.sh)"
[ -s "$TWRP" ] || die "TWRP image not found: $TWRP"
wait_fastboot
[ "$(var product)" = "$DEVICE" ] && [ "$(var unlocked)" = yes ] || die "not an unlocked $DEVICE"
slot=$(var current-slot)
read -r -p "Remove Linux and ERASE HyperOS data? Type ERASE: " ok
[ "$ok" = ERASE ] || die "aborted"

if [ -n "$(var partition-size:arch | grep -E '^0x' || true)" ]; then
    fastboot flash "recovery_$slot" "$TWRP"
    fastboot reboot recovery
    wait_recovery; sleep 5
    script=$(mktemp)
    cat > "$script" <<'S'
set -e
D=/dev/block/sda
sgdisk --info=35 $D | grep -q "Partition name: 'arch'" || { echo "partition 35 is not arch"; exit 1; }
info=$(sgdisk --info=34 $D)
echo "$info" | grep -q "Partition name: 'userdata'" || { echo "partition 34 is not userdata"; exit 1; }
type=$(echo "$info" | sed -n 's/^Partition GUID code: \([0-9A-Fa-f-]*\).*/\1/p')
uniq=$(echo "$info" | sed -n 's/^Partition unique GUID: \([0-9A-Fa-f-]*\).*/\1/p')
start=$(echo "$info" | sed -n 's/^First sector: \([0-9]*\).*/\1/p')
umount /data/media /sdcard /data 2>/dev/null || true
sgdisk --delete=35 --delete=34 --new=34:$start:0 --typecode=34:$type --partition-guid=34:$uniq --change-name=34:userdata $D
sgdisk --verify $D
sync
echo UNPARTITION-OK
S
    adb push "$script" /tmp/yupei-unpart.sh >/dev/null; rm -f "$script"
    adb shell sh /tmp/yupei-unpart.sh | tee /dev/stderr | grep -q UNPARTITION-OK || die "sgdisk failed (see above)"
    adb reboot bootloader
    wait_fastboot
fi
fastboot erase userdata
fastboot erase metadata
fastboot flash recovery_a "$STOCK_IMG/recovery.img"
fastboot flash recovery_b "$STOCK_IMG/recovery.img"
fastboot flash "boot_$slot" "$STOCK_IMG/boot.img"
fastboot flash "init_boot_$slot" "$STOCK_IMG/init_boot.img"
fastboot reboot
echo "Linux removed; HyperOS starts fresh with the whole storage."
