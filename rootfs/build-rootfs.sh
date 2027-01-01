#!/usr/bin/env bash
# Builds the Arch Linux ARM root filesystem image for the userdata partition.
# Needs root (run inside the --privileged build container).
#
#   DESKTOP=none   headless: SSH over USB / Wi-Fi
#   DESKTOP=sway   + sway with the pixman software renderer
#   DESKTOP=gnome  + GNOME with GDM (default), natively on the panel (patched
#                  mutter from mutter/build-mutter.sh, GPU via our Mesa)
#   DESKTOP=plasma + KDE Plasma on nested Wayland (experimental, never device-tested)
set -euo pipefail
. "$(dirname "$0")/../config.sh"

DESKTOP=${DESKTOP:-gnome}
ROOT_PARTLABEL=${ROOT_PARTLABEL:-userdata}
case $ROOT_PARTLABEL in
    userdata|arch) ;;
    *) echo "unsupported ROOT_PARTLABEL=$ROOT_PARTLABEL" >&2; exit 1 ;;
esac
ROOTFS=$WORK/rootfs
KVER=$(cat "$OUT/kernel.release")
KSTAGE=$WORK/kernel-stage/lib/modules/$KVER
[ -d "$KSTAGE" ] || { echo "build the kernel first" >&2; exit 1; }
[ -d "$STOCK/vendor_dlkm" ] || { echo "run tools/extract-stock.sh first" >&2; exit 1; }
[ "$(id -u)" = 0 ] || { echo "must run as root" >&2; exit 1; }
for f in qbootctl pd-mapper focus-pen thermal yupei-lid yupei-touchd yupei-input-boost yupei-powerkey yupei-bootlog yupei-led \
         fastrpc.tar.gz audioreach.tar.gz audioreach-yupei-configs.tar.gz; do
    [ -s "$OUT/$f" ] || { echo "missing required build artifact: $OUT/$f" >&2; exit 1; }
done
if [ "$DESKTOP" != none ] && [ "$DESKTOP" != sway ]; then
    [ -s "$OUT/mesa-yupei.tar.zst" ] || { echo "build Mesa first" >&2; exit 1; }
fi

# Let x86_64 hosts run aarch64 binaries in the chroot.
if [ "$(uname -m)" != aarch64 ] && [ ! -e /proc/sys/fs/binfmt_misc/qemu-aarch64 ]; then
    mountpoint -q /proc/sys/fs/binfmt_misc || mount -t binfmt_misc binfmt_misc /proc/sys/fs/binfmt_misc
    cut -d: -f2- /usr/lib/binfmt.d/qemu-aarch64-static.conf | sed 's/^/:/' > /proc/sys/fs/binfmt_misc/register
fi

# Reuse the checksum-verified tarball docker/build-image.sh already fetched.
tarball=$TOP/docker/alarm-base.tar.gz
if [ ! -f "$tarball" ]; then
    tarball=$WORK/$(basename "$ALARM_ROOTFS_URL")
    [ -f "$tarball" ] || curl -fL -o "$tarball" "$ALARM_ROOTFS_URL"
fi
rm -rf "$ROOTFS" && mkdir -p "$ROOTFS"
bsdtar -xpf "$tarball" -C "$ROOTFS"

# Overlay first: the chroot step enables units it ships.
# root owns the system, whoever owns the project folder (sudo refuses a sudoers.d of somebody else)
tar -C "$TOP/rootfs/overlay" --owner=0 --group=0 --numeric-owner -cf - . | tar -C "$ROOTFS" -xpf -
chmod 440 "$ROOTFS/etc/sudoers.d/10-wheel"
if [ "$ROOT_PARTLABEL" = arch ]; then
    sed -i 's@by-partlabel/userdata@by-partlabel/arch@' "$ROOTFS/etc/fstab"
