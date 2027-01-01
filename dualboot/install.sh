#!/usr/bin/env bash
# Dual boot installer: HyperOS + Arch Linux on one Xiaomi Pad 8 (yupei).
#
#   boot_X      our kernel for both systems (out/boot-dualboot.img)
#   init_boot_X HyperOS's (Magisk) init_boot + the /yupei-init dispatcher
#               (out/init_boot-dualboot.img)
#   Linux       first-stage ramdisk in recovery_a AND recovery_b (out/recovery.img)
#             root file system on its own GPT partition "arch" (out/arch.img)
#   storage   userdata is shrunk to USERDATA_GIB (default 44) and "arch" takes
#             the rest: THE FIRST INSTALL ERASES ALL HYPEROS DATA (HyperOS
#             starts fresh); later runs only replace Linux
#
# Switching: a normal boot starts HyperOS; "reboot recovery" starts Linux:
#   from HyperOS  Power + Volume Up while switching on, "adb reboot recovery",
#                 or the Magisk/KernelSU module's Action button (rooted)
#   from Linux    every restart comes back to Linux; quick settings
#                 "Restart to HyperOS" (or /usr/lib/yupei/reboot-android)
#
# Steps (each is skipped when already done, so the script can be re-run):
#   1. checks: a yupei, unlocked, in fastboot; images present
#   2. repartition, only if there is no "arch" partition yet: TWRP goes into
#      the active slot's recovery, sgdisk in TWRP shrinks userdata (number 34,
#      same start, same type and unique GUID) and adds "arch" (35) after it
#   3. fastboot: after repartitioning, erase userdata + metadata (HyperOS
#      formats them on its next boot); flash arch, flash Linux into
#      recovery_a and recovery_b. A re-run (arch exists) keeps HyperOS data.
#   4. reboot into HyperOS
#
# usage: dualboot/install.sh [--yes] [--partition-only]
#        (run from the repo, tablet in fastboot). --partition-only does steps
#        1-2 and the userdata erase, without the Linux images (e.g. while
#        they are still building); run it again without the flag afterwards.
# env:   TWRP=path/to/twrp.img  USERDATA_GIB=44
set -euo pipefail
cd "$(dirname "$0")/.."
. ./config.sh

TWRP=${TWRP:-$HOME/Downloads/XiaomiPad8-yupei-twrp-3.7.1-A16.img}
USERDATA_GIB=${USERDATA_GIB:-44}
# Stock LUN 0 layout (OS4 gpt_both0.bin, 4096-byte sectors): userdata is
# partition 34 and starts at 3649024; it grows to the end of the disk.
USERDATA_NUM=34
USERDATA_START=3649024
ARCH_NUM=35

say()  { printf '\n\033[1;36m== %s\033[0m\n' "$*"; }
die()  { printf '\n\033[1;31m!! %s\033[0m\n' "$*" >&2; exit 1; }
var()  { fastboot getvar "$1" 2>&1 | sed -n "s/^$1: *//p" | head -n1; }
wait_fastboot() {
    local i
    for i in $(seq 1 120); do fastboot devices 2>/dev/null | grep -q fastboot && return 0; sleep 1; done
    die "the tablet did not come back in fastboot mode"
}
wait_recovery() {
    local i
    for i in $(seq 1 180); do adb devices 2>/dev/null | grep -qw recovery && return 0; sleep 1; done
    die "TWRP did not come up over adb (is the cable in? does TWRP show its main screen?)"
}

