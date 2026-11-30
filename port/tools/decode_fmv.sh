#!/bin/bash
# decode_fmv.sh -- pre-decode the game's PSX MDEC movies into assets the port
# can play without an MDEC decoder: MJPEG (frames) + WAV (audio).
#
# The port has no MDEC decoder; ffmpeg's native psxstr/mdec support decodes the
# .STR movies offline, once. The port then decodes each MJPEG frame with
# stb_image and plays the WAV through SDL audio (see port_xa/port_fmv).
#
#   1) extract the raw movies from YOUR disc image:
#        for m in HASLOGO INTRO OUTRO CREDITS; do
#          python3 port/tools/extract_xa.py Frogger.bin <datadir>/fmv $m.STR; done
#   2) decode them:
#        port/tools/decode_fmv.sh <datadir>/fmv
#
# Needs ffmpeg on PATH.
set -e
DIR="${1:?usage: decode_fmv.sh <dir-with-*.STR>}"
for m in HASLOGO INTRO OUTRO CREDITS; do
    if [ -f "$DIR/$m.STR" ]; then
        echo "decoding $m ..."
        ffmpeg -hide_banner -loglevel error -y -i "$DIR/$m.STR" \
               -c:v mjpeg -q:v 3 -an "$DIR/$m.mjpeg"
        ffmpeg -hide_banner -loglevel error -y -i "$DIR/$m.STR" \
               -vn -ar 44100 -ac 2 -c:a pcm_s16le "$DIR/$m.wav"
    fi
done
echo "done -> $DIR/*.mjpeg + *.wav"
