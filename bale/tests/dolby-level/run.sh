#!/usr/bin/env bash
# Builds and runs the BaleDolbyLevel.h test on Linux. Not part of CI. Takes seconds.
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

"${CXX:-g++}" -std=c++20 -g -O1 -no-pie -Wall -Wextra -I"$source_dir" -isystem "$FFMPEG_PREFIX/include" \
    "$here/dolby_level_test.cpp" -o "$out/test" \
    -L"$FFMPEG_PREFIX/lib" -lavformat -lavcodec -lswresample -lavutil -lz -latomic -lm -pthread
timeout -s KILL 60 "$out/test" "$out"
