#!/bin/bash
# deliverables-39 build (ovl39: crowd video 1360 a-d, hardware decode of live video by default (feature/hwdecode-live),
# audio latency (late-mix drop, speaker queue trim); on top of ovl38 a07b9ed). Same steps as build38.sh.
# The ovl28 pipeline with the build id moved to ovl31, sizes against ovl30, the ovl24 DAVE libraries reused (the dave
# step is not in the default list), the ovl30 tests (core-exit, fatal-teardown, vdec-probe, now with stage 3) in newtests.
# Usage: build39.sh all            (every step in order, each logged to logs/<step>.log, summary at the end)
#        build39.sh <step>         (sync|dave|ffmpeg|clean|overlay|otest|core|corewerror|relink|controller|capture|app|pathcheck|test|tests|tsan|davevideo|avsplit|vdec|newtests|avsan|negctl|bytes)
# Run inside WSL/Linux as: GIT_COMMIT=<short HEAD>-ovl39 DCORD_SRC=<REPO-PATH> DCORD_OUT=<OUTPUT-DIR> bash tools/build/build39.sh all
# (the ffmpeg step is not in the default list: the ovl18 prefix-mapped FFmpeg install is reused; STEPS overrides)
# Build paths: every compile uses -ffile-prefix-map=<checkout>=/build (Makefile, overlay/Makefile,
# tools/vpad-probe/Makefile, capture/Makefile, app/tools/build.sh, app/tools/build-deps.sh, tools/dave/build.sh)
# or <out>=/build/ffmpeg (tools/ffmpeg/build.sh); the pathcheck step fails the build if a shipped binary or a
# new core object names the build machine's home or user.
export PATH="$HOME/dcord-build/shim:$PATH"
export GIT_COMMIT="${GIT_COMMIT:?set GIT_COMMIT=<short HEAD>-ovl39 (the commit the tree is built from)}"
case $GIT_COMMIT in *-ovl39) ;; *) echo "GIT_COMMIT must end in -ovl39" >&2; exit 2;; esac
CAPTURE_SHA256=420ef40f718044c05ca73def9c1aa2dce9c7471ce48d8394ce8b37020e212670   # path-free capture helper (capture/Makefile prefix map)
OVL28_CORE_SIZE=16812304   # build/dcord.elf of ovl37 (variable name kept): the size delta is reported against it
OVL28_CORE_MAPPED=35499797   # ovl37 total LOAD memsz (variable name kept)
OVL28_EBOOT_SIZE=28013110   # app/dist/PPSA99072/eboot.bin of ovl37 (variable name kept)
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
dave) # libdave + patched mlspp + OpenSSL for the host and the PS5; the unpatched installs are kept as *.pre-ovl24 (negctl24.sh)
      D=$L/.deps/dave; cd $D || return 1
      for t in host ps5; do [ -d install/$t.pre-ovl24 ] || cp -a install/$t install/$t.pre-ovl24 || return 1; done
      rm -rf install/host install/ps5; bash $L/tools/dave/build.sh $L/.deps/ps5-payload-sdk $D all > $R/logs/dave-build.log 2>&1; r=$?
      echo "tools/dave/build.sh all exit=$r (dave-build.log)"; [ $r = 0 ] || { tail -20 $R/logs/dave-build.log; return $r; }
      grep -E '^patching file|does not apply|FAILED' $R/logs/dave-build.log
      for t in host ps5; do echo "$t patches digest $(cat install/$t/mlspp-patches.sha256)"
        for f in install/$t/lib/*.a; do o=install/$t.pre-ovl24/lib/${f##*/}; a=$(stat -c%s $o); b=$(stat -c%s $f)
          echo "$f size $b (old $a, delta $((b - a))) sha256 $(sha256sum < $f | cut -c1-64) /home/ strings $(strings -a $f | grep -c /home/)"; done; done;;
