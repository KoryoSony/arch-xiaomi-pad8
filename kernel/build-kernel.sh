#!/usr/bin/env bash
# Builds the GKI kernel Image + GKI (system_dlkm) modules from Xiaomi's tree
# with the Linux-userspace fragment applied. Vendor modules are NOT rebuilt:
# parts of their source were never published (see docs/PORTING.md), so the
# stock prebuilts from the device firmware are used instead.
set -euo pipefail
. "$(dirname "$0")/../config.sh"

SRC=$WORK/kernel
KOUT=$WORK/kernel-out
mkdir -p "$WORK" "$OUT"

if [ ! -d "$SRC/.git" ]; then
    git clone --depth 1 --branch "$KERNEL_BRANCH" "$KERNEL_REPO" "$SRC"
fi

# Xiaomi's release points at directories that were not published. Replace the
# dangling symlinks / missing Kconfig with empty stubs so the tree configures.
# Nothing in gki_defconfig depends on them.
stub_dir() {
    local d=$SRC/$1
    grep -qs "source \"$1/Kconfig\"" "$(dirname "$d")/Kconfig" || return 0
    if [ -L "$d" ] && [ ! -e "$d" ]; then rm "$d"; fi
    mkdir -p "$d"
    [ -e "$d/Kconfig" ] || : > "$d/Kconfig"
    [ -e "$d/Makefile" ] || : > "$d/Makefile"
}
stub_dir drivers/misc/hwid
stub_dir drivers/power/supply/mca
for l in include/linux/mca arch/arm64/boot/dts/vendor Documentation/devicetree/bindings; do
    if [ -L "$SRC/$l" ] && [ ! -e "$SRC/$l" ]; then rm "$SRC/$l"; mkdir -p "$SRC/$l"; fi
done

# Our kernel patches (kernel/patches): Bluetooth on the WCN7750 over a plain
# UART attach. Applied once; skipped when already in the tree.
for p in "$TOP"/kernel/patches/*.patch; do
    if git -C "$SRC" apply --check "$p" 2>/dev/null; then
        git -C "$SRC" apply "$p"
    elif ! git -C "$SRC" apply --check -R "$p" 2>/dev/null; then
        echo "kernel patch does not apply: $p" >&2; exit 1
    fi
done

# Toolchain: Google's pinned clang on x86_64 hosts. Elsewhere there is no
# prebuilt, so use the distro's clang 20 (LLVM_DIR, set by the arm64 image);
# r510928 is clang 18, no longer packaged. CRCs do not depend on the compiler.
if [ "$(uname -m)" = x86_64 ] && [ "${USE_SYSTEM_CLANG:-0}" != 1 ]; then
    TC=$WORK/clang-$CLANG_VERSION
    if [ ! -x "$TC/bin/clang" ]; then
        mkdir -p "$TC"
        curl -fL "$CLANG_URL" | tar -xz -C "$TC"
    fi
    export PATH=$TC/bin:$PATH
elif [ -n "${LLVM_DIR:-}" ]; then
    export PATH=$LLVM_DIR:$PATH
fi
echo "using $(command -v clang): $(clang --version | head -1)"
# KMI: the stock GKI was built with clang 18, which lacks __counted_by, so
# the attribute was never part of the structs genksyms hashes. A newer clang
# turns it on (CONFIG_CC_HAS_COUNTED_BY) and changes the CRCs of every symbol
# whose types use it (e.g. struct icc_path: icc_set_bw, of_icc_get...), and
# the stock modules would not load. Keep it off, as with the stock compiler;
# it only adds bounds checking.
CT=$SRC/include/linux/compiler_types.h
if grep -q '^#ifdef CONFIG_CC_HAS_COUNTED_BY$' "$CT"; then
    sed -i 's|^#ifdef CONFIG_CC_HAS_COUNTED_BY$|#if 0 /* yupei: off as with the stock clang 18 build (KMI CRCs) */|' "$CT"
fi
grep -q 'yupei: off as with the stock clang 18' "$CT" || { echo "could not disable __counted_by in $CT" >&2; exit 1; }

