#!/bin/bash
# deliverables-39 staging: copies the WSL mirror's artefacts into install-set/, writes SHA256SUMS, checks version,
# capture hash, BUILD-ID, licence texts, test-asset exclusion and build-path strings.
set -e
L="${DCORD_MIRROR:-$HOME/dcord-build/dcord-develop}"
R="${DCORD_OUT:?set DCORD_OUT to the same output directory as build39.sh}"
D=$R/install-set
rm -rf $D; mkdir -p $D; cd $L
cp build/dcord.elf $D/; cp overlay/build/dcord-overlay-*.elf overlay/build/dcord-overlay.build $D/
cp tools/vpad-probe/controller-audio.elf $D/; cp app/dist/PPSA99072.zip $D/; cp -r app/dist/PPSA99072 $D/PPSA99072
cp app/dist/PPSA99072/eboot.bin $D/eboot.bin; cp capture/build/dcord-capture.elf $D/
cd $D && find . -type f ! -name '*.build' | sed 's#^\./##' | LC_ALL=C sort | xargs sha256sum -b > $R/SHA256SUMS-install-set.txt
# guard 1: one version string (app version.txt is inside the bundled core)
v=$(cat PPSA99072/version.txt); grep -aq "$v" dcord.elf || { echo "version mismatch: app $v not in core" >&2; exit 1; }
case $v in *-ovl39) ;; *) echo "version is not ovl39: $v" >&2; exit 1;; esac
# guard 2: capture helper pinned to the path-free build (-ffile-prefix-map, sha256 420ef40f...212670; the old
# pin carried the owner's build path and is retired); it must hold no /home/ string; asset copies equal the loose ELFs
grep -a -q '/home/' PPSA99072/assets/dcord-capture.elf && { echo "capture helper contains a /home/ build path" >&2; exit 1; }
[ "$(sha256sum < PPSA99072/assets/dcord-capture.elf | cut -c1-64)" = 420ef40f718044c05ca73def9c1aa2dce9c7471ce48d8394ce8b37020e212670 ] || { echo "capture helper changed" >&2; exit 1; }
cmp dcord.elf PPSA99072/assets/dcord.elf && cmp dcord.elf PPSA99072/assets/ps5-discord.elf && cmp dcord-overlay-service.elf PPSA99072/assets/dcord-overlay.elf
cmp dcord-overlay-restart.elf PPSA99072/assets/dcord-overlay-restart.elf && cmp controller-audio.elf PPSA99072/assets/controller-audio.elf
cmp dcord-capture.elf PPSA99072/assets/dcord-capture.elf
echo "staged $(find PPSA99072 -type f | wc -l) app files, version $v"
# guard 3: the custom-build marker inside the folder and the zip
grep -qx 'BUILD_ID=20261205-ovl39' PPSA99072/assets/BUILD-ID && grep -qx 'CUSTOM=1' PPSA99072/assets/BUILD-ID || { echo "assets/BUILD-ID missing or wrong" >&2; exit 1; }
unzip -p PPSA99072.zip PPSA99072/assets/BUILD-ID | cmp - PPSA99072/assets/BUILD-ID || { echo "zip BUILD-ID differs" >&2; exit 1; }
echo "BUILD-ID ok: $(tr '\n' ' ' < PPSA99072/assets/BUILD-ID)"
echo "zip version.txt: $(unzip -p PPSA99072.zip PPSA99072/version.txt)"
echo "zip entries: $(unzip -Z1 PPSA99072.zip | wc -l)"
echo "zip size: $(stat -c%s PPSA99072.zip) bytes; core size: $(stat -c%s dcord.elf) bytes"
# guard 4: licence texts in the folder and the zip (app/licences + the four notices app/tools/build.sh adds)
nl=$(find PPSA99072/licences -type f | wc -l); zl=$(unzip -Z1 PPSA99072.zip | grep -c '^PPSA99072/licences/[^/]\+$' || true)
echo "licences: folder files=$nl zip files=$zl NOTICES.md in zip: $(unzip -Z1 PPSA99072.zip | grep -c '^PPSA99072/licences/NOTICES.md$' || true)"
[ "$nl" = 42 ] && [ "$zl" = 42 ] && unzip -Z1 PPSA99072.zip | grep -qx 'PPSA99072/licences/NOTICES.md' || { echo "licence texts missing" >&2; exit 1; }
# guard 5: host-only test assets are NOT packaged (tests/data/*.h264 and *.mp4, tests/dave_video.c, any .h264/.idx/.mp4, tests/)
n1=$(find . -iname '*.h264' -o -iname '*.mp4' -o -iname '*.idx' -o -iname 'dave_video*' -o -iname 'video-320x180*' -o -path '*/tests/*' | wc -l)
n2=$(unzip -Z1 PPSA99072.zip | grep -Eic '\.h264$|\.mp4$|\.idx$|dave_video|video-320x180|tests/' || true)
echo "test-asset check: install-set matches=$n1, zip matches=$n2"
[ "$n1" = 0 ] && [ "$n2" = 0 ] || { echo "test assets found in the package" >&2; exit 1; }
# guard 6: no shipped binary names the build machine (capture helper included)
bad=0
for f in dcord.elf eboot.bin dcord-overlay-*.elf controller-audio.elf PPSA99072/assets/dcord-capture.elf; do
  n=$(grep -a -c '/home/' $f || true); p=$(grep -a -c -e "$HOME" -e "/home/$(id -un)" $f || true); c=$(grep -a -c -i -e 'C:/Users' -e 'C:\\Users' -e '/mnt/c/' $f || true)
  echo "path check $f: /home/ lines=$n personal=$p windows=$c"
  [ "$p" = 0 ] && [ "$c" = 0 ] || bad=1
done
[ $bad = 0 ] || { echo "build paths found in a shipped binary" >&2; exit 1; }
# guard 7 (ovl37, kept in ovl39): every payload the core or app sends to elfldr goes through the core's upload whole (src/elf_send.h);
# ovl35's 1,065,744-byte overlay service was refused by the old 1 MiB buffer and never loaded
for f in dcord-overlay-*.elf controller-audio.elf dcord-capture.elf; do echo "payload size $f: $(stat -c%s $f) bytes"; done
$L/build/host/elf-send-test PPSA99072/assets/dcord-overlay.elf PPSA99072/assets/dcord-overlay-restart.elf PPSA99072/assets/controller-audio.elf PPSA99072/assets/dcord-capture.elf | tail -6 || { echo "payload upload test failed" >&2; exit 1; }
echo "STAGE OK"
