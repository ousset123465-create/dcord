#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-or-later
# Makes the clips tests/video_file.c reads: synthetic (ffmpeg's testsrc2 and a tone). Run in tests/data.
set -e
F="ffmpeg -hide_banner -loglevel error -y"
V="-f lavfi -i testsrc2=size=320x180:rate=30:duration=1"
A="-f lavfi -i sine=frequency=440:sample_rate=44100:duration=1"
X="-c:v libx264 -preset medium -crf 34 -g 15 -bf 2 -pix_fmt yuv420p -map_metadata -1 -fflags +bitexact"
$F $V $A $X -c:a aac -b:a 48k -movflags +faststart clip-landscape.mp4
$F -display_rotation:v:0 -90 -i clip-landscape.mp4 -map 0 -c copy -map_metadata -1 -fflags +bitexact clip-phone90.mp4
$F -display_rotation:v:0 90 -i clip-landscape.mp4 -map 0:v -c copy -map_metadata -1 -fflags +bitexact clip-phone270.mp4
$F -f lavfi -i testsrc2=size=320x180:rate=5:duration=1 -c:v libx265 -crf 40 -x265-params log-level=none -tag:v hvc1 \
    -pix_fmt yuv420p -map_metadata -1 -fflags +bitexact clip-hevc.mp4