fi
if [ "$DESKTOP" = plasma ]; then
    # GNOME-only greeter, shell and autostart configuration must not leak into it.
    rm -rf "$ROOTFS/etc/gdm" "$ROOTFS/etc/dconf" \
        "$ROOTFS/usr/share/gnome-shell" "$ROOTFS/usr/share/gdm" \
        "$ROOTFS/etc/systemd/system/gdm.service.d" \
        "$ROOTFS/etc/systemd/system/yupei-shell-overlays.service" \
        "$ROOTFS/etc/environment.d/50-yupei-glycin.conf" \
        "$ROOTFS/etc/environment.d/60-yupei-shell.conf" \
        "$ROOTFS/usr/lib/yupei/gnome-session" "$ROOTFS/usr/lib/yupei/shell-overlays" \
        "$ROOTFS/etc/xdg/autostart/yupei-refresh.desktop"
    sed -i '/^GLYCIN_DISABLE_SANDBOX=/d; /^G_RESOURCE_OVERLAYS=/d' "$ROOTFS/etc/environment"
fi
if [ "$DESKTOP" != plasma ]; then
    rm -f "$ROOTFS/etc/systemd/system/yupei-desktop.service.d/plasma.conf" \
          "$ROOTFS/etc/systemd/system/seatd.service.d/yupei.conf"
fi

packages=(busybox libbsd libyaml networkmanager openssh sudo vim htop python usbutils pciutils
          iw wireless-regdb bluez bluez-utils libinput evtest)
case $DESKTOP in
    none) ;;
    sway) packages+=(sway foot wofi seatd) ;;
    gnome) packages+=(gdm gnome-initial-setup rtkit gnome-shell gnome-session gnome-keyring gnome-control-center gnome-console
                      nautilus snapshot gst-plugin-pipewire gst-plugins-good xdg-desktop-portal-gnome gnome-text-editor gnome-backgrounds pipewire wireplumber fastfetch gst-plugins-base gst-libav
                      vulkan-tools mesa-utils glib2-devel python-gobject
                      adwaita-icon-theme noto-fonts noto-fonts-cjk noto-fonts-emoji iio-sensor-proxy libssc
                      evolution-data-server) ;;  # libecal: the shell calendar server (else retried every 10 s)
    plasma) packages+=(sway seatd foot plasma-desktop kwin breeze plasma-nm plasma-pa plasma-keyboard
                       konsole dolphin kscreen layer-shell-qt xdg-desktop-portal-kde
                       pipewire wireplumber rtkit fastfetch vulkan-tools mesa-utils) ;;
    *) echo "unknown DESKTOP=$DESKTOP" >&2; exit 1 ;;
esac

if [ "$DESKTOP" != none ] && [ "$DESKTOP" != sway ]; then
    mkdir -p "$ROOTFS/var/cache/yupei-pkgs"
    if [ "$DESKTOP" = gnome ]; then
        ls "$OUT"/mutter-[0-9]*.pkg.tar.* >/dev/null || { echo "build mutter first (mutter/build-mutter.sh)" >&2; exit 1; }
        cp "$(ls -t "$OUT"/mutter-[0-9]*.pkg.tar.* | head -1)" "$ROOTFS/var/cache/yupei-pkgs/"
    fi
    # FFmpeg with the V4L2 dma-buf/DRM PRIME patch (hardware video decoding)
    ls "$OUT"/ffmpeg-*.pkg.tar.* >/dev/null || { echo "build ffmpeg first (ffmpeg/build-ffmpeg.sh)" >&2; exit 1; }
    cp "$(ls -t "$OUT"/ffmpeg-*.pkg.tar.* | head -1)" "$ROOTFS/var/cache/yupei-pkgs/"
fi

