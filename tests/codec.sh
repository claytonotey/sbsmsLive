#!/usr/bin/env bash
# Run with a built binary. FFmpeg/ffprobe generate and inspect deterministic fixtures.
set -euo pipefail
bin=$(realpath "${1:-./sbsms}")
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
cd "$tmp"
ffmpeg -v error -f lavfi -i 'sine=frequency=440:sample_rate=44100:duration=2.15' -c:a pcm_s16le tone.wav
ffmpeg -v error -f lavfi -i 'aevalsrc=0.2*sin(2*PI*220*t)+0.1*sin(2*PI*(550*t+120*t*t))|0.17*cos(2*PI*220*t)+0.13*sin(2*PI*(550*t+120*t*t)):s=48000:d=1.25' -c:a pcm_s16le stereo.wav
ffmpeg -v error -f lavfi -i 'anoisesrc=color=pink:duration=0.3:sample_rate=44100:amplitude=0.25:seed=42' -c:a pcm_s16le noise.wav
probe(){ ffprobe -v error -select_streams a:0 -show_entries stream=sample_rate,channels,duration_ts -of csv=p=0 "$1"; }
"$bin" --encode tone.wav
"$bin" --decode tone.sbs
test "$(probe tone.wav)" = "$(probe tone.decoded.wav)"
"$bin" stereo.wav --encode stereo.sbs --codec-bitrate 128
"$bin" stereo.sbs stereo.decoded.wav
test "$(probe stereo.wav)" = "$(probe stereo.decoded.wav)"
test "$(wc -c < stereo.sbs)" -le 20000
"$bin" --encode noise.wav --codec-bitrate 128
"$bin" --decode noise.sbs
test "$(probe noise.wav)" = "$(probe noise.decoded.wav)"
test "$(wc -c < noise.sbs)" -le 4800
"$bin" stereo.sbs reverse.wav --speed -1
test "$(probe reverse.wav)" = '48000,2,60000'
"$bin" stereo.sbs stretched.wav --stretch 2 --pitch 1.25
test "$(probe stretched.wav)" = '48000,2,120000'
"$bin" --encode stereo.wav full.sbs --codec-bitrate 0
"$bin" --decode full.sbs full.wav
test "$(probe full.wav)" = "$(probe stereo.wav)"
# Corruption and truncation must fail before publishing a WAV.
cp stereo.sbs corrupt.sbs
printf '\377' | dd of=corrupt.sbs bs=1 seek=99 conv=notrunc status=none
if "$bin" --decode corrupt.sbs bad.wav; then exit 1; fi
test ! -e bad.wav
head -c -1 stereo.sbs > truncated.sbs
if "$bin" --decode truncated.sbs bad.wav; then exit 1; fi
test ! -e bad.wav
echo 'SBS1 codec regression passed'
