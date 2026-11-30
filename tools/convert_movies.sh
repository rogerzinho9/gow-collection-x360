#!/bin/bash
# The games' Bink 2 movies as MPEG-1 (runtime/vita/movie.c plays them): each one is decoded by the game's own Bink
# library in the x86 test build (host_test: ffmpeg has no Bink 2 decoder), every frame written raw to a pipe, and ffmpeg
# encodes it. The output is game data: it goes beside the XEX (movies_x360/), never into this repository.
#
# usage: convert_movies.sh <x86 test program> <recompiled images dir> <game data root (has exec/)> <out dir> [jobs] [filter]
#   e.g. convert_movies.sh host_test/menu gow_recomp/img gow_decrypted movies_x360 4 gow1/
# A movie already converted is left as it is (delete it to redo it).
set -u
PROG=$(realpath "$1"); IMG=$(realpath "$2"); DATA=$(realpath "$3"); OUT=$(realpath -m "$4"); JOBS=${5:-4}; FILTER=${6:-}
MOVIES="$DATA/exec/_movies/PSP2"
WORK=$(mktemp -d)
trap 'rm -rf "${WORK:?}"' EXIT

one() {
	local rel=$1 out="$OUT/${1%.bk2}.mpg"
	[ -s "$out" ] && return 0
	mkdir -p "$(dirname "$out")"
	local dir="$WORK/$(echo "$rel" | tr '/' '_')"
	mkdir -p "$dir"
	mkfifo "$dir/frames"
	# frames, width, height and rate from the Bink 2 header (little-endian: +8 frames, +20 width, +24 height, +28/+32 rate)
	read -r frames w h num den < <(python3 -c 'import struct,sys; d=open(sys.argv[1],"rb").read(36); print(*struct.unpack_from("<I",d,8), *struct.unpack_from("<4I",d,20))' "$MOVIES/$rel")
	# the game's time runs at half speed (GOW_TIME_SCALE): Bink is never late and decodes every frame
	local secs=$(( frames / 5 + 400 )) # at worst 5 frames a second dumped (three at once on two cores), and the start
	# MPEG-1 at a fixed quality close to the original (q 2-3), a key frame each half second for seeking, no B frames
	ffmpeg -nostdin -loglevel error -y -f rawvideo -pix_fmt yuv420p -s "${w}x${h}" -r "$num/$den" -i "$dir/frames" \
		-c:v mpeg1video -q:v 3 -qmin 2 -g 15 -bf 0 -an -f mpeg "$out.part" < /dev/null &
	local enc=$!
	(cd "$dir" && GOW_TIME_SCALE=0.5 GOW_MOVIE_REDIRECT="$rel" GOW_MOVIE_DUMP="$dir/frames" HOST_PRESS_UNTIL=50 GOW_NO_DECODE=1 GOW_NO_RASTER=1 \
		timeout $((secs + 60)) "$PROG" "$IMG" "$DATA" "$secs" gow1 810983cc < /dev/null > "$dir/log" 2>&1)
	timeout 5 bash -c ': > "$1"' _ "$dir/frames" 2>/dev/null # the program failed before opening the pipe: ffmpeg waits
	wait $enc
	local got=$(grep -a "movie dump done" "$dir/log" | tail -1)
	if [ -n "$got" ] && [ -s "$out.part" ]; then
		mv "$out.part" "$out"
		echo "$rel: ${got#*done: }"
	else
		rm -f "$out.part"
		echo "$rel: FAILED (log kept in $OUT/failed_$(echo "$rel" | tr '/' '_').log)"
		cp "$dir/log" "$OUT/failed_$(echo "$rel" | tr '/' '_').log"
	fi
	rm -rf "${dir:?}"
}

cd "$MOVIES" || exit 1
mkdir -p "$OUT"
find . -iname '*.bk2' | sed 's|^\./||' | grep -- "$FILTER" | sort | {
	while read -r rel; do
		while [ "$(jobs -rp | wc -l)" -ge "$JOBS" ]; do wait -n; done
		one "$rel" &
	done
	wait
}
