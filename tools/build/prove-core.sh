#!/bin/bash
# Proof that the console (Prospero) core object carries the video decrypt/dump code: the exact
# compile command for voice_audio.o, its dependency list, its symbols, and a -Werror recompile of it alone.
L="${DCORD_MIRROR:-$HOME/dcord-build/dcord-develop}"; cd $L
export PATH="$HOME/dcord-build/shim:$PATH"; export GIT_COMMIT="${GIT_COMMIT:?set GIT_COMMIT to the build stamp (the buildNN.sh script exports it)}"
export PS5_PAYLOAD_SDK=$L/.deps/ps5-payload-sdk
SDK=$PS5_PAYLOAD_SDK/bin
echo "== compile command make would use for build/ps5/src/voice_audio.o (-W makes it look stale, -n only prints)"
make -n -W src/voice_audio.c build/ps5/src/voice_audio.o | grep voice_audio | head -3 | cut -c1-900
echo "== dependency file"
cat build/ps5/src/voice_audio.d 2>/dev/null | tr ' ' '\n' | grep -E 'video_(dump|rtp)|voice_video|prefs' | sort -u
echo "== symbols in build/ps5/src/voice_audio.o"
NM=$(ls $SDK/*nm* 2>/dev/null | head -1); [ -z "$NM" ] && NM=llvm-nm
echo "nm: $NM"
$NM build/ps5/src/voice_audio.o | grep -E 'vdump_|vau_video_(open_unit|rx_fail|user_counters)|vau_h264_sps_info|video_sink|video_frame' | sort
echo "== file type"; file build/ps5/src/voice_audio.o build/dcord.elf
echo "== standalone -Werror -Wall -Wextra recompile of voice_audio.c (to /tmp, build tree untouched)"
CMD=$(make -n -W src/voice_audio.c build/ps5/src/voice_audio.o | grep -m1 'voice_audio.c')
CMD2=$(echo "$CMD" | sed -e 's# -o build/ps5/src/voice_audio.o# -o /tmp/va-werror.o#' -e 's#-MMD##' -e 's#-MP##')
echo "$CMD2 -Werror" | cut -c1-900
eval "$CMD2 -Werror -Wall -Wextra"; echo "standalone -Werror exit=$?"
echo "== symbols in the linked core"
$NM build/dcord.elf 2>/dev/null | grep -cE 'vdump_' | sed 's/^/vdump_ symbols in dcord.elf: /'
strings -a build/dcord.elf | grep -E '^video dump:|/data/dcord/video-dump|dave ok %u' | head -5
