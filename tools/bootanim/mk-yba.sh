#!/bin/sh
# Convert the Plymouth theme from ~/bootanim-yupei (PNG frames + positions in
# its .script) into bootanim.yba for yupei-bootlog.
# Usage: mk-yba.sh <theme dir> <out.yba>   (needs ffmpeg and a C compiler)
set -eu
THEME=$1 OUT=$2
SCRIPT=$(ls "$THEME"/*.script)
T=$(mktemp -d)
trap 'rm -rf "$T"' EXIT
cc -O2 -o "$T/yba-encode" "$(dirname "$0")/yba-encode.c"
n0=$(sed -n 's/^N0 = \([0-9]*\);/\1/p' "$SCRIPT")
n1=$(sed -n 's/^N1 = \([0-9]*\);/\1/p' "$SCRIPT")
: > "$T/frames.txt"
for part in 0 1; do
    n=$n0; [ $part = 1 ] && n=$n1
    i=0
    while [ $i -lt "$n" ]; do
        png="$THEME/part${part}_$i.png"
        x=$(sed -n "s/^part${part}_x\[$i\] = \([0-9]*\);.*/\1/p" "$SCRIPT")
        y=$(sed -n "s/^part${part}_x\[$i\] = [0-9]*; part${part}_y\[$i\] = \([0-9]*\);/\1/p" "$SCRIPT")
        wh=$(ffprobe -v error -select_streams v:0 -show_entries stream=width,height -of csv=p=0 "$png" | tr , ' ')
        ffmpeg -v error -y -i "$png" -f rawvideo -pix_fmt bgr0 "$T/f${part}_$i.raw"
        echo "$part $x $y $wh $T/f${part}_$i.raw" >> "$T/frames.txt"
        i=$((i + 1))
    done
done
fps=$(sed -n 's/.*@\([0-9]*\)fps.*/\1/p' "$SCRIPT" | head -n1)
"$T/yba-encode" 3200 2136 "${fps:-60}" "$OUT" < "$T/frames.txt"
