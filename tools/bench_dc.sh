#!/bin/bash
# Benchmark in Deecy (from WSL): builds with -DBENCH, visits every checkpoint of level 1 and
# prints the averaged frame stats.  tools/bench_dc.sh [seconds]  (default 50)
set -e
cd "$(dirname "$0")/.."
source /opt/toolchains/dc/kos/environ.sh
DEECY_DIR=${DEECY_DIR:-/mnt/c/msys64_dc/x/home/dcemu}
MKDCDISC=${MKDCDISC:-$(command -v mkdcdisc || echo $HOME/.local/bin/mkdcdisc)}
# timeout only ends the WSL side: Deecy.exe has to be closed explicitly (it also locks the .cdi)
kill_deecy() { (cd /mnt/c && /init /mnt/c/Windows/System32/taskkill.exe /F /IM Deecy.exe >/dev/null 2>&1) || true; }
kill_deecy
touch source/main.cpp
make -j$(nproc) BENCH=1 >/dev/null
$MKDCDISC -q --allow-overwrite -e celeste64.elf -D cd_root -o celeste64_bench.cdi -N -n "Celeste 64 bench" -a "bench"
touch source/main.cpp   # the next normal build recompiles main.cpp without BENCH
sleep 1
cp celeste64_bench.cdi "$DEECY_DIR/"
cd "$DEECY_DIR"
timeout ${1:-50} /init ./Deecy.exe -g celeste64_bench.cdi 2>&1 | sed -u 's/\x1b\[[0-9;]*m//g' |
	grep --line-buffered -E "TA mem|BENCH|verts|emit|audio|audio thread|audio diag|skin |model |heap arena|audio|snd_|stream|free RAM|panic|rror" || true
kill_deecy
