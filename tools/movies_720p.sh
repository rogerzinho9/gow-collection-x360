#!/bin/bash
# The 720x480 conversions (convert_movies.sh) as 1280x720 ones, which runtime/vita/movie.c plays instead when they are
# beside them: just what the screen shows of the 720x480 frame (700 of its columns, 396.7 of its rows), cleaned of the
# compression's blocks, enlarged with Lanczos and sharpened a little. The output is game data: never into this
# repository.
#
# usage: movies_720p.sh <movies_x360 dir> <out dir, movies_x360_720p>
# A movie already made is left as it is (delete it to redo it). Many slices a frame: the console decodes them in parallel.
set -u
IN=$(realpath "$1"); OUT=$(realpath -m "$2")
cd "$IN" || exit 1
find . -iname '*.mpg' | sed 's|^\./||' | sort | while read -r f; do
	o="$OUT/$f"
	[ -s "$o" ] && continue
	mkdir -p "$(dirname "$o")"
	n=$(ffprobe -v error -count_packets -select_streams v -show_entries stream=nb_read_packets -of csv=p=0 "$f" < /dev/null | tr -d ,)
	ffmpeg -nostdin -v error -y -i "$f" -vf "hqdn3d=1:1:3:3,scale=1317:878:flags=lanczos+accurate_rnd,crop=1280:720:18:79,cas=0.5,setsar=1,format=yuv420p" \
		-fps_mode passthrough -c:v mpeg1video -q:v 3 -qmin 2 -g 15 -bf 0 -slices 45 -an -f mpeg "$o.part" || { echo "$f: FAILED"; rm -f "$o.part"; continue; }
	m=$(ffprobe -v error -count_packets -select_streams v -show_entries stream=nb_read_packets -of csv=p=0 "$o.part" < /dev/null | tr -d ,)
	if [ "$n" = "$m" ]; then mv "$o.part" "$o"; echo "$f: $m frames, $(stat -c %s "$o") bytes"; else echo "$f: FAILED, $m frames of $n"; rm -f "$o.part"; fi
done
