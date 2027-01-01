#!/bin/sh
# Encode a full-screen boot video (3200x2136, e.g. assets/bootanim.mp4) into
# bootanim.yba for yupei-bootlog. Frames before LOOP_FROM play once, then
# LOOP_FROM..LOOP_TO-1 repeat until the login screen takes over the display
# (the video's own ending, a fade to black, is dropped). Without LOOP_* the
# whole video plays once and its last frame stays up.
# Usage: [LOOP_FROM=n LOOP_TO=m] mk-yba-video.sh <video> <out.yba>
set -eu
IN=$1 OUT=$2
T=$(mktemp -d)
trap 'rm -rf "$T"' EXIT
cc -O2 -o "$T/yba-encode" "$(dirname "$0")/yba-encode.c"
wh=$(ffprobe -v error -select_streams v:0 -show_entries stream=width,height -of csv=p=0 "$IN")
[ "$wh" = 3200,2136 ] || { echo "$IN is $wh; the panel needs 3200x2136" >&2; exit 1; }
fps=$(ffprobe -v error -select_streams v:0 -show_entries stream=r_frame_rate -of csv=p=0 "$IN")
fps=$(( ${fps%/*} / ${fps#*/} ))
[ "$fps" -ge 1 ] && [ "$fps" -le 144 ] || { echo "unsupported frame rate $fps" >&2; exit 1; }
# Channels <= 3 count as black: removes H.264 noise in the dark areas, which
# keeps each frame cropped to its visible part and run-length coded.
loop= lim=
[ -n "${LOOP_FROM:-}" ] && [ -n "${LOOP_TO:-}" ] && { loop="$LOOP_FROM $LOOP_TO"; lim="-frames:v $LOOP_TO"; }
ffmpeg -v error -i "$IN" $lim -f rawvideo -pix_fmt bgr0 - | "$T/yba-encode" --video 3200 2136 "$fps" 3 "$OUT" $loop
