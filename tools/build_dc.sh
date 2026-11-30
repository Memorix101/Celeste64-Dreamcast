#!/bin/bash
# Builds celeste64.elf and packs celeste64.cdi with the data in cd_root/.
#   tools/build_dc.sh            build and pack the disc
#   tools/build_dc.sh convert    reconvert the assets first (needs ext/Celeste64)
set -e
cd "$(dirname "$0")/.."
source /opt/toolchains/dc/kos/environ.sh
MKDCDISC=${MKDCDISC:-$(command -v mkdcdisc || echo $HOME/.local/bin/mkdcdisc)}

if [[ "$1" == "convert" ]]; then
	rm -rf cd_root
	python3 -P tools/convert.py ext/Celeste64/Content cd_root
	# audio: needs vgmstream-cli (FMOD banks) and ffmpeg (Yamaha ADPCM)
	python3 -I tools/audio.py ext/Celeste64/Content cd_root
fi

make -j$(nproc)
$MKDCDISC -q --allow-overwrite -e celeste64.elf -D cd_root -o celeste64.cdi 	-N -n "Celeste 64 DC" -a "Unofficial fan port"
ls -lh celeste64.cdi
