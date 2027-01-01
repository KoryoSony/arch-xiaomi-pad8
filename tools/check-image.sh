#!/usr/bin/env bash
# Looks through the finished root file system for things that must never be in
# a public image: keys, saved networks, home folders, logs of a real tablet.
set -euo pipefail
. "$(dirname "$0")/../config.sh"
R=$WORK/rootfs bad=0
say() { echo "NOT CLEAN: $*" >&2; bad=1; }
for f in "$R"/etc/ssh/ssh_host_* "$R"/home/*/.ssh "$R"/etc/NetworkManager/system-connections/* \
         "$R"/var/lib/bluetooth/* "$R"/root/.*_history "$R"/home/*/.*_history "$R"/var/log/journal/* "$R"/var/lib/systemd/linger/*; do
    [ -e "$f" ] && say "${f#"$R"}"
done
# systemd (tmpfiles.d/provision.conf) makes an empty /root/.ssh by itself; anything inside it is a key.
if [ -L "$R/root/.ssh" ]; then say "/root/.ssh is a link"
elif [ -d "$R/root/.ssh" ]; then
    inside=$(find "$R/root/.ssh" -mindepth 1)
    [ -z "$inside" ] || say "in /root/.ssh: ${inside//"$R"/}"
elif [ -e "$R/root/.ssh" ]; then say "/root/.ssh"
fi
[ "$(ls "$R/home")" = alarm ] || say "home folders: $(ls "$R/home" | tr '\n' ' ')"
[ ! -s "$R/etc/machine-id" ] || grep -qx uninitialized "$R/etc/machine-id" || say "/etc/machine-id"
awk -F: '$3 >= 1000 && $3 < 60000 && $1 != "alarm" { print $1 }' "$R/etc/passwd" | grep . && say "extra users"
grep -rIlE 'gh[pousr]_[A-Za-z0-9]{30,}|github_pat_[A-Za-z0-9_]{30,}|sk-ant-[A-Za-z0-9-]{20,}|[0-9]{9,10}:AA[A-Za-z0-9_-]{33}' \
    "$R/etc" "$R/home" "$R/root" "$R/usr/lib/yupei" "$R/usr/local" "$R/var/lib" && say "tokens"
find "$R/usr/local" "$R/usr/lib/yupei" "$R/opt" "$R/etc" "$R/home" \( -iname '*nextde*' -o -iname '*harmony*' -o -iname '*huawei*' \) | grep . && say "foreign parts"
for f in usr/bin/snapshot usr/local/bin/yupei-camerad usr/bin/gnome-shell usr/lib/modules/"$(cat "$OUT/kernel.release")"/updates/v4l2loopback.ko; do
    [ -s "$R/$f" ] || say "missing $f"
done
[ $bad = 0 ] && echo "image is clean"
exit $bad
