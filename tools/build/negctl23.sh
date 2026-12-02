#!/bin/bash
# Negative control: ovl22's src/voice.c (9961483, as shipped) in this tree's voice tests. It must fail the DAVE re-add
# test (op 31 without a key package) and never open a new connection for a call whose media died.
# Usage (WSL): negctl23.sh <repo> ; works in a scratch copy of the mirror, never in the repo.
set -u
R=$1; M="${DCORD_MIRROR:-$HOME/dcord-build/dcord-develop}"; W=$HOME/dcord-build/negctl23
export PATH="$HOME/dcord-build/shim:$PATH" GIT_COMMIT=negctl23
rm -rf "$W"; mkdir "$W"; rsync -a --exclude .deps --exclude .git --exclude 'app/build' --exclude 'app/dist' --exclude '*.elf' "$M/" "$W/"; ln -s "$M/.deps" "$W/.deps"
cd "$W" || exit 1
run() { rm -f build/host/$1 build/host/tests/voice_recovery.o build/host/tests/voice_dave_readd.o
  make build/host/$1 > /tmp/nc23.mk 2>&1 || { echo "$2 $1: BUILD FAILED"; grep -E 'error|Error' -A3 /tmp/nc23.mk | head -20; return 99; }
  ./build/host/$1 > /tmp/nc23-$1.out 2>&1; r=$?; echo "== $2 $1: exit=$r"; grep -a -v -E '^\[|^\(' /tmp/nc23-$1.out | tail -8 | cut -c1-300; return $r; }
run voice-dave-readd-test "this tree:"; a=$?
git -c safe.directory='*' -C "$R" show 9961483:src/voice.c | sed 's/\r$//' > src/voice.c
sed -i '1i #define OVL22_CONTROL 1' tests/voice_recovery.c tests/voice_dave_readd.c
run voice-dave-readd-test "ovl22:"; b=$?
run voice-recovery-test "ovl22:"; c=$?
why=$(grep -a -c 'Assertion.*31 26' /tmp/nc23-voice-dave-readd-test.out)
echo "re-add: this tree exit=$a (want 0), ovl22 exit=$b (want 134), on the missing key package: $([ "$why" = 1 ] && echo yes || echo NO)"
echo "dead media: ovl22 opened no new connection: exit=$c (want 0)"
rm -rf "$W"; [ $a = 0 ] && [ $b = 134 ] && [ "$why" = 1 ] && [ $c = 0 ]
