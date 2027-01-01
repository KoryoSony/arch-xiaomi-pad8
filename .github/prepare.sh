#!/usr/bin/env bash
# CI: room on the disk, the repository at /mnt/port and the build container.
set -euo pipefail
sudo rm -rf /usr/share/dotnet /usr/local/lib/android /opt/ghc /opt/hostedtoolcache /usr/share/swift
sudo mkdir -p /mnt/port
if [ "$(df --output=avail / | tail -1)" -gt "$(df --output=avail /mnt | tail -1)" ]; then
    sudo mkdir -p /port-root && sudo mount --bind /port-root /mnt/port
fi
sudo chown "$USER" /mnt/port
cp -a . /mnt/port/
cd /mnt/port
docker/build-image.sh >"$RUNNER_TEMP/docker.log" 2>&1 || { tail -40 "$RUNNER_TEMP/docker.log"; exit 1; }
df -h / /mnt/port