arch-chroot "$ROOTFS" /bin/bash -euxc "
    # pacman's disk-space check and download sandbox cannot see real mounts
    # inside a container chroot; disable them for the build, restore after.
    cp /etc/pacman.conf /etc/pacman.conf.orig
    # Keep the overlay's os-release (Settings > About: 'Arch Linux ARM | by koryo').
    sed -i '/^\[options\]/a NoExtract = usr/lib/os-release' /etc/pacman.conf /etc/pacman.conf.orig
    sed -i -e 's/^CheckSpace/#CheckSpace/' -e '/^\[options\]/a DisableSandbox' /etc/pacman.conf
    pacman-key --init
    pacman-key --populate archlinuxarm
    pacman -Rdd --noconfirm linux-aarch64 || true
    pacman -Syu --noconfirm --needed ${packages[*]}
    echo xiaomi-pad8 > /etc/hostname
    # Generate common locales for the desktop and command line tools.
    for l in en_US en_GB de_DE es_ES fr_FR it_IT pt_BR pt_PT nl_NL pl_PL ru_RU uk_UA tr_TR \
             zh_CN zh_TW ja_JP ko_KR hy_AM ka_GE ar_EG hi_IN; do
        sed -i \"s/^#\\(\$l.UTF-8 UTF-8\\)/\\1/\" /etc/locale.gen
    done
    locale-gen
    echo LANG=en_US.UTF-8 > /etc/locale.conf
    # bubblewrap must not be setuid (see the yupei-bwrap-no-setuid hook).
    chmod u-s /usr/bin/bwrap 2>/dev/null || true
    passwd -l root   # sudo from wheel users instead; SSH as root needs a key
    # The well-known alarm/alarm login (USB SSH, first setup) must be changed
    # at the first login.
    passwd -e alarm
    # Arch's linux-firmware would own (and on every update overwrite) the
    # same qcom/qca paths as the stock vendor firmware copied in below.
    # Without it, installing it later stops with a file conflict instead.
    pacman -Rdd --noconfirm \$(pacman -Qq | grep '^linux-firmware') 2>/dev/null || true
    ln -sf /usr/share/zoneinfo/UTC /etc/localtime
    systemctl enable NetworkManager sshd systemd-networkd yupei-firmware yupei-usb-gadget yupei-usb-role yupei-cpuinfo yupei-touchd yupei-wifi yupei-boot-success yupei-battery-guard yupei-pd-mapper yupei-audiopd yupei-dsp yupei-power-tuning qcom-power-tune yupei-gpu-power yupei-background-clamp yupei-bluetooth bluetooth yupei-focus-pen yupei-sensorspd yupei-led yupei-led-boot yupei-led-fail yupei-thermal yupei-suspend-guard yupei-dualboot yupei-zram yupei-clock yupei-clock-save.timer
    # cp -a of the overlay leaves rules.d as the build user had it; polkitd wants root:polkitd 750
    if getent group polkitd >/dev/null && [ -d /etc/polkit-1/rules.d ]; then
        chown root:polkitd /etc/polkit-1/rules.d && chmod 750 /etc/polkit-1/rules.d
    fi
    if [ $DESKTOP = gnome ]; then
        # Our mutter (split scanout + 8 bpc for this panel), kept over updates.
        pacman -U --noconfirm /var/cache/yupei-pkgs/mutter-*.pkg.tar.* /var/cache/yupei-pkgs/ffmpeg-*.pkg.tar.*
        rm -f /var/cache/yupei-pkgs/mutter-*.pkg.tar.* /var/cache/yupei-pkgs/ffmpeg-*.pkg.tar.*
        sed -i 's/^#\\?IgnorePkg *=.*/IgnorePkg = mutter mutter-devkit ffmpeg/' /etc/pacman.conf /etc/pacman.conf.orig
        systemctl enable gdm yupei-display-quirks yupei-shell-overlays yupei-powerkey yupei-autosleep yupei-audio-idle yupei-lid
        systemctl set-default graphical.target
    elif [ $DESKTOP = plasma ]; then
        pacman -U --noconfirm /var/cache/yupei-pkgs/ffmpeg-*.pkg.tar.*
        rm -f /var/cache/yupei-pkgs/ffmpeg-*.pkg.tar.*
        sed -i 's/^#\?IgnorePkg *=.*/IgnorePkg = ffmpeg/' /etc/pacman.conf /etc/pacman.conf.orig
        usermod -aG seat,video,render,input alarm
        systemctl enable seatd yupei-desktop yupei-display-quirks
        systemctl set-default graphical.target
    fi
    if [ $DESKTOP = gnome ]; then
        /usr/lib/yupei/fast-wallpapers
        dconf update 2>/dev/null || true
    fi
    # Suspend (s2idle) is used: yupei-autosleep, system-sleep/yupei, and
    # yupei-suspend-guard turns it off again if a resume ever fails. No
    # hibernation (no swap, and the Android boot chain cannot resume one).
    systemctl mask hibernate.target hybrid-sleep.target suspend-then-hibernate.target serial-getty@hvc0.service
    # No /boot here (the kernel is in the Android boot image). The super partition can carry the ESP type GUID
    # (left from other OS experiments); gpt-auto then mounts it at /boot, the mount fails, and dbus-broker,
    # whose sandbox needs /boot, never starts: GDM hangs on a black screen.
    systemctl mask boot.automount boot.mount
    pacman -Scc --noconfirm
    mv /etc/pacman.conf.orig /etc/pacman.conf
    # The GKI kernel has no Landlock, so pacman's download sandbox always fails.
    sed -i '/^\\[options\\]/a DisableSandbox' /etc/pacman.conf
