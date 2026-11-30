#!/bin/bash
# deliverables-14 build (ovl14: DAVE video decrypt path, per-user video counters, bounded video dump).
# ONE GIT_COMMIT for core, overlay, controller and app so the app's version.txt equals the bundled core's CORE_VERSION.
# Usage: build14.sh all            (every step in order, each logged to logs/<step>.log, summary at the end)
#        build14.sh <step>         (sync|clean|overlay|otest|core|corewerror|relink|controller|app|test|tests|tsan|davevideo|bytes)
# Run inside WSL/Linux as: DCORD_SRC=<REPO-PATH> DCORD_OUT=<OUTPUT-DIR> bash tools/build/build14.sh all
export PATH="$HOME/dcord-build/shim:$PATH"
export GIT_COMMIT=e1a211c-ovl14
W="${DCORD_SRC:-$(cd "$(dirname "$0")/../.." && pwd)}/"   # the source checkout (this repo)
R="${DCORD_OUT:?set DCORD_OUT to an output directory for logs/ and install-set/}"
TOOLS="$(cd "$(dirname "$0")" && pwd)"
L="${DCORD_MIRROR:-$HOME/dcord-build/dcord-develop}"   # Linux-side mirror the build runs in
export PS5_PAYLOAD_SDK=$L/.deps/ps5-payload-sdk
step() {
case $1 in
sync) rsync -a --delete --exclude .git --exclude .deps --exclude build --exclude dist --exclude '*.elf' --exclude 'app/build' --exclude 'app/dist' --exclude 'capture/build' --exclude 'overlay/build' --exclude 'tools/vpad-probe/build' "$W" "$L/" || return 1
      # LF-normalise text sources (Windows checkout is CRLF); tests/data is synced as-is
      find "$L" -path "$L/.deps" -prune -o -path "$L/tests/data" -prune -o -type f \( -name '*.c' -o -name '*.cpp' -o -name '*.h' -o -name '*.hpp' -o -name '*.inc' -o -name '*.sh' -o -name '*.sha256' -o -name '*.txt' -o -name '*.json' -o -name '*.py' -o -name '*.mk' -o -name 'Makefile' -o -name VERSION -o -name BUILD-ID \) -print0 | xargs -0 sed -i 's/\r$//'
      echo "synced; mirror BUILD-ID: $(tr '\n' ' ' < $L/BUILD-ID)"; grep -n '"video_receive"\|"video_dump"' $L/src/prefs.c
      grep -n 'include "video_' $L/src/voice_audio.c; grep -c 'video_dump' $L/Makefile | sed 's/^/Makefile lines naming video_dump: /'
      ls -la $L/tests/data/video-320x180-*.h264
      echo "CR count in key files: $(cat $L/src/prefs.c $L/src/voice_audio.c $L/src/video_dump.c $L/src/video_dump.h $L/src/voice.c $L/BUILD-ID | tr -cd '\r' | wc -c)";;
clean) # fresh objects for the core (both targets) and every host test binary: nothing stale may pass
      cd $L && rm -rf build/ps5/src build/dcord.elf && rm -f build/host/selftest build/host/*-test build/host/src/*.o build/host/tests/*.o build/host/*.o && echo "cleaned core objects and host test binaries";;
overlay) cd $L/overlay && make -j8 all && cat build/dcord-overlay.build && echo && sha256sum build/*.elf;;
otest) cd $L/overlay && make test CXX=clang++ 2>&1 | tee /tmp/otest14.out; r=${PIPESTATUS[0]}
       echo "otest warnings: $(grep -c 'warning:' /tmp/otest14.out) errors: $(grep -c 'error:' /tmp/otest14.out) exit=$r"; return $r;;
core) cd $L && rm -f build/dcord.elf && make -j8 build/dcord.elf 2>&1 | tee /tmp/core14.out; r=${PIPESTATUS[0]}
      echo "core warnings: $(grep -c 'warning:' /tmp/core14.out); in voice_audio/video_dump/video_rtp: $(grep -E '(voice_audio|video_dump|video_rtp)\.c:[0-9]+:[0-9]+: (warning|error)' /tmp/core14.out | wc -l)"
      grep -E 'warning:|error:' /tmp/core14.out | sed 's/^/  diag: /'
      [ $r -eq 0 ] && sha256sum build/dcord.elf | tee /tmp/core14-sha.txt; return $r;;
corewerror) cd $L && cp build/dcord.elf /tmp/dcord-core-nowerror.elf && rm -f build/ps5/src/*.o build/dcord.elf && make -k -j8 build/dcord.elf PS5_CC="$L/.deps/ps5-payload-sdk/bin/prospero-clang -Werror" > /tmp/cw14.out 2>&1; r=$?
      cat /tmp/cw14.out; echo "werror exit=$r; error lines: $(grep -c 'error:' /tmp/cw14.out)"; grep 'error:' /tmp/cw14.out | sed 's/^/  ERR: /'
      ls -la build/ps5/src/voice_audio.o build/ps5/src/voice.o build/ps5/src/prefs.o 2>&1 | sed 's/^/  obj: /'; return 0;;
relink) cd $L && make -j8 build/dcord.elf && sha256sum build/dcord.elf && sha256sum /tmp/dcord-core-nowerror.elf && cmp build/dcord.elf /tmp/dcord-core-nowerror.elf && echo "relink bit-identical";;
controller) cd $L && make -C tools/vpad-probe service && sha256sum tools/vpad-probe/controller-audio.elf;;
app) cd $L && make -C app app;;
test) cd $L && rm -f build/host/selftest build/host/*-test   # no stale binary may pass for a test that no longer compiles
      make -k test; echo "make -k test exit=$?"; return 0;;   # builds every host test; make stops RUNNING them at the first failing line
tests) bash $TOOLS/run-host-tests.sh;;  # runs each test line on its own
tsan) bash $TOOLS/tsan-dave.sh;;
davevideo) cd $L && rm -f build/host/dave-video-test build/host/dave_video*.o && make build/host/dave-video-test && ls -la build/host/dave-video-test \
      && rm -rf /tmp/dv14 && DAVE_VIDEO_DUMP_DIR=/tmp/dv14 ./build/host/dave-video-test tests/data/video-320x180-high.h264 tests/data/video-320x180-cbp.h264; r=$?
      echo "dave-video-test exit=$r"; ls -la /tmp/dv14 2>/dev/null
      if command -v ffprobe >/dev/null; then for f in /tmp/dv14/*.h264; do echo "ffprobe $f:"; ffprobe -v error -f h264 -count_frames -show_entries stream=codec_name,profile,width,height,nb_read_frames -of compact "$f"; done
      else echo "ffprobe not installed in WSL: dumps not probed"; fi; return $r;;
bytes) bash $TOOLS/bytetests/run-bytetests.sh;;
*) echo "unknown step $1" >&2; return 2;;
esac
}
if [ "$1" = all ]; then
  for s in ${STEPS:-sync clean overlay otest core corewerror relink controller app test tests tsan davevideo bytes}; do
    ( step $s ) > $R/logs/$s.log 2>&1; rc=$?
    echo "STEP $s exit=$rc :: $(tail -1 $R/logs/$s.log | cut -c1-150)"
    case $s in sync|clean|overlay|core|relink|controller|app) [ $rc -eq 0 ] || { echo "stopping: $s failed"; exit 1; };; esac
  done
else
  step "$1"
fi