# TWRP in a recovery boot: the bootloader appends init_boot's ramdisk after
# the recovery ramdisk, and HyperOS's stock /init then boots HyperOS instead
# of TWRP. So init_boot is blanked while TWRP runs and restored right after.
BLANK=$(mktemp "${TMPDIR:-/tmp}/yupei-blank.XXXXXX")
head -c 4096 /dev/zero > "$BLANK"
init_boot_blank=0
restore_init_boot() {
    [ $init_boot_blank = 1 ] || return 0
    # Magisk-rooted HyperOS: put the patched init_boot back, not the stock one.
    local ib=$STOCK_IMG/init_boot.img
    [ -s "$OUT/init_boot-magisk.img" ] && ib=$OUT/init_boot-magisk.img
    [ -s "$OUT/init_boot-dualboot.img" ] && ib=$OUT/init_boot-dualboot.img
    fastboot flash "init_boot_$slot" "$ib" && init_boot_blank=0
}
on_exit() {
    rm -f "$BLANK"
    if [ $init_boot_blank = 1 ]; then
        printf '\n!! init_boot_%s is still blanked: HyperOS will not start until you run\n   fastboot flash init_boot_%s %s\n' "$slot" "$slot" "$STOCK_IMG/init_boot.img" >&2
    fi
}
trap on_exit EXIT
start_twrp() {
    [ -s "$TWRP" ] || die "TWRP image not found: $TWRP (set TWRP=...)"
    fastboot flash "recovery_$slot" "$TWRP"
    init_boot_blank=1
    fastboot flash "init_boot_$slot" "$BLANK"
    fastboot reboot recovery
    wait_recovery
    sleep 5
}

# ------------------------------------------------------------------ 1. checks
YES=0 PARTONLY=0
for a in "$@"; do
    case $a in --yes) YES=1 ;; --partition-only) PARTONLY=1 ;; *) die "unknown option $a" ;; esac
done
if [ $PARTONLY = 0 ]; then
    for f in "$OUT/recovery.img" "$OUT/arch.img" "$OUT/boot-dualboot.img" "$OUT/init_boot-dualboot.img"; do
        [ -s "$f" ] || die "missing $f: build with ROOT_PARTLABEL=arch ./build.sh all ... first"
    done
fi
command -v fastboot >/dev/null && command -v adb >/dev/null || die "needs fastboot and adb (Android platform-tools)"
[ -s "$STOCK_IMG/init_boot.img" ] ||
    die "missing $STOCK_IMG/init_boot.img (tools/extract-stock.sh): needed to restore HyperOS after TWRP"
say "Waiting for the tablet in fastboot mode (Power + Volume Down, USB cable)"
wait_fastboot
[ "$(var product)" = "$DEVICE" ] || die "connected device is '$(var product)', not $DEVICE; nothing changed"
[ "$(var unlocked)" = yes ] || die "bootloader is locked; nothing changed"
slot=$(var current-slot)
case $slot in a|b) ;; *) die "unknown current slot '$slot'" ;; esac
echo "yupei, unlocked, active slot $slot"

have_arch=0
[ -n "$(var partition-size:arch | grep -E '^0x[0-9a-fA-F]+$' || true)" ] && have_arch=1

if [ $YES = 0 ]; then
    cat <<MSG

This will:
$( [ $have_arch = 0 ] && printf '%s\n' "  - shrink HyperOS userdata to ${USERDATA_GIB} GiB and create the Linux partition 'arch'" "  - ERASE ALL HYPEROS DATA (apps, photos, settings); HyperOS itself stays" )
  - write Linux to 'arch' (replacing any Linux there), recovery_a and recovery_b
MSG
    read -r -p "Type ERASE to continue: " ok
    [ "$ok" = ERASE ] || die "aborted; nothing changed"
fi

# ------------------------------------------------------------ 2. repartition
if [ $have_arch = 0 ]; then
    say "Starting TWRP from recovery_$slot (only for repartitioning)"
    start_twrp
    end=$(( USERDATA_START + USERDATA_GIB * 262144 - 1 ))   # 262144 4K sectors per GiB
    say "Repartitioning in TWRP: userdata ${USERDATA_START}..${end}, arch $((end + 1))..end"
    script=$(mktemp "${TMPDIR:-/tmp}/yupei-part.XXXXXX")
    cat > "$script" <<EOF