ffmpeg) # FFmpeg 7.1.1 aac+h264+hevc for the PS5 (the core) and the host (video-decode-test), prefix-mapped
      rm -rf $L/.deps/ffmpeg/build $L/.deps/ffmpeg/install && bash $L/tools/ffmpeg/build.sh $L/.deps/ps5-payload-sdk $L/.deps/ffmpeg all || return 1
      for a in $L/.deps/ffmpeg/install/*/lib/*.a; do echo "$a size $(stat -c%s $a) __FILE__/debug /home/ strings (configuration string excluded): $(strings -a $a | grep /home/ | grep -vc -- '--prefix=')"; done
      for t in ps5 host; do echo "$t decoders: $(grep -E '^#define CONFIG_(AAC|H264|HEVC)_DECODER 1' $L/.deps/ffmpeg/build/$t/config_components.h | awk '{print $2}' | xargs)"; done;;
clean) # fresh objects for the core (both targets) and every host test binary: nothing stale may pass
      cd $L && rm -rf build/ps5 build/dcord.elf && rm -f build/host/selftest build/host/*-test build/host/src/*.o build/host/tests/*.o build/host/*.o && echo "cleaned core objects and host test binaries";;
overlay) cd $L/overlay && rm -rf build && make -j8 all && cat build/dcord-overlay.build && echo && sha256sum build/*.elf;;
otest) cd $L/overlay && make test CXX=clang++ 2>&1 | tee /tmp/otest27.out; r=${PIPESTATUS[0]}
       echo "otest warnings: $(grep -c 'warning:' /tmp/otest27.out) errors: $(grep -c 'error:' /tmp/otest27.out) exit=$r"; return $r;;
core) cd $L && rm -f build/dcord.elf && make -j8 build/dcord.elf 2>&1 | tee /tmp/core27.out; r=${PIPESTATUS[0]}
      echo "core warnings: $(grep -c 'warning:' /tmp/core27.out)"
      grep -E 'warning:|error:' /tmp/core27.out | sed 's/^/  diag: /'
      grep -q 'FFmpeg for the PS5 is missing' /tmp/core27.out && { echo "core built WITHOUT FFmpeg" >&2; return 1; }
      echo "undefined-symbol lines: $(grep -ci 'undefined' /tmp/core27.out)"; grep -i 'undefined' /tmp/core27.out | sed 's/^/  UNDEF: /'
      [ $r -eq 0 ] || return $r
      grep -i -q 'undefined' /tmp/core27.out && return 1
      sha256sum build/dcord.elf | tee /tmp/core27-sha.txt
      sz=$(stat -c%s build/dcord.elf); echo "core size $sz bytes (ovl37 $OVL28_CORE_SIZE, delta $((sz - OVL28_CORE_SIZE)))"
      readelf -lW build/dcord.elf | grep -E '^ +LOAD' | awk -v p=$OVL28_CORE_MAPPED '{m+=strtonum($6); print "  LOAD filesz " $5 " memsz " $6 " " $7} END {print "  total LOAD memsz " m " bytes (ovl37 " p ", delta " m - p ")"}'
      echo "FFmpeg in the core: $(strings -a build/dcord.elf | grep -c -i 'h264') strings naming h264, $(strings -a build/dcord.elf | grep -c -i 'hevc') naming hevc"
      return 0;;
dupcheck) # video_file.c is part of stream.o: no object of its own, and one definition of its symbols in the core
      cd $L; o=$(find build/ps5 -name 'video_file.o' | wc -l); a=$(sed -n '/^APP_SRC :=/,/[^\\]$/p' Makefile | grep -c video_file)
      d=$(nm build/dcord.elf 2>/dev/null | awk '$3=="vfile_init"' | wc -l); t=$(nm build/ps5/src/stream.o | awk '$3=="vfile_init" && $2=="T"' | wc -l)
      echo "video_file.o objects=$o; APP_SRC mentions=$a; vfile_init defined in stream.o=$t, symbols in dcord.elf=$d (0: stripped)"
      echo "core objects defining vfile_init: $(for f in build/ps5/src/*.o; do nm $f | grep -q ' T vfile_init$' && echo $f; done | xargs)"
      [ $o = 0 ] && [ $a = 0 ] && [ $t = 1 ] && [ $d -le 1 ];;
corewerror) cd $L && cp build/dcord.elf /tmp/dcord-core-nowerror.elf && rm -f build/ps5/src/*.o build/dcord.elf && make -k -j8 build/dcord.elf PS5_CC="$L/.deps/ps5-payload-sdk/bin/prospero-clang -Werror" > /tmp/cw27.out 2>&1; r=$?
      cat /tmp/cw27.out; echo "werror exit=$r; error lines: $(grep -c 'error:' /tmp/cw27.out)"; grep 'error:' /tmp/cw27.out | sed 's/^/  ERR: /'; return 0;;
relink) cd $L && make -j8 build/dcord.elf && sha256sum build/dcord.elf && sha256sum /tmp/dcord-core-nowerror.elf && cmp build/dcord.elf /tmp/dcord-core-nowerror.elf && echo "relink bit-identical";;
controller) cd $L && rm -f tools/vpad-probe/controller-audio.elf && make -C tools/vpad-probe service && sha256sum tools/vpad-probe/controller-audio.elf;;
capture) # the GPL-3.0-only Go Live helper, always rebuilt from source with the prefix map; must match its pin
      cd $L && rm -rf capture/build && make capture || return 1
      f=capture/build/dcord-capture.elf; h=$(sha256sum < $f | cut -c1-64)
      echo "capture sha256 $h size $(stat -c%s $f) /home/ lines=$(grep -a -c '/home/' $f)"
      ! grep -a -q '/home/' $f || { echo "capture helper contains a /home/ path" >&2; return 1; }
      [ "$h" = "$CAPTURE_SHA256" ] || { echo "capture helper differs from its pin $CAPTURE_SHA256" >&2; return 1; };;
app) cd $L && rm -rf app/build/obj app/build/deps && make -C app app || return 1
     sz=$(stat -c%s app/dist/PPSA99072/eboot.bin); echo "eboot size $sz bytes (ovl37 $OVL28_EBOOT_SIZE, delta $((sz - OVL28_EBOOT_SIZE)))";;
pathcheck) # no shipped binary may name the build machine (home directory, user name, Windows user folder)
      cd $L; u=$(id -un); bad=0
      for f in build/dcord.elf overlay/build/dcord-overlay-*.elf tools/vpad-probe/controller-audio.elf app/dist/PPSA99072/eboot.bin capture/build/dcord-capture.elf; do
        n=$(grep -a -c '/home/' $f); p=$(grep -a -c -e "$HOME" -e "$L" -e "/home/$u" $f); c=$(grep -a -c -i -e 'C:/Users' -e 'C:\\Users' -e '/mnt/c/' $f)
        echo "$f: /home/ lines=$n personal=$p windows=$c"; strings -a $f | grep '/home/' | sort | uniq -c | sed 's/^/    /'
        [ "$p" = 0 ] && [ "$c" = 0 ] || bad=1
        case $f in capture/*) [ "$n" = 0 ] || bad=1;; esac   # the helper may hold no /home/ string at all
      done
      # the core objects new or changed in ovl19 to ovl39: audio_route.o, and the objects that include the header-only
      # video_policy.h (prefs, voice, voice_audio, web); focus_route.hpp is header-only inside the overlay worker ELF
      for f in build/ps5/src/audio_route.o build/ps5/src/prefs.o build/ps5/src/voice.o build/ps5/src/voice_audio.o build/ps5/src/web.o build/ps5/src/overlay.o build/ps5/src/video_decode.o build/ps5/src/voice_note.o build/ps5/src/stream.o build/ps5/src/broadcast.o build/ps5/src/capture_bc.o build/ps5/src/chat.o build/ps5/src/gateway.o; do
        n=$(grep -a -c '/home/' $f); p=$(grep -a -c -e "$HOME" -e "$L" -e "/home/$u" $f)
        echo "$f: /home/ lines=$n personal=$p"; [ "$p" = 0 ] || bad=1
      done
      echo "pathcheck: $([ $bad = 0 ] && echo clean || echo FAILED)"; return $bad;;
test) cd $L && rm -f build/host/selftest build/host/*-test   # no stale binary may pass for a test that no longer compiles
      make -k test; echo "make -k test exit=$?"; return 0;;   # builds every host test; make stops RUNNING them at the first failing line
tests) bash $TOOLS/run-host-tests.sh;;  # runs each test line on its own
tsan) bash $TOOLS/tsan-dave.sh;;
davevideo) cd $L && rm -f build/host/dave-video-test build/host/dave_video*.o && make build/host/dave-video-test && ls -la build/host/dave-video-test \
      && rm -rf /tmp/dv27 && DAVE_VIDEO_DUMP_DIR=/tmp/dv27 ./build/host/dave-video-test tests/data/video-320x180-high.h264 tests/data/video-320x180-cbp.h264; r=$?
      echo "dave-video-test exit=$r"; ls -la /tmp/dv27 2>/dev/null; return $r;;
avsplit) cd $L && rm -f build/host/dave-av-split-test && make build/host/dave-av-split-test || return 1
      # libdave logs every call to stdout, inside the timed ticks: a slow log mount (WSL /mnt/c) fails the 20 ms checks
      ./build/host/dave-av-split-test > /tmp/avsplit27.out 2>&1; r=$?; grep -a -E '^  (A|B|real time|FAIL)|^dave-av-split' /tmp/avsplit27.out
      echo "dave-av-split-test exit=$r"; return $r;;
vdec) cd $L && rm -f build/host/video-decode-test && make build/host/video-decode-test && ls -la build/host/video-decode-test       && ./build/host/video-decode-test tests/data/video-320x180-high.h264 tests/data/video-320x180-cbp.h264; r=$?
      echo "video-decode-test exit=$r"; return $r;;
newtests) # the tests new in ovl21 to ovl39, with their output (logged to /tmp first, as avsplit)
      cd $L; T="video-live-test camera-budget-test audio-pacing-test stream-resume-test capture-test mic-test usb-scan-test audio-settings-test call-audio-test web-test voice-dave-commit-test stream-dave-commit-test voice-recovery-test voice-dave-readd-test voice-stress-test voice-wants-test focus-audio-test call-layout-test video-watch-test hub-perf-test stream-watch-test stream-receive-test video-orient-test video-file-test chat-video-dates-test core-exit-test fatal-teardown-test vdec-probe-test video-au-test vdec-hw-test yuv-video-test yuv-gl-test elf-send-test"
      for t in $T; do rm -f build/host/$t; done; rm -f build/host/stream_receive*.o; bad=0
      for t in $T; do
        make build/host/$t > /tmp/nt27.mk 2>&1 || { echo "BUILD FAILED $t"; grep -E 'error|Error' /tmp/nt27.mk | head -5; bad=1; continue; }
        case $t in hub-perf-test) a=app/assets/fonts;; video-file-test) a=tests/data;; video-au-test) a="tests/data/video-320x180-cbp.h264 tests/data/capture-720p30.h264";;
          elf-send-test) a="$(ls overlay/build/dcord-overlay-*.elf) tools/vpad-probe/controller-audio.elf capture/build/dcord-capture.elf";; # the payloads elfldr receives
          *) a=;; esac
        ./build/host/$t $a > /tmp/nt27-$t.out 2>&1; r=$?
        echo "== $t exit=$r"; grep -a -v -E '^\[|^\(' /tmp/nt27-$t.out | tail -12 | cut -c1-250; [ $r = 0 ] || bad=1
      done; echo "newtests exit=$bad"; return $bad;;
avsan) # the two new tests under ASan/UBSan, then under TSan with ASLR off (TSan cannot map its shadow with it on here)
      cd $L; bad=0
      for san in 1 thread; do
        case $san in 1) d=build/host-asan-ubsan; run=;; *) d=build/host-tsan; run="setarch x86_64 -R";; esac
        rm -rf $d; make -j8 HOST_SAN=$san $d/audio-pacing-test $d/stream-resume-test $d/camera-budget-test > /tmp/avsan27.mk 2>&1 || { echo "BUILD FAILED HOST_SAN=$san"; grep -E 'error|Error' /tmp/avsan27.mk | head -5; bad=1; continue; }
        for t in audio-pacing-test stream-resume-test $([ $san = 1 ] && echo camera-budget-test); do # TSan sees FFmpeg's own threads as races: not built for it
          $run $d/$t > /tmp/avsan27-$san-$t.out 2>&1; r=$?
          n=$(grep -a -c -E 'runtime error|(ERROR|WARNING|FATAL): [A-Za-z]+Sanitizer' /tmp/avsan27-$san-$t.out)
          echo "== HOST_SAN=$san $t exit=$r sanitizer reports=$n"; grep -a -E '^(ok|FAIL|audio pacing|stream resume|camera budget|[0-9]+ cameras)|Sanitizer|runtime error' /tmp/avsan27-$san-$t.out | cut -c1-220
          [ $r = 0 ] && [ $n = 0 ] || bad=1
        done
      done; echo "avsan exit=$bad"; return $bad;;
negctl) bash $TOOLS/negctl22.sh "$W"; a=$?; bash $TOOLS/negctl23.sh "$W"; b=$?; bash $TOOLS/negctl24.sh; c=$?; echo "negctl22=$a negctl23=$b negctl24=$c"; [ $a = 0 ] && [ $b = 0 ] && [ $c = 0 ];;
bytes) bash $TOOLS/bytetests/run-bytetests.sh;;
*) echo "unknown step $1" >&2; return 2;;
esac
}
if [ "$1" = all ]; then
  for s in ${STEPS:-sync clean overlay otest core dupcheck corewerror relink controller capture app pathcheck test tests tsan davevideo avsplit vdec newtests avsan negctl bytes}; do
    ( step $s ) > $R/logs/$s.log 2>&1; rc=$?
    echo "STEP $s exit=$rc :: $(tail -1 $R/logs/$s.log | cut -c1-150)"
    case $s in sync|dave|ffmpeg|clean|overlay|core|dupcheck|relink|controller|capture|app|pathcheck) [ $rc -eq 0 ] || { echo "stopping: $s failed"; exit 1; };; esac
  done
else
  step "$1"
fi
