#!/usr/bin/env bash
# ./build.sh stock ROM.tgz|dir | kernel | kmi | rootfs | initramfs | images | pack | release | all ROM.tgz|dir | resume
# Run inside the build container (see Dockerfile).
set -euo pipefail
. "$(dirname "$0")/config.sh"

kmi() {
    KVER=$(cat "$OUT/kernel.release")
    python3 -I "$TOP/tools/check-kmi.py" "$OUT/Module.symvers" \
        "$WORK/kernel-stage/lib/modules/$KVER" "$STOCK/vendor_dlkm" "$STOCK/ramdisk"
}

components() {
    # REUSE=1: keep userspace components already in out/ (they do not depend
    # on the ROM or the kernel); the ROM's audio configs are always redone.
    have() { [ "${REUSE:-0}" = 1 ] && ls "$@" >/dev/null 2>&1; }
    have "$OUT/qbootctl" || "$TOP/qbootctl/build-qbootctl.sh"
    have "$OUT/pd-mapper" "$OUT/qrtr-lookup" || "$TOP/pd-mapper/build-pd-mapper.sh"
    "$TOP/tools/build-tools.sh"
    have "$OUT/fastrpc.tar.gz" || "$TOP/fastrpc/build-fastrpc.sh"
    have "$OUT/audioreach.tar.gz" || "$TOP/audioreach/build-audioreach.sh"
    "$TOP/audioreach/device-configs.sh"
    if [ "$DESKTOP" != none ]; then "$TOP/camera/build-camera.sh"; fi
    if [ "$DESKTOP" != none ] && [ "$DESKTOP" != sway ]; then
        mesa_ref=$(sed -n 's/^MESA_REF=\${MESA_REF:-\([0-9a-f]*\)}$/\1/p' "$TOP/mesa/build-mesa.sh")
        if [ "${REUSE:-0}" = 1 ] && [ -s "$OUT/mesa-yupei.tar.zst" ] &&
           [ -n "$mesa_ref" ] && grep -q "^mesa ${mesa_ref:0:7}" "$OUT/mesa-yupei.version" 2>/dev/null; then
            echo "reusing $OUT/mesa-yupei.tar.zst ($(cat "$OUT/mesa-yupei.version"))"
        else
            "$TOP/mesa/build-mesa.sh"
        fi
        have "$OUT"/ffmpeg-*.pkg.tar.* || "$TOP/ffmpeg/build-ffmpeg.sh"
    fi
    if [ "$DESKTOP" = gnome ]; then
        have "$OUT"/mutter-[0-9]*.pkg.tar.* || "$TOP/mutter/build-mutter.sh"
    fi
}

package_release() {
    local dir=$OUT/release
    if [ "${ROOT_PARTLABEL:-userdata}" != userdata ]; then
        # The installers flash userdata, which on a dual-boot tablet is
        # HyperOS's /data. Install a dual-boot build by hand (dualboot/PLAN.md):
        #   fastboot flash boot_a boot.img; fastboot flash init_boot_a init_boot.img
        #   fastboot flash $ROOT_PARTLABEL $ROOT_PARTLABEL.img
        echo "ROOT_PARTLABEL=$ROOT_PARTLABEL: no installer release; flash $OUT/$ROOT_PARTLABEL.img by hand" >&2
        return 0
    fi
    for f in boot.img init_boot.img userdata.img; do
        [ -s "$OUT/$f" ] || { echo "missing $OUT/$f" >&2; return 1; }
    done
    mkdir -p "$dir"
    rm -f "$dir"/userdata.part*.img "$dir"/SHA256SUMS
    cp "$OUT/boot.img" "$OUT/init_boot.img" "$dir/"
    cp "$TOP/installer/install-linux.sh" "$TOP/installer/Install-Mac.command" \
       "$TOP/installer/Install-Windows.bat" "$dir/"
    python3 -I "$TOP/tools/sparse-split.py" "$OUT/userdata.img" \
        "${PACKAGE_MAX_MB:-1024}" "$dir/userdata"
    (cd "$dir" && sha256sum boot.img init_boot.img userdata.part*.img > SHA256SUMS)
    echo "release files: $dir"
}

step=${1:?usage: $0 stock ROM.tgz|kernel|kmi|rootfs|initramfs|images|pack|release|all ROM.tgz|resume}
case $step in
    stock)     "$TOP/tools/extract-stock.sh" "${2:?fastboot ROM path}" ;;
    kernel)    "$TOP/kernel/build-kernel.sh" ;;
    kmi)       kmi ;;
    rootfs)    "$TOP/rootfs/build-rootfs.sh" ;;
    initramfs) "$TOP/initramfs/build-initramfs.sh" ;;
    images)    "$TOP/tools/mkimages.sh" ;;
    pack)      "$TOP/tools/pack-rootfs.sh" ;;
    release)   package_release ;;
    all)
        export DESKTOP=${DESKTOP:-gnome}
        "$TOP/tools/extract-stock.sh" "${2:?fastboot ROM path}"
        "$TOP/kernel/build-kernel.sh"
        kmi   # stops here if the stock vendor modules would not load
        components
        "$TOP/rootfs/build-rootfs.sh"
        "$TOP/initramfs/build-initramfs.sh"
        "$TOP/tools/mkimages.sh"
        "$TOP/tools/pack-rootfs.sh"
        package_release
        ;;
    resume)    # everything after "stock", e.g. after fixing a kernel build failure
        export DESKTOP=${DESKTOP:-gnome}
        "$TOP/kernel/build-kernel.sh"
        kmi
        components
        "$TOP/rootfs/build-rootfs.sh"
        "$TOP/initramfs/build-initramfs.sh"
        "$TOP/tools/mkimages.sh"
        "$TOP/tools/pack-rootfs.sh"
        package_release
        ;;
    userspace) # everything after the kernel (it is already in out/ and work/kernel-stage)
        export DESKTOP=${DESKTOP:-gnome}
        kmi
        components
        "$TOP/rootfs/build-rootfs.sh"
        "$TOP/initramfs/build-initramfs.sh"
        "$TOP/tools/mkimages.sh"
        "$TOP/tools/pack-rootfs.sh"
        package_release
        ;;
    *) echo "unknown step $step" >&2; exit 1 ;;
esac