set -e
D=/dev/block/sda
command -v sgdisk >/dev/null || { echo "no sgdisk in this TWRP"; exit 1; }
info=\$(sgdisk --info=$USERDATA_NUM \$D)
echo "\$info" | grep -q "Partition name: 'userdata'" || { echo "partition $USERDATA_NUM is not userdata"; exit 1; }
echo "\$info" | grep -q "First sector: $USERDATA_START " || { echo "userdata does not start at $USERDATA_START"; exit 1; }
if sgdisk --info=$ARCH_NUM \$D | grep -q 'Partition name'; then echo "partition $ARCH_NUM already exists"; exit 1; fi
type=\$(echo "\$info" | sed -n 's/^Partition GUID code: \([0-9A-Fa-f-]*\).*/\1/p')
uniq=\$(echo "\$info" | sed -n 's/^Partition unique GUID: \([0-9A-Fa-f-]*\).*/\1/p')
last=\$(echo "\$info" | sed -n 's/^Last sector: \([0-9]*\).*/\1/p')
[ "\$last" -gt $((end + 262144)) ] || { echo "disk too small for a ${USERDATA_GIB} GiB userdata plus Linux"; exit 1; }
umount /data/media /sdcard /data 2>/dev/null || true
# Long options only: this TWRP's sgdisk rejects the short ones.
sgdisk --delete=$USERDATA_NUM \
       --new=$USERDATA_NUM:$USERDATA_START:$end --typecode=$USERDATA_NUM:\$type --partition-guid=$USERDATA_NUM:\$uniq --change-name=$USERDATA_NUM:userdata \
       --new=$ARCH_NUM:$((end + 1)):0 --typecode=$ARCH_NUM:8300 --change-name=$ARCH_NUM:arch \$D
sgdisk --verify \$D
sgdisk --print \$D | tail -4
sync
echo REPARTITION-OK
EOF
    adb push "$script" /tmp/yupei-part.sh >/dev/null
    rm -f "$script"
    adb shell sh /tmp/yupei-part.sh | tee /dev/stderr | grep -q REPARTITION-OK ||
        die "repartitioning failed (see above); the tablet is in TWRP, the partition table is unchanged unless sgdisk said otherwise"
    adb reboot bootloader
    wait_fastboot
    restore_init_boot
    [ -n "$(var partition-size:arch | grep -E '^0x' || true)" ] ||
        die "the bootloader does not see the new 'arch' partition; the tablet is in fastboot, nothing else changed"
fi

# ------------------------------------------------------------- 3. flash
if [ $have_arch = 0 ]; then
    # userdata just changed size: HyperOS must format it fresh.
    say "Erasing HyperOS userdata and metadata (HyperOS formats them on its next start)"
    fastboot erase userdata
    fastboot erase metadata
fi

if [ $PARTONLY = 1 ]; then
    say "Partitioned. HyperOS data erased. Linux images not written yet: run dualboot/install.sh when the build is done."
    echo "The tablet stays in fastboot mode."
    exit 0
fi

say "Writing the Linux root file system to 'arch' (a few minutes)"
if ! fastboot flash arch "$OUT/arch.img"; then
    # Some bootloaders refuse partitions they don't know: write it from TWRP.
    say "fastboot refused 'arch'; writing it from TWRP instead"
    start_twrp
    raw=$(mktemp "${TMPDIR:-/tmp}/arch-raw.XXXXXX")
    simg2img "$OUT/arch.img" "$raw"
    adb exec-in "dd of=/dev/block/by-name/arch bs=4194304" < "$raw"
    rm -f "$raw"
    adb shell sync
    adb reboot bootloader
    wait_fastboot
    restore_init_boot
fi

say "Writing the shared kernel and the boot switch to slot $slot, Linux to recovery_a and recovery_b"
# The bootloader takes kernel + command line from boot_X even for recovery
# boots, so both systems run our kernel; init_boot's /yupei-init picks HyperOS
# (normal boot) or Linux (recovery boot). See dualboot/PLAN.md.
fastboot flash "boot_$slot" "$OUT/boot-dualboot.img"
fastboot flash "init_boot_$slot" "$OUT/init_boot-dualboot.img"
init_boot_blank=0
fastboot flash recovery_a "$OUT/recovery.img"
fastboot flash recovery_b "$OUT/recovery.img"

# ------------------------------------------------------------- 4. done
say "Starting HyperOS (first start: setup, takes a few minutes)"
fastboot reboot
cat <<MSG

Done.
  HyperOS: normal start.
  Linux:   from HyperOS "adb reboot recovery", or switch the tablet on with
           Power + Volume Up. In Linux, every restart stays in Linux;
           quick settings > "Restart to HyperOS" goes back.
  Rooted HyperOS: install out/yupei-dualboot-module.zip in Magisk/KernelSU
           for an Action button and automatic repair after HyperOS updates.
  First Linux login over USB: ssh alarm@172.16.42.1 (password alarm, must be changed).
MSG
