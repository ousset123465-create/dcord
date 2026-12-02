#!/bin/bash
# Negative control: the SAME tests/voice_wants.c against ovl21's op 15 code, then against the working tree.
# ovl21's src/voice.c (b8f4530) is used as it was shipped; video_policy.h is the tree's (the test needs its helpers).
# Usage (WSL): negctl.sh <repo> ; works in scratch copies of the mirror, never in the repo.
set -u
R=$1; M=$HOME/dcord-build/dcord-develop; W=$HOME/dcord-build/negctl22
export PATH="$HOME/dcord-build/shim:$PATH" GIT_COMMIT=negctl22
rm -rf "$W"; mkdir "$W"; rsync -a --exclude .deps --exclude .git --exclude 'app/build' --exclude 'app/dist' --exclude '*.elf' "$M/" "$W/"; ln -s "$M/.deps" "$W/.deps"
cd "$W" || exit 1
run() { rm -f build/host/voice-wants-test build/host/tests/voice_wants.o build/host/src/voice.o
  make build/host/voice-wants-test > /tmp/nc.mk 2>&1 || { echo "$1: BUILD FAILED"; grep -E 'error|Error' /tmp/nc.mk | head; return 99; }
  ./build/host/voice-wants-test > /tmp/nc.out 2>&1; r=$?; echo "== $1: exit=$r"; grep -a -v '^\[' /tmp/nc.out | tail -8 | cut -c1-330; return $r; }
run "working tree voice.c $(sha256sum < src/voice.c | cut -c1-12)"; a=$?
git -c safe.directory='*' -C "$R" show b8f4530:src/voice.c | sed 's/\r$//' > src/voice.c; touch src/voice.c
run "ovl21 voice.c (b8f4530) $(sha256sum < src/voice.c | cut -c1-12)"; b=$?
echo "fix exit=$a (want 0), ovl21 exit=$b (want 134)"
why=$(grep -a -c 'Assertion.*sfu_forwards(last, audio\[i\])' /tmp/nc.out)
echo "ovl21 fails on the audio assertion: $([ "$why" = 1 ] && echo yes || echo NO)"
rm -rf "$W"; [ $a = 0 ] && [ $b = 134 ] && [ "$why" = 1 ]
