#!/usr/bin/env bash
# Builds and runs the packet source tests (packet_source_test, sound_formats_test) on Linux: plain, with the address
# and undefined behaviour sanitizers, and with the thread sanitizer, all at once. Takes seconds. Not part of CI.
#
# FFMPEG_PREFIX: install prefix of a static FFmpeg (include/ and lib/) of the version bale/ffmpeg-native.json names.
# CXX: the compiler (default g++); it needs its sanitizer runtimes installed.
set -euo pipefail

: "${FFMPEG_PREFIX:?set it to the install prefix of a static FFmpeg}"
here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
source_dir=$(cd "$here/../../../Source" && pwd)
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT

run() {
    local name=$1
    shift
    local test
    for test in packet_source_test sound_formats_test; do
        "${CXX:-g++}" -std=c++20 -g -O1 -no-pie -Wall -Wextra "$@" -I"$source_dir" -isystem "$FFMPEG_PREFIX/include" \
            "$here/$test.cpp" -o "$out/$name-$test" \
            -L"$FFMPEG_PREFIX/lib" -lavformat -lavcodec -lswresample -lavutil -lz -latomic -lm -pthread
        echo "-- $test"
        timeout -s KILL 120 "$out/$name-$test"
    done
}

names=(plain address-undefined thread)
run plain >"$out/plain.log" 2>&1 &
pids=($!)
run address-undefined -fsanitize=address,undefined -fno-sanitize-recover=undefined >"$out/address-undefined.log" 2>&1 &
pids+=($!)
run thread -fsanitize=thread >"$out/thread.log" 2>&1 &
pids+=($!)

failed=0
for i in "${!names[@]}"; do
    status=0
    wait "${pids[$i]}" || status=$?
    echo "== ${names[$i]}: exit $status"
    cat "$out/${names[$i]}.log"
    ((status == 0)) || failed=1
done
exit "$failed"
