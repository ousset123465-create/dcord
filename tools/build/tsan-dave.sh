#!/bin/bash
# game-audio-tsan-test 10x normal and 5x with ASLR off; dave-test once.
cd "${DCORD_MIRROR:-$HOME/dcord-build/dcord-develop}"
p=0; f=0; for i in $(seq 10); do ./build/host/game-audio-tsan-test >/tmp/ts.out 2>&1 && p=$((p+1)) || { f=$((f+1)); cp /tmp/ts.out /tmp/ts.fail; }; done
echo "tsan ASLR on: pass=$p fail=$f"; [ -f /tmp/ts.fail ] && head -1 /tmp/ts.fail
p=0; for i in $(seq 5); do setarch x86_64 -R ./build/host/game-audio-tsan-test >/tmp/ts2.out 2>&1 && p=$((p+1)); done
echo "tsan ASLR off: pass=$p/5"
./build/host/dave-test >/tmp/dave.out 2>&1; echo "dave-test rc=$?"; tail -2 /tmp/dave.out
