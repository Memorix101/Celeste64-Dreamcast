#!/bin/bash
# Test in Deecy (from WSL) of the normal game flow, scripted (main.cpp, AUTOPLAY): title -> map ->
# level -> two strawberries, printing the game's and the audio thread's log.
#   tools/autoplay_dc.sh [seconds]   (default 75)
set -e
cd "$(dirname "$0")/.."
source /opt/toolchains/dc/kos/environ.sh
DEECY_DIR=${DEECY_DIR:-/mnt/c/msys64_dc/x/home/dcemu}
MKDCDISC=${MKDCDISC:-$(command -v mkdcdisc || echo $HOME/.local/bin/mkdcdisc)}
kill_deecy() { (cd /mnt/c && /init /mnt/c/Windows/System32/taskkill.exe /F /IM Deecy.exe >/dev/null 2>&1) || true; }
kill_deecy
touch source/main.cpp source/input.cpp source/audio.cpp
make -j$(nproc) AUTOPLAY=1 >/dev/null
$MKDCDISC -q --allow-overwrite -e celeste64.elf -D cd_root -o celeste64_autoplay.cdi -N -n "Celeste 64 test" -a "test"
touch source/main.cpp source/input.cpp source/audio.cpp   # the next normal build drops AUTOPLAY again
sleep 1
cp celeste64_autoplay.cdi "$DEECY_DIR/"
cd "$DEECY_DIR"
timeout ${1:-75} /init ./Deecy.exe -g celeste64_autoplay.cdi 2>&1 | sed -u 's/\x1b\[[0-9;]*m//g' |
	grep --line-buffered -vE "^\s*$|^model |^  [A-Z][0-9]:" || true
kill_deecy
