#!/usr/bin/env bash
# Builds and runs the BaleDolbyLevel.h and Eac3Joc.h tests on Linux. Not part of CI. Takes seconds.
#
# FFMPEG_PREFIX: install prefix of a static FFmpeg (include/, lib/ and bin/ffmpeg) of the version
# bale/ffmpeg-native.json names, with the ac3 and eac3 encoders and decoders.
set -euo pipefail

: "${FFMPEG_PREFIX:?set it to the install prefix of a static FFmpeg}"
here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
source_dir=$(cd "$here/../../../Source" && pwd)
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT

encode() {
    local name=$1 layout=$2 codec=$3 dialnorm=$4
    "$FFMPEG_PREFIX/bin/ffmpeg" -hide_banner -loglevel error -y \
        -f lavfi -i "sine=f=440:d=2:sample_rate=48000,volume=0.5,aformat=channel_layouts=$layout" \
        -c:a "$codec" -dialnorm "$dialnorm" "$out/$name"
}
encode ac3-mono-12.ac3 mono ac3 -12
encode ac3-stereo-20.ac3 stereo ac3 -20
encode ac3-51-27.ac3 5.1 ac3 -27
encode ac3-51-31.ac3 5.1 ac3 -31
encode eac3-stereo-20.eac3 stereo eac3 -20
encode eac3-51-27.eac3 5.1 eac3 -27
# 4 s for the spliced compr sections
for codec in ac3 eac3; do
    "$FFMPEG_PREFIX/bin/ffmpeg" -hide_banner -loglevel error -y \
        -f lavfi -i "sine=f=440:d=4:sample_rate=48000,volume=0.5,aformat=channel_layouts=stereo" \
        -c:a "$codec" -dialnorm -31 "$out/$codec-stereo-31-long.$codec"
done

# For Eac3Joc.h: bit stream information with and without the optional fields, three sample rates.
lavfi() {
    local name=$1 layout=$2 rate=$3
    shift 3
    "$FFMPEG_PREFIX/bin/ffmpeg" -hide_banner -loglevel error -y \
        -f lavfi -i "sine=f=440:d=1:sample_rate=$rate,aformat=channel_layouts=$layout" "$@" "$out/$name"
}
lavfi eac3-mono.eac3 mono 48000 -c:a eac3
lavfi eac3-stereo-info.eac3 stereo 48000 -c:a eac3 -dsur_mode 1 -mixing_level 100 -room_type 1 -copyright 1
lavfi eac3-51-mix.eac3 5.1 48000 -c:a eac3 -dmix_mode 1 -ltrt_cmixlev 0.5 -loro_surmixlev 0.5 -dsurex_mode 2
lavfi eac3-51-44k.eac3 5.1 44100 -c:a eac3
lavfi eac3-51-32k.eac3 5.1 32000 -c:a eac3
lavfi ac3-48k-448.ac3 5.1 48000 -c:a ac3 -b:a 448k
lavfi ac3-44k-192.ac3 stereo 44100 -c:a ac3 -b:a 192k
lavfi ac3-44k-640.ac3 5.1 44100 -c:a ac3 -b:a 640k
lavfi ac3-32k-96.ac3 stereo 32000 -c:a ac3 -b:a 96k

build() {
    "${CXX:-g++}" -std=c++20 -g -O1 -no-pie -Wall -Wextra -I"$source_dir" -isystem "$FFMPEG_PREFIX/include" \
        "$here/$1.cpp" -o "$out/$1" \
        -L"$FFMPEG_PREFIX/lib" -lavformat -lavcodec -lswresample -lavutil -lz -latomic -lm -pthread
}
build dolby_level_test
build eac3_joc_test
timeout -s KILL 60 "$out/dolby_level_test" "$out"
timeout -s KILL 120 "$out/eac3_joc_test" "$out"
