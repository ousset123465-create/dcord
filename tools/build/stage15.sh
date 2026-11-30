#!/bin/bash
# deliverables-15 staging: copies the WSL mirror's artefacts into install-set/, writes SHA256SUMS, checks version,
# capture hash, BUILD-ID, licence texts, test-asset exclusion and build-path strings.
set -e
L="${DCORD_MIRROR:-$HOME/dcord-build/dcord-develop}"
R="${DCORD_OUT:?set DCORD_OUT to the same output directory as build15.sh}"
D=$R/install-set
rm -rf $D; mkdir -p $D; cd $L
cp build/dcord.elf $D/; cp overlay/build/dcord-overlay-*.elf overlay/build/dcord-overlay.build $D/
cp tools/vpad-probe/controller-audio.elf $D/; cp app/dist/PPSA99072.zip $D/; cp -r app/dist/PPSA99072 $D/PPSA99072
cp app/dist/PPSA99072/eboot.bin $D/eboot.bin
cd $D && find . -type f ! -name '*.build' | sed 's#^\./##' | LC_ALL=C sort | xargs sha256sum -b > $R/SHA256SUMS-install-set.txt
# guard 1: one version string (app version.txt is inside the bundled core)
v=$(cat PPSA99072/version.txt); grep -aq "$v" dcord.elf || { echo "version mismatch: app $v not in core" >&2; exit 1; }
case $v in *-ovl15) ;; *) echo "version is not ovl15: $v" >&2; exit 1;; esac
# guard 2: byte-identical capture helper; asset copies equal the loose ELFs
[ "$(sha256sum < PPSA99072/assets/dcord-capture.elf | cut -c1-64)" = f73b598d4a1a76b66ceb15e17c8dbcd009cbc129d59ac5a85cfe1a9a9e895db5 ] || { echo "capture helper changed" >&2; exit 1; }
cmp dcord.elf PPSA99072/assets/dcord.elf && cmp dcord.elf PPSA99072/assets/ps5-discord.elf && cmp dcord-overlay-service.elf PPSA99072/assets/dcord-overlay.elf
cmp dcord-overlay-restart.elf PPSA99072/assets/dcord-overlay-restart.elf && cmp controller-audio.elf PPSA99072/assets/controller-audio.elf
echo "staged $(find PPSA99072 -type f | wc -l) app files, version $v"
# guard 3: the custom-build marker inside the folder and the zip
grep -qx 'BUILD_ID=20261130-ovl15' PPSA99072/assets/BUILD-ID && grep -qx 'CUSTOM=1' PPSA99072/assets/BUILD-ID || { echo "assets/BUILD-ID missing or wrong" >&2; exit 1; }
unzip -p PPSA99072.zip PPSA99072/assets/BUILD-ID | cmp - PPSA99072/assets/BUILD-ID || { echo "zip BUILD-ID differs" >&2; exit 1; }
echo "BUILD-ID ok: $(tr '\n' ' ' < PPSA99072/assets/BUILD-ID)"
echo "zip version.txt: $(unzip -p PPSA99072.zip PPSA99072/version.txt)"
echo "zip entries: $(unzip -Z1 PPSA99072.zip | wc -l)"
# guard 4: licence texts in the folder and the zip (app/licences + the four notices app/tools/build.sh adds)
nl=$(find PPSA99072/licences -type f | wc -l); zl=$(unzip -Z1 PPSA99072.zip | grep -c '^PPSA99072/licences/[^/]\+$' || true)
echo "licences: folder files=$nl zip files=$zl NOTICES.md in zip: $(unzip -Z1 PPSA99072.zip | grep -c '^PPSA99072/licences/NOTICES.md$' || true)"
[ "$nl" = 42 ] && [ "$zl" = 42 ] && unzip -Z1 PPSA99072.zip | grep -qx 'PPSA99072/licences/NOTICES.md' || { echo "licence texts missing" >&2; exit 1; }
# guard 5: host-only test assets are NOT packaged (tests/data/*.h264, tests/dave_video.c, any .h264/.idx, tests/)
n1=$(find . -iname '*.h264' -o -iname '*.idx' -o -iname 'dave_video*' -o -iname 'video-320x180*' -o -path '*/tests/*' | wc -l)
n2=$(unzip -Z1 PPSA99072.zip | grep -Eic '\.h264$|\.idx$|dave_video|video-320x180|tests/' || true)
echo "test-asset check: install-set matches=$n1, zip matches=$n2"
[ "$n1" = 0 ] && [ "$n2" = 0 ] || { echo "test assets found in the package" >&2; exit 1; }
# guard 6: no shipped binary names the build machine (capture helper is pinned byte-identical: reported only)
bad=0
for f in dcord.elf eboot.bin dcord-overlay-*.elf controller-audio.elf PPSA99072/assets/dcord-capture.elf; do
  n=$(grep -a -c '/home/' $f || true); p=$(grep -a -c -e "$HOME" -e "/home/$(id -un)" $f || true); c=$(grep -a -c -i -e 'C:/Users' -e 'C:\\Users' -e '/mnt/c/' $f || true)
  echo "path check $f: /home/ lines=$n personal=$p windows=$c"
  case $f in PPSA99072/assets/dcord-capture.elf) ;; *) [ "$p" = 0 ] && [ "$c" = 0 ] || bad=1;; esac
done
[ $bad = 0 ] || { echo "build paths found in a shipped binary" >&2; exit 1; }
echo "STAGE OK"
