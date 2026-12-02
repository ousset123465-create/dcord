#!/bin/bash
# deliverables-23 build (ovl23: the call's watchdog and in-place recovery, the DAVE re-add, the full screen camera).
# The ovl23 pipeline with the build id moved to ovl23, sizes against ovl23, the new tests in newtests, and negctl23.sh
# (ovl23's voice.c must still fail the DAVE re-add test) beside negctl22.sh.
# ONE GIT_COMMIT for core, overlay, controller and app so the app's version.txt equals the core's CORE_VERSION.
# Usage: build23.sh all            (every step in order, each logged to logs/<step>.log, summary at the end)
#        build23.sh <step>         (sync|dave|ffmpeg|clean|overlay|otest|core|corewerror|relink|controller|capture|app|pathcheck|test|tests|tsan|davevideo|avsplit|vdec|newtests|negctl|bytes)
# Run inside WSL/Linux as: GIT_COMMIT=<short HEAD>-ovl23 DCORD_SRC=<REPO-PATH> DCORD_OUT=<OUTPUT-DIR> bash tools/build/build23.sh all
# (the dave step is not in the default list: the ovl15 prefix-mapped libdave/OpenSSL install is reused; the ffmpeg
# step is not either: the ovl18 prefix-mapped FFmpeg install is reused; STEPS overrides)
# Build paths: every compile uses -ffile-prefix-map=<checkout>=/build (Makefile, overlay/Makefile,
# tools/vpad-probe/Makefile, capture/Makefile, app/tools/build.sh, app/tools/build-deps.sh, tools/dave/build.sh)
# or <out>=/build/ffmpeg (tools/ffmpeg/build.sh); the pathcheck step fails the build if a shipped binary or a
# new core object names the build machine's home or user.
export PATH="$HOME/dcord-build/shim:$PATH"
export GIT_COMMIT="${GIT_COMMIT:?set GIT_COMMIT=<short HEAD>-ovl23 (the commit the tree is built from)}"
case $GIT_COMMIT in *-ovl23) ;; *) echo "GIT_COMMIT must end in -ovl23" >&2; exit 2;; esac
CAPTURE_SHA256=420ef40f718044c05ca73def9c1aa2dce9c7471ce48d8394ce8b37020e212670   # path-free capture helper (capture/Makefile prefix map)
OVL22_CORE_SIZE=16808952   # build/dcord.elf of ovl22: the size delta is reported against it
OVL22_CORE_MAPPED=36138165   # its total LOAD memsz
OVL22_EBOOT_SIZE=27623574    # app/dist/PPSA99072/eboot.bin of ovl22
W="${DCORD_SRC:-$(cd "$(dirname "$0")/../.." && pwd)}/"   # the source checkout (this repo)
R="${DCORD_OUT:?set DCORD_OUT to an output directory for logs/ and install-set/}"
TOOLS="$(cd "$(dirname "$0")" && pwd)"
L="${DCORD_MIRROR:-$HOME/dcord-build/dcord-develop}"   # Linux-side mirror the build runs in
export PS5_PAYLOAD_SDK=$L/.deps/ps5-payload-sdk
mkdir -p "$R/logs"
step() {
case $1 in
sync) rsync -a --delete --exclude .git --exclude .deps --exclude build --exclude dist --exclude '*.elf' --exclude 'app/build' --exclude 'app/dist' --exclude 'capture/build' --exclude 'overlay/build' --exclude 'tools/vpad-probe/build' "$W" "$L/" || return 1
      # LF-normalise text sources (Windows checkout is CRLF); tests/data is synced as-is
      find "$L" -path "$L/.deps" -prune -o -path "$L/tests/data" -prune -o -type f \( -name '*.c' -o -name '*.cpp' -o -name '*.h' -o -name '*.hpp' -o -name '*.inc' -o -name '*.sh' -o -name '*.sha256' -o -name '*.txt' -o -name '*.json' -o -name '*.py' -o -name '*.mk' -o -name 'Makefile' -o -name VERSION -o -name BUILD-ID \) -print0 | xargs -0 sed -i 's/\r$//'
      echo "synced; mirror BUILD-ID: $(tr '\n' ' ' < $L/BUILD-ID)"
      grep -c 'ffile-prefix-map' $L/Makefile $L/overlay/Makefile $L/tools/vpad-probe/Makefile $L/capture/Makefile $L/app/tools/build.sh $L/app/tools/build-deps.sh $L/tools/dave/build.sh
      echo "CR count in key files: $(cat $L/Makefile $L/overlay/Makefile $L/app/tools/build.sh $L/tools/dave/build.sh $L/BUILD-ID | tr -cd '\r' | wc -c)";;
