#!/bin/bash
# Screenshots of the Deecy window while the benchmark build runs (one per checkpoint):
#   tools/shots_dc.sh <out dir> [count]   (run tools/bench_dc.sh first to build the bench disc)
set -e
OUT=$(realpath "$1"); N=${2:-11}
DEECY_DIR=${DEECY_DIR:-/mnt/c/msys64_dc/x/home/dcemu}
kill_deecy() { (cd /mnt/c && /init /mnt/c/Windows/System32/taskkill.exe /F /IM Deecy.exe >/dev/null 2>&1) || true; }
mkdir -p "$OUT"
cd "$DEECY_DIR"
kill_deecy
(timeout $((N * 3 + 20)) /init ./Deecy.exe -g celeste64_bench.cdi >/dev/null 2>&1 &)
# loading takes a few seconds; then every checkpoint lasts 3 s (shot 2 s in)
sleep 10
for i in $(seq 0 $((N - 1))); do
	(cd /mnt/c && /init /mnt/c/Windows/System32/WindowsPowerShell/v1.0/powershell.exe -NoProfile -ExecutionPolicy Bypass \
		-File 'C:\msys64_dc\x\home\dcemu\shots\grab.ps1' "C:\\msys64_dc\\x\\home\\dcemu\\shots\\cp$i.png") || true
	sleep 2
done
kill_deecy
cp "$DEECY_DIR"/shots/cp*.png "$OUT"/
