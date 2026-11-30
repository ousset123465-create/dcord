#!/bin/bash
# deliverables-14 staging: copies the WSL mirror's artefacts into install-set/, writes SHA256SUMS, checks version, capture hash and BUILD-ID.
set -e
L="${DCORD_MIRROR:-$HOME/dcord-build/dcord-develop}"
R="${DCORD_OUT:?set DCORD_OUT to the same output directory as build14.sh}"
D=$R/install-set
rm -rf $D; mkdir -p $D; cd $L
cp build/dcord.elf $D/; cp overlay/build/dcord-overlay-*.elf overlay/build/dcord-overlay.build $D/
cp tools/vpad-probe/controller-audio.elf $D/; cp app/dist/PPSA99072.zip $D/; cp -r app/dist/PPSA99072 $D/PPSA99072
cp app/dist/PPSA99072/eboot.bin $D/eboot.bin
cd $D && find . -type f ! -name '*.build' | sed 's#^\./##' | LC_ALL=C sort | xargs sha256sum -b > $R/SHA256SUMS-install-set.txt
# guard 1: one version string (app version.txt is inside the bundled core)
v=$(cat PPSA99072/version.txt); grep -aq "$v" dcord.elf || { echo "version mismatch: app $v not in core" >&2; exit 1; }
case $v in *-ovl14) ;; *) echo "version is not ovl14: $v" >&2; exit 1;; esac
# guard 2: capture helper pinned to the path-free build (-ffile-prefix-map, sha256 420ef40f...212670; the old
# pin carried the owner's build path and is retired); it must hold no /home/ string; asset copies equal the loose ELFs
grep -a -q '/home/' PPSA99072/assets/dcord-capture.elf && { echo "capture helper contains a /home/ build path" >&2; exit 1; }
[ "$(sha256sum < PPSA99072/assets/dcord-capture.elf | cut -c1-64)" = 420ef40f718044c05ca73def9c1aa2dce9c7471ce48d8394ce8b37020e212670 ] || { echo "capture helper changed" >&2; exit 1; }
cmp dcord.elf PPSA99072/assets/dcord.elf && cmp dcord.elf PPSA99072/assets/ps5-discord.elf && cmp dcord-overlay-service.elf PPSA99072/assets/dcord-overlay.elf
cmp dcord-overlay-restart.elf PPSA99072/assets/dcord-overlay-restart.elf && cmp controller-audio.elf PPSA99072/assets/controller-audio.elf
echo "staged $(find PPSA99072 -type f | wc -l) app files, version $v"
# guard 3: the custom-build marker inside the folder and the zip
grep -qx 'BUILD_ID=20261130-ovl14' PPSA99072/assets/BUILD-ID && grep -qx 'CUSTOM=1' PPSA99072/assets/BUILD-ID || { echo "assets/BUILD-ID missing or wrong" >&2; exit 1; }
unzip -p PPSA99072.zip PPSA99072/assets/BUILD-ID | cmp - PPSA99072/assets/BUILD-ID || { echo "zip BUILD-ID differs" >&2; exit 1; }
echo "BUILD-ID ok: $(tr '\n' ' ' < PPSA99072/assets/BUILD-ID)"
echo "zip BUILD-ID: $(unzip -p PPSA99072.zip PPSA99072/assets/BUILD-ID | od -c | head -3 | tr -s ' ' | tr '\n' ' ')"
unzip -l PPSA99072.zip | grep -E 'assets/BUILD-ID|version.txt'
echo "zip version.txt: $(unzip -p PPSA99072.zip PPSA99072/version.txt)"
echo "zip entries: $(unzip -Z1 PPSA99072.zip | wc -l)"
# guard 4: the new code is in the core (L/C encoder strings are not literal; check the pref key and default via strings)
grep -aq video_receive dcord.elf && echo "core contains video_receive pref key"
grep -aq video_dump dcord.elf && echo "core contains video_dump pref key"
grep -aq 'video dump: writing the first' dcord.elf && echo "core contains the video dump log line"
grep -aq 'dave ok %u (key %u) fail' dcord.elf && echo "core contains the video rx dave counters log line"
# guard 5: host-only test assets are NOT packaged (tests/data/*.h264, tests/dave_video.c, any .h264/.idx)
n1=$(find . -iname '*.h264' -o -iname '*.idx' -o -iname 'dave_video*' -o -iname 'video-320x180*' | wc -l)
n2=$(unzip -Z1 PPSA99072.zip | grep -Eic '\.h264$|\.idx$|dave_video|video-320x180|tests/' || true)
echo "test-asset check: install-set matches=$n1, zip matches=$n2"
[ "$n1" = 0 ] && [ "$n2" = 0 ] || { echo "test assets found in the package" >&2; exit 1; }
echo "STAGE OK"
