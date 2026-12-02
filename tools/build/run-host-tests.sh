#!/bin/bash
# Runs every line of the Makefile's `test` recipe individually (make stops at the first failure).
L="${DCORD_MIRROR:-$HOME/dcord-build/dcord-develop}"; cd $L; export PATH="$HOME/dcord-build/shim:$PATH"; export GIT_COMMIT="${GIT_COMMIT:?set GIT_COMMIT to the build stamp (the buildNN.sh script exports it)}"
mapfile -t bins < <(awk '/^test:/{t=1;next} t&&/^[^\t]/{exit} t&&/^\t\.\//{sub(/^\t/,"");print}' Makefile | sed 's#\$(HOST_BUILD)#build/host#')
pass=0; fail=0
for b in "${bins[@]}"; do   # a line may carry arguments
  out=$($b 2>&1); rc=$?
  if [ $rc -eq 0 ]; then pass=$((pass+1)); echo "PASS $b :: $(echo "$out" | tail -1 | cut -c1-160)"; else fail=$((fail+1)); echo "FAIL($rc) $b :: $(echo "$out" | tail -2 | tr '\n' ' ' | cut -c1-220)"; fi
done
for t in capture-test controller-audio-test; do make $t >/tmp/$t.out 2>&1 && { pass=$((pass+1)); echo "PASS make $t :: $(tail -1 /tmp/$t.out|cut -c1-160)"; } || { fail=$((fail+1)); echo "FAIL make $t :: $(tail -2 /tmp/$t.out|tr '\n' ' '|cut -c1-200)"; }; done
echo "TOTAL pass=$pass fail=$fail"