dave) # libdave + mlspp + OpenSSL for the PS5, rebuilt with the prefix maps (the old install is kept beside it)
      cd $L/.deps/dave && rm -rf install/ps5.pre-ovl23 && { [ ! -d install/ps5 ] || mv install/ps5 install/ps5.pre-ovl23; } \
      && bash $L/tools/dave/build.sh $L/.deps/ps5-payload-sdk $L/.deps/dave ps5 || return 1
      ls -la install/ps5/lib/*.a; for a in install/ps5/lib/*.a; do echo "$a /home/ strings: $(strings -a $a | grep -c /home/)"; done;;
ffmpeg) # FFmpeg 7.1.1 aac+h264+hevc for the PS5 (the core) and the host (video-decode-test), prefix-mapped
      rm -rf $L/.deps/ffmpeg/build $L/.deps/ffmpeg/install && bash $L/tools/ffmpeg/build.sh $L/.deps/ps5-payload-sdk $L/.deps/ffmpeg all || return 1
      for a in $L/.deps/ffmpeg/install/*/lib/*.a; do echo "$a size $(stat -c%s $a) __FILE__/debug /home/ strings (configuration string excluded): $(strings -a $a | grep /home/ | grep -vc -- '--prefix=')"; done
      for t in ps5 host; do echo "$t decoders: $(grep -E '^#define CONFIG_(AAC|H264|HEVC)_DECODER 1' $L/.deps/ffmpeg/build/$t/config_components.h | awk '{print $2}' | xargs)"; done;;
clean) # fresh objects for the core (both targets) and every host test binary: nothing stale may pass
      cd $L && rm -rf build/ps5 build/dcord.elf && rm -f build/host/selftest build/host/*-test build/host/src/*.o build/host/tests/*.o build/host/*.o && echo "cleaned core objects and host test binaries";;
overlay) cd $L/overlay && rm -rf build && make -j8 all && cat build/dcord-overlay.build && echo && sha256sum build/*.elf;;
otest) cd $L/overlay && make test CXX=clang++ 2>&1 | tee /tmp/otest22.out; r=${PIPESTATUS[0]}
       echo "otest warnings: $(grep -c 'warning:' /tmp/otest22.out) errors: $(grep -c 'error:' /tmp/otest22.out) exit=$r"; return $r;;
core) cd $L && rm -f build/dcord.elf && make -j8 build/dcord.elf 2>&1 | tee /tmp/core22.out; r=${PIPESTATUS[0]}
      echo "core warnings: $(grep -c 'warning:' /tmp/core22.out)"
      grep -E 'warning:|error:' /tmp/core22.out | sed 's/^/  diag: /'
      grep -q 'FFmpeg for the PS5 is missing' /tmp/core22.out && { echo "core built WITHOUT FFmpeg" >&2; return 1; }
      echo "undefined-symbol lines: $(grep -ci 'undefined' /tmp/core22.out)"; grep -i 'undefined' /tmp/core22.out | sed 's/^/  UNDEF: /'
      [ $r -eq 0 ] || return $r
      grep -i -q 'undefined' /tmp/core22.out && return 1
      sha256sum build/dcord.elf | tee /tmp/core22-sha.txt
      sz=$(stat -c%s build/dcord.elf); echo "core size $sz bytes (ovl22 $OVL22_CORE_SIZE, delta $((sz - OVL22_CORE_SIZE)))"
      readelf -lW build/dcord.elf | grep -E '^ +LOAD' | awk -v p=$OVL22_CORE_MAPPED '{m+=strtonum($6); print "  LOAD filesz " $5 " memsz " $6 " " $7} END {print "  total LOAD memsz " m " bytes (ovl22 " p ", delta " m - p ")"}'
      echo "FFmpeg in the core: $(strings -a build/dcord.elf | grep -c -i 'h264') strings naming h264, $(strings -a build/dcord.elf | grep -c -i 'hevc') naming hevc"
      return 0;;
dupcheck) # video_file.c is part of stream.o: no object of its own, and one definition of its symbols in the core
      cd $L; o=$(find build/ps5 -name 'video_file.o' | wc -l); a=$(sed -n '/^APP_SRC :=/,/[^\\]$/p' Makefile | grep -c video_file)
      d=$(nm build/dcord.elf 2>/dev/null | awk '$3=="vfile_init"' | wc -l); t=$(nm build/ps5/src/stream.o | awk '$3=="vfile_init" && $2=="T"' | wc -l)
      echo "video_file.o objects=$o; APP_SRC mentions=$a; vfile_init defined in stream.o=$t, symbols in dcord.elf=$d (0: stripped)"
      echo "core objects defining vfile_init: $(for f in build/ps5/src/*.o; do nm $f | grep -q ' T vfile_init$' && echo $f; done | xargs)"
      [ $o = 0 ] && [ $a = 0 ] && [ $t = 1 ] && [ $d -le 1 ];;
corewerror) cd $L && cp build/dcord.elf /tmp/dcord-core-nowerror.elf && rm -f build/ps5/src/*.o build/dcord.elf && make -k -j8 build/dcord.elf PS5_CC="$L/.deps/ps5-payload-sdk/bin/prospero-clang -Werror" > /tmp/cw22.out 2>&1; r=$?
      cat /tmp/cw22.out; echo "werror exit=$r; error lines: $(grep -c 'error:' /tmp/cw22.out)"; grep 'error:' /tmp/cw22.out | sed 's/^/  ERR: /'; return 0;;
relink) cd $L && make -j8 build/dcord.elf && sha256sum build/dcord.elf && sha256sum /tmp/dcord-core-nowerror.elf && cmp build/dcord.elf /tmp/dcord-core-nowerror.elf && echo "relink bit-identical";;
controller) cd $L && rm -f tools/vpad-probe/controller-audio.elf && make -C tools/vpad-probe service && sha256sum tools/vpad-probe/controller-audio.elf;;
capture) # the GPL-3.0-only Go Live helper, always rebuilt from source with the prefix map; must match its pin
      cd $L && rm -rf capture/build && make capture || return 1
      f=capture/build/dcord-capture.elf; h=$(sha256sum < $f | cut -c1-64)
      echo "capture sha256 $h size $(stat -c%s $f) /home/ lines=$(grep -a -c '/home/' $f)"
      ! grep -a -q '/home/' $f || { echo "capture helper contains a /home/ path" >&2; return 1; }
      [ "$h" = "$CAPTURE_SHA256" ] || { echo "capture helper differs from its pin $CAPTURE_SHA256" >&2; return 1; };;
app) cd $L && rm -rf app/build/obj app/build/deps && make -C app app || return 1
     sz=$(stat -c%s app/dist/PPSA99072/eboot.bin); echo "eboot size $sz bytes (ovl22 $OVL22_EBOOT_SIZE, delta $((sz - OVL22_EBOOT_SIZE)))";;
pathcheck) # no shipped binary may name the build machine (home directory, user name, Windows user folder)
      cd $L; u=$(id -un); bad=0
      for f in build/dcord.elf overlay/build/dcord-overlay-*.elf tools/vpad-probe/controller-audio.elf app/dist/PPSA99072/eboot.bin capture/build/dcord-capture.elf; do
        n=$(grep -a -c '/home/' $f); p=$(grep -a -c -e "$HOME" -e "$L" -e "/home/$u" $f); c=$(grep -a -c -i -e 'C:/Users' -e 'C:\\Users' -e '/mnt/c/' $f)
        echo "$f: /home/ lines=$n personal=$p windows=$c"; strings -a $f | grep '/home/' | sort | uniq -c | sed 's/^/    /'
        [ "$p" = 0 ] && [ "$c" = 0 ] || bad=1
        case $f in capture/*) [ "$n" = 0 ] || bad=1;; esac   # the helper may hold no /home/ string at all
      done
      # the core objects new or changed in ovl19 to ovl23: audio_route.o, and the objects that include the header-only
      # video_policy.h (prefs, voice, voice_audio, web); focus_route.hpp is header-only inside the overlay worker ELF
      for f in build/ps5/src/audio_route.o build/ps5/src/prefs.o build/ps5/src/voice.o build/ps5/src/voice_audio.o build/ps5/src/web.o build/ps5/src/overlay.o build/ps5/src/video_decode.o build/ps5/src/voice_note.o build/ps5/src/stream.o build/ps5/src/chat.o build/ps5/src/gateway.o; do
        n=$(grep -a -c '/home/' $f); p=$(grep -a -c -e "$HOME" -e "$L" -e "/home/$u" $f)
        echo "$f: /home/ lines=$n personal=$p"; [ "$p" = 0 ] || bad=1
      done
      echo "pathcheck: $([ $bad = 0 ] && echo clean || echo FAILED)"; return $bad;;
test) cd $L && rm -f build/host/selftest build/host/*-test   # no stale binary may pass for a test that no longer compiles
      make -k test; echo "make -k test exit=$?"; return 0;;   # builds every host test; make stops RUNNING them at the first failing line
tests) bash $TOOLS/run-host-tests.sh;;  # runs each test line on its own
tsan) bash $TOOLS/tsan-dave.sh;;
davevideo) cd $L && rm -f build/host/dave-video-test build/host/dave_video*.o && make build/host/dave-video-test && ls -la build/host/dave-video-test \
      && rm -rf /tmp/dv22 && DAVE_VIDEO_DUMP_DIR=/tmp/dv22 ./build/host/dave-video-test tests/data/video-320x180-high.h264 tests/data/video-320x180-cbp.h264; r=$?
      echo "dave-video-test exit=$r"; ls -la /tmp/dv22 2>/dev/null; return $r;;
avsplit) cd $L && rm -f build/host/dave-av-split-test && make build/host/dave-av-split-test || return 1
      # libdave logs every call to stdout, inside the timed ticks: a slow log mount (WSL /mnt/c) fails the 20 ms checks
      ./build/host/dave-av-split-test > /tmp/avsplit22.out 2>&1; r=$?; grep -a -E '^  (A|B|real time|FAIL)|^dave-av-split' /tmp/avsplit22.out
      echo "dave-av-split-test exit=$r"; return $r;;
vdec) cd $L && rm -f build/host/video-decode-test && make build/host/video-decode-test && ls -la build/host/video-decode-test       && ./build/host/video-decode-test tests/data/video-320x180-high.h264 tests/data/video-320x180-cbp.h264; r=$?
      echo "video-decode-test exit=$r"; return $r;;
newtests) # the tests new in ovl21, ovl22 and ovl23, with their output (logged to /tmp first, as avsplit)
      cd $L; T="voice-recovery-test voice-dave-readd-test voice-stress-test voice-wants-test focus-audio-test call-layout-test video-watch-test hub-perf-test stream-watch-test stream-receive-test video-orient-test video-file-test chat-video-dates-test"
      for t in $T; do rm -f build/host/$t; done; rm -f build/host/stream_receive*.o; bad=0
      for t in $T; do
        make build/host/$t > /tmp/nt22.mk 2>&1 || { echo "BUILD FAILED $t"; grep -E 'error|Error' /tmp/nt22.mk | head -5; bad=1; continue; }
        case $t in hub-perf-test) a=app/assets/fonts;; video-file-test) a=tests/data;; *) a=;; esac
        ./build/host/$t $a > /tmp/nt22-$t.out 2>&1; r=$?
        echo "== $t exit=$r"; grep -a -v -E '^\[|^\(' /tmp/nt22-$t.out | tail -12 | cut -c1-240; [ $r = 0 ] || bad=1
      done; echo "newtests exit=$bad"; return $bad;;
negctl) bash $TOOLS/negctl22.sh "$W"; a=$?; bash $TOOLS/negctl23.sh "$W"; b=$?; [ $a = 0 ] && [ $b = 0 ];;
bytes) bash $TOOLS/bytetests/run-bytetests.sh;;
*) echo "unknown step $1" >&2; return 2;;
esac
}
if [ "$1" = all ]; then
  for s in ${STEPS:-sync clean overlay otest core dupcheck corewerror relink controller capture app pathcheck test tests tsan davevideo avsplit vdec newtests negctl bytes}; do
    ( step $s ) > $R/logs/$s.log 2>&1; rc=$?
    echo "STEP $s exit=$rc :: $(tail -1 $R/logs/$s.log | cut -c1-150)"
    case $s in sync|dave|ffmpeg|clean|overlay|core|dupcheck|relink|controller|capture|app|pathcheck) [ $rc -eq 0 ] || { echo "stopping: $s failed"; exit 1; };; esac
  done
else
  step "$1"
fi
