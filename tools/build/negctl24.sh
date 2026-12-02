#!/bin/bash
# Negative control for the mlspp patches: this tree's DAVE tests linked with the unpatched host libraries ovl23 was built
# with (install/host.pre-ovl24), then with the current ones. The two commit tests must abort on the old libraries with the
# console's "bad_optional_access" and pass on the new. voice-dave-readd-test passes with both: its negative control is
# ovl22's voice.c (negctl23.sh), not the library.
# Usage (WSL): negctl24.sh ; works in a scratch copy of the mirror, never in the repo.
set -u
M="${DCORD_MIRROR:-$HOME/dcord-build/dcord-develop}"; W=$HOME/dcord-build/negctl24; I=$M/.deps/dave/install
export PATH="$HOME/dcord-build/shim:$PATH" GIT_COMMIT=negctl24
[ -d $I/host.pre-ovl24 ] && [ ! -f $I/host.pre-ovl24/mlspp-patches.sha256 ] || { echo "no unpatched host libraries in $I" >&2; exit 1; }
rm -rf "$W"; mkdir "$W"; rsync -a --exclude .deps --exclude .git --exclude 'app/build' --exclude 'app/dist' --exclude '*.elf' "$M/" "$W/"; ln -s "$M/.deps" "$W/.deps"
cd "$W" || exit 1; bad=0
run() { # lib-dir label test wanted-exit
  rm -f build/host/$3
  make build/host/$3 DAVE_HOST=$1 > /tmp/nc24.mk 2>&1 || { echo "$2 $3: BUILD FAILED"; grep -E 'error|Error' /tmp/nc24.mk | head; bad=1; return; }
  ./build/host/$3 > /tmp/nc24-$2-$3.out 2>&1; r=$?; echo "== $2 libraries, $3: exit=$r (want $4)"; [ $r = $4 ] || bad=1
  grep -a -E 'bad_optional_access|first UpdatePath|Assertion|passed' /tmp/nc24-$2-$3.out | cut -c1-240; }
for t in voice-dave-commit-test stream-dave-commit-test; do
  run $I/host.pre-ovl24 old $t 134; grep -a -q 'ProcessCommit: bad_optional_access' /tmp/nc24-old-$t.out || { echo "old $t: not the console's failure"; bad=1; }
  run $I/host new $t 0
done
run $I/host.pre-ovl24 old voice-dave-readd-test 0; run $I/host new voice-dave-readd-test 0
rm -rf "$W"; echo "negctl24 exit=$bad"; exit $bad