"



# GPU: Mesa with Turnip on KGSL + Zink (mesa/build-mesa.sh), if built.
[ -f "$OUT/mesa-yupei.tar.zst" ] && zstd -dc "$OUT/mesa-yupei.tar.zst" | tar -C "$ROOTFS" -xf -

# Qualcomm FastRPC userspace (fastrpc/build-fastrpc.sh): the ADSP audio PD listener.
[ -f "$OUT/fastrpc.tar.gz" ] && tar -C "$ROOTFS" -xzf "$OUT/fastrpc.tar.gz"
# AudioReach userspace + Xiaomi's audio configs (audioreach/*.sh): sound.
[ -f "$OUT/audioreach.tar.gz" ] && tar -C "$ROOTFS" -xzf "$OUT/audioreach.tar.gz" \
    --exclude=./usr/include --exclude='*.la' --exclude='*.a'
[ -f "$OUT/audioreach-yupei-configs.tar.gz" ] && tar -C "$ROOTFS" -xzf "$OUT/audioreach-yupei-configs.tar.gz"

# Sensor core (SSC) files the ADSP reads through yupei-sensorspd: algorithm
# modules (rfsa) and the sensor configs, from the stock vendor/odm images.
for d in vendor/lib/rfsa/adsp vendor/etc/sensors odm/etc/sensors; do
    mkdir -p "$ROOTFS/$d" && cp -a "$STOCK/$d/." "$ROOTFS/$d/"
done

# Qualcomm's power tuning script for this SoC (/usr/lib/yupei/power-tuning).
install -Dm644 "$STOCK/vendor/bin/init.kernel.post_boot-tuna_default_2_3_2_1.sh" \
    "$ROOTFS/usr/lib/yupei/vendor/init.kernel.post_boot-tuna_default_2_3_2_1.sh"

# On-device helpers (tools/build-tools.sh, qbootctl/build-qbootctl.sh), if built.
for t in yupei-camerad kmstest kmsatomic kmsprops thp-capture yupei-touchd yupei-input-boost yupei-powerkey yupei-bootlog yupei-led yupei-present yupei-present-gnome pd-mapper qrtr-lookup; do
    [ -f "$OUT/$t" ] && install -Dm755 "$OUT/$t" "$ROOTFS/usr/local/bin/$t"
