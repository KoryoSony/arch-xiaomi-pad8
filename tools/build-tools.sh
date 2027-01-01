#!/usr/bin/env bash
# Builds the on-device helpers into out/: kmstest, kmsatomic, kmsprops,
# yupei-bootlog and yupei-led (static), yupei-present (sway) and
# yupei-present-gnome.
# Run inside the build container after the kernel build (needs its font file).
set -euo pipefail
. "$(dirname "$0")/../config.sh"
pacman -S --noconfirm --needed wayland wlr-protocols libdrm glib2 glib2-devel libpipewire pkgconf librsvg ffmpeg systemd-libs >/dev/null
T=$TOP/tools G=$(mktemp -d)
python3 -I "$T/gen-font.py" "$WORK/kernel/lib/fonts/font_8x16.c" "$G/font8x16.h"
# Boot splash logo: the official Arch Linux logo (filesystem package).
rsvg-convert -w 1100 /usr/share/pixmaps/archlinux-logo-text-dark.svg -o "$G/logo.png"
python3 -I "$T/gen-logo.py" "$G/logo.png" "$G/logo.h"
X=$(find /usr/share/wlr-protocols -name wlr-screencopy-unstable-v1.xml)
wayland-scanner client-header "$X" "$G/wlr-screencopy-unstable-v1-client-protocol.h"
wayland-scanner private-code "$X" "$G/wlr-screencopy-protocol.c"
for t in kmstest kmsatomic kmsprops thp-capture; do gcc -O2 -Wall -static -o "$OUT/$t" "$T/$t.c"; done
gcc -O2 -Wall -static -o "$OUT/yupei-touchd" "$T/yupei-touchd.c" -lm
gcc -O2 -Wall -static -o "$OUT/yupei-input-boost" "$T/yupei-input-boost.c"
gcc -O2 -Wall -static -o "$OUT/yupei-powerkey" "$T/yupei-powerkey.c"
gcc -O2 -Wall -static -s -o "$OUT/yupei-dispatch" "$T/yupei-dispatch.c"
gcc -O2 -Wall -static -I"$G" -o "$OUT/yupei-bootlog" "$T/yupei-bootlog.c" -lm
gcc -O2 -Wall -static -o "$OUT/yupei-led" "$T/yupei-led.c" -lm
gcc -O2 -Wall -I"$G" -o "$OUT/yupei-present" "$T/yupei-present.c" "$G/wlr-screencopy-protocol.c" -lwayland-client
gcc -O2 -Wall -o "$OUT/yupei-present-gnome" "$T/yupei-present-gnome.c" \
    $(pkg-config --cflags --libs gio-2.0 libpipewire-0.3) -lpthread
rm -rf "$G"
# Pen, cover and temperature services.
make -C "$T/helpers" clean focus-pen yupei-lid thermal
install -m755 "$T/helpers/focus-pen" "$T/helpers/yupei-lid" "$T/helpers/thermal" "$OUT/"
make -C "$T/helpers" clean
# Boot animation shown by yupei-bootlog (assets/bootanim.mp4, 3200x2136), if
# you put one there; otherwise it draws the Arch logo.
if [ -f "$TOP/assets/bootanim.mp4" ] && [ ! "$OUT/bootanim.yba" -nt "$TOP/assets/bootanim.mp4" ]; then
    # 0-5 s once (Mi logo, wordmark fades in); then only the shadow stripe
    # keeps sweeping over the wordmark until the login screen is up: frames
    # 300-434 are one sweep (it starts at 315 and again at 450, period 135)
    # and 435 matches 300, so the repeat is seamless. Fade-out dropped.
    LOOP_FROM=300 LOOP_TO=435 "$T/bootanim/mk-yba-video.sh" "$TOP/assets/bootanim.mp4" "$OUT/bootanim.yba"
fi
echo "tools built in $OUT"
