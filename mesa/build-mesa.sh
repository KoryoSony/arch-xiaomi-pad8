#!/usr/bin/env bash
# Builds Mesa with Turnip (Vulkan) on Qualcomm's KGSL kernel driver and Zink
# (OpenGL over Vulkan) into /opt/mesa-yupei, packed as out/mesa-yupei.tar.zst.
# msm is built too: with kgsl alone Mesa drops DRM support, and GBM needs it.
# glvnd: EGL is installed as a vendor library (libEGL_mesa.so.0) behind the
# system's glvnd libEGL/libGL. Without it, programs that use desktop GL through
# glvnd's libGL (Firefox) got no GL at all next to our standalone libEGL:
# its contexts failed their init checks and WebRender fell back to software.
# Run inside the arm64 build container.
set -euo pipefail
. "$(dirname "$0")/../config.sh"
# Pinned: the commit the device-tested build used (out/mesa-yupei.version).
# Override with MESA_REF=<full commit sha> after testing a newer one.
MESA_REF=${MESA_REF:-b61ae0073c1846094d4e35ea080be96bdb4a5fde}
SRC=$WORK/mesa
PREFIX=/opt/mesa-yupei
pacman -S --noconfirm --needed meson ninja python-mako python-packaging python-yaml \
    glslang libdrm wayland wayland-protocols libelf zstd expat bison flex \
    libx11 libxext libxfixes libxshmfence libxxf86vm libxrandr spirv-tools \
    python-ply libglvnd >/dev/null
if [ "$(git -C "$SRC" rev-parse HEAD 2>/dev/null)" != "$MESA_REF" ]; then
    rm -rf "$SRC" && mkdir -p "$SRC"
    git -C "$SRC" init -q
    git -C "$SRC" fetch -q --depth 1 https://gitlab.freedesktop.org/mesa/mesa.git "$MESA_REF"
    git -C "$SRC" checkout -q FETCH_HEAD
fi
python3 -I "$TOP/mesa/0001-freedreno-add-Adreno-825.patch.py" "$SRC/src/freedreno/common/freedreno_devices.py"
meson setup --wipe "$WORK/mesa-build" "$SRC" \
    --prefix="$PREFIX" --libdir=lib --buildtype=release \
    -Dplatforms=wayland -Dglx=disabled -Dglvnd=enabled -Degl=enabled -Dgbm=enabled -Dgles1=disabled \
    -Dgallium-drivers=zink -Dvulkan-drivers=freedreno -Dfreedreno-kmds=msm,kgsl \
    -Dllvm=disabled -Dvalgrind=disabled -Dlibunwind=disabled -Dbuild-tests=false \
    -Dvideo-codecs= -Dtools=
ninja -C "$WORK/mesa-build"
rm -rf "$WORK/mesa-dest"
DESTDIR="$WORK/mesa-dest" ninja -C "$WORK/mesa-build" install
tar -C "$WORK/mesa-dest" -cf - opt | zstd -q -f -o "$OUT/mesa-yupei.tar.zst"
git -C "$SRC" log -1 --format='mesa %h %cd' > "$OUT/mesa-yupei.version"
if [ "${LOW_DISK:-0}" = 1 ]; then rm -rf "$WORK/mesa-build" "$WORK/mesa-dest"; fi
echo "mesa: $OUT/mesa-yupei.tar.zst ($(cat "$OUT/mesa-yupei.version"))"