done
# qbootctl: the real binary is private; /usr/local/bin/qbootctl (overlay) is a
# wrapper that only allows read-only queries and -m. "qbootctl -s b" once
# wrote the boot LUN into a state where the tablet no longer booted.
install -Dm755 "$OUT/qbootctl" "$ROOTFS/usr/lib/yupei/qbootctl.real"
# Pen, cover and temperature services (tools/helpers).
install -Dm755 "$OUT/focus-pen" "$OUT/thermal" -t "$ROOTFS/usr/lib/yupei"
install -Dm755 "$OUT/yupei-lid" "$ROOTFS/usr/local/bin/yupei-lid"
# Boot animation (tools/build-tools.sh encodes assets/bootanim.mp4).
# Without it the Arch logo is shown.
[ -s "$OUT/bootanim.yba" ] && install -Dm644 "$OUT/bootanim.yba" "$ROOTFS/usr/share/yupei/bootanim.yba"

# Kernel: our GKI modules + stock vendor modules (first stage and vendor_dlkm).
m=$ROOTFS/usr/lib/modules/$KVER
rm -rf "$m" && mkdir -p "$m/vendor" "$m/vendor_boot"
cp -a "$KSTAGE/." "$m/"
find "$STOCK/vendor_dlkm" -name '*.ko' -exec cp {} "$m/vendor/" \;
find "$STOCK/ramdisk/lib/modules" -name '*.ko' -exec cp {} "$m/vendor_boot/" \;
depmod -C "$ROOTFS/etc/depmod.d" -b "$ROOTFS/usr" "$KVER"

# Load vendor_dlkm modules in Android's order, minus its blocklist.
mkdir -p "$ROOTFS/etc/modules-load.d"
load=$(find "$STOCK/vendor_dlkm" -name modules.load | head -n1)
block=$(find "$STOCK/vendor_dlkm" -name modules.blocklist | head -n1)
{
    echo "# Generated from the stock vendor_dlkm modules.load"
    while read -r ko; do
        name=$(basename "$ko" .ko)
        [ -n "$block" ] && grep -qE "^blocklist +$name\$" "$block" && continue
        # Not on Linux: ufs_ffu = Xiaomi UFS firmware updater with the
        # firmware built in (26 MB of RAM); cifs = SMB client nobody mounts.
        # (Both unload cleanly. Do NOT add mi_game: its rmmod crashed the
        # kernel; not loading it at all is untested.)
        case $name in ufs_ffu|cifs) continue ;; esac
        echo "$name"
    done < "$load"
} > "$ROOTFS/etc/modules-load.d/yupei-vendor.conf"

# Vendor firmware (GPU, touch, audio, Wi-Fi config...). The firmware
# partitions (modem, dsp, bluetooth) are mounted at boot instead.
mkdir -p "$ROOTFS/usr/lib/firmware"
cp -a "$STOCK/vendor/firmware/." "$ROOTFS/usr/lib/firmware/"
# odm firmware: the touch controller keeps its firmware in RAM and the driver
# reloads novatek_nt36532_yupei_fw_*.bin from here on every display resume.
cp -a "$STOCK/odm/firmware/." "$ROOTFS/usr/lib/firmware/"
mkdir -p "$ROOTFS"/vendor/{firmware_mnt,dsp,bt_firmware,etc} "$ROOTFS/mnt/vendor/persist"
# Wi-Fi driver config: firmware/wlan/qca_cld/*/WCNSS_qcom_cfg.ini links here.
cp -a "$STOCK/vendor/etc/wifi" "$ROOTFS/vendor/etc/"

# Libraries unpacked above (FastRPC, AudioReach in /usr/local/lib): into the
# loader cache, or the DSP daemons fail to find them early in the first boot.
ldconfig -r "$ROOTFS"

# Every tablet makes its own id and SSH host keys at the first start.
: > "$ROOTFS/etc/machine-id"
rm -f "$ROOTFS"/var/lib/dbus/machine-id "$ROOTFS"/etc/ssh/ssh_host_*

# The image is packed by tools/pack-rootfs.sh, after tools/mkimages.sh: a
# dual-boot rootfs carries its own recovery.img (see /usr/lib/yupei/dualboot).
echo "rootfs tree ready: $ROOTFS (next: initramfs, images, then tools/pack-rootfs.sh)"
