#!/bin/sh
# Builds synthetic footage and runs staralign on it.
set -e
cd "$(dirname "$0")"
cc -O2 -o gen gen.c -lm
rm -rf data && mkdir -p data/in
cd data
../gen
pcm="-f f32le -ar 48000 -ac 1"
ffmpeg -v error $pcm -i rec.raw -c:a pcm_s24le "in/ZOOM 0001.wav"
mkdir split
ffmpeg -v error $pcm -i part1.raw -c:a pcm_s24le split/REC001.wav
ffmpeg -v error $pcm -i part2.raw -c:a pcm_s24le split/REC002.wav
for c in a b c d unrelated; do
    secs=$(($(stat -c %s $c.raw) / 192000))
    ffmpeg -v error -f lavfi -i testsrc=size=320x240:rate=25:duration=$secs $pcm -i $c.raw \
        -c:v libx264 -preset ultrafast -c:a aac -shortest in/$c.mp4
done
mv in/d.mp4 split/
rm ./*.raw
time ../../staralign --write -o out in
echo "=== recorder stopped and restarted"
../../staralign --write -o out_split split