# OpenSSL 4 removed the ENGINE API that this tree's certs/extract-cert and
# scripts/sign-file use; build them against the OpenSSL 3 compat package.
if [ -d /usr/lib/openssl-3/pkgconfig ]; then
    export PKG_CONFIG_PATH=/usr/lib/openssl-3/pkgconfig${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}
fi

# Host-only flags: glibc >= 2.42 makes strchr() const-correct, which libbpf
# (built for resolve_btfids) turns into an error; Linux >= 6.x uapi headers
# from the distro use __u128 in asm/sigcontext.h, which the 6.6 tree's own
# tools/include/linux/types.h does not define. Kernel objects are unaffected.
MAKE=(make -C "$SRC" O="$KOUT" ARCH=arm64 LOCALVERSION= LLVM=1 LLVM_IAS=1 -j"$(nproc)"
      HOSTCFLAGS="-Wno-error=incompatible-pointer-types-discards-qualifiers -D__u128=__uint128_t -D__s128=__int128_t")

"${MAKE[@]}" gki_defconfig
"$SRC/scripts/kconfig/merge_config.sh" -m -O "$KOUT" "$KOUT/.config" "$TOP/kernel/yupei-linux.fragment"
# Some Xiaomi downstream trees carry WALT in the kernel source while the
# matching GKI tag leaves it in vendor modules. Enable it only when present.
if grep -Rqs '^config SCHED_WALT$' "$SRC/kernel/sched"; then
    "$SRC/scripts/config" --file "$KOUT/.config" --module SCHED_WALT
fi
"${MAKE[@]}" olddefconfig

# merge_config silently drops options whose dependencies are unmet; fail instead.
while IFS= read -r line; do
    case $line in CONFIG_*=*) ;; *) continue ;; esac
    grep -qxF "$line" "$KOUT/.config" || { echo "fragment option not applied: $line" >&2; exit 1; }
done < "$TOP/kernel/yupei-linux.fragment"
if grep -Rqs '^config SCHED_WALT$' "$SRC/kernel/sched"; then
    grep -qE '^CONFIG_SCHED_WALT=(y|m)$' "$KOUT/.config" || {
        echo 'downstream WALT was not enabled' >&2; exit 1;
    }
fi

# Escape hatch if a newer compiler warns where clang 18 did not; warnings do
# not affect the KMI, which check-kmi.py verifies regardless.
if [ "${KERNEL_NO_WERROR:-0}" = 1 ]; then
    "$SRC/scripts/config" --file "$KOUT/.config" --disable WERROR
    "${MAKE[@]}" olddefconfig
fi

"${MAKE[@]}" Image modules

KVER=$(cat "$KOUT/include/config/kernel.release")
STAGE=$WORK/kernel-stage
rm -rf "$STAGE"
"${MAKE[@]}" INSTALL_MOD_PATH="$STAGE" INSTALL_MOD_STRIP=1 modules_install
# v4l2loopback: the cameras as ordinary V4L2 devices (filled by camera/camerad.c)
LB=$WORK/v4l2loopback
[ -d "$LB/.git" ] || git clone --depth 1 --branch "$V4L2LOOPBACK_TAG" "$V4L2LOOPBACK_REPO" "$LB"
"${MAKE[@]}" M="$LB" modules
mkdir -p "$STAGE/lib/modules/$KVER/updates"
llvm-strip --strip-debug -o "$STAGE/lib/modules/$KVER/updates/v4l2loopback.ko" "$LB/v4l2loopback.ko"
rm -f "$STAGE/lib/modules/$KVER/build" "$STAGE/lib/modules/$KVER/source"

cp "$KOUT/arch/arm64/boot/Image" "$OUT/Image"
cp "$KOUT/Module.symvers" "$OUT/Module.symvers"
cp "$KOUT/.config" "$OUT/kernel.config"
echo "$KVER" > "$OUT/kernel.release"
# LOW_DISK=1: drop the object tree (~4 GB); everything later steps need was
# copied out above (a rebuild then starts from scratch).
if [ "${LOW_DISK:-0}" = 1 ]; then rm -rf "$KOUT"; fi
echo "kernel $KVER built: $OUT/Image"
