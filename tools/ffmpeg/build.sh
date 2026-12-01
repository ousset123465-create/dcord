#!/usr/bin/env bash
# Builds FFmpeg 7.1.1 with three decoders as static libraries; LGPL 2.1 or later; no programs,
# no asm, no encoders, no demuxers, no parsers:
#   - aac:  the AirPods' AAC-ELD microphone stream (src/bt/aacp_mic.cpp);
#   - h264: received camera / Go Live video (src/video_decode.c, docs/INAPP-VIDEO-PLAYER-DESIGN.md
#           Phase 2a). Units arrive whole (Annex-B access units), so no parser is needed;
#   - hevc: not used, only linked to satisfy h264: with h264 alone libavcodec fails to link
#           (h2645_sei.o: undefined reference to ff_aom_uninit_film_grain_params).
#
# Targets: ps5 (default; the payload SDK's prospero-clang) and host (cc: the host test
# tests/video_decode.c). Run it on arlp-pc or in WSL. Nothing is installed system-wide.
#
#   tools/ffmpeg/build.sh <ps5-payload-sdk dir> <output dir> [ps5|host|all]
#
# Layout under <output dir>: dl/ (the tarball, sha256 checked), src/, build/<target>/,
# install/<target>/.
set -euo pipefail

HERE=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
SDK=$(realpath -- "${1:?usage: build.sh <sdk dir> <output dir> [ps5|host|all]}")
OUT=$(realpath -m -- "${2:?usage: build.sh <sdk dir> <output dir> [ps5|host|all]}")
WHAT=${3:-ps5}

VER=7.1.1
URL=https://ffmpeg.org/releases/ffmpeg-$VER.tar.xz
SHA256=733984395e0dbbe5c046abda2dc49a5544e7e0e1e2366bba849222ae9e3a03b1

# No build-machine paths in the objects: __FILE__ (av_assert in bytestream.h and others) names
# the output directory /build/ffmpeg and the SDK /build/ps5-payload-sdk.
PREFIX_MAP="-ffile-prefix-map=$OUT=/build/ffmpeg -ffile-prefix-map=$SDK=/build/ps5-payload-sdk"

# Shared by both targets: the decoders and nothing else.
COMMON=(--extra-cflags="$PREFIX_MAP" --disable-everything --enable-decoder=aac,h264,hevc
    --disable-programs --disable-doc --disable-avdevice --disable-avformat --disable-swscale
    --disable-postproc --disable-avfilter --disable-swresample --disable-network
    --disable-asm --disable-autodetect --disable-debug --enable-static --disable-shared)

mkdir -p "$OUT"/{dl,src,build}
tarball=$OUT/dl/ffmpeg-$VER.tar.xz
if [[ ! -f $tarball ]]; then
    curl -fsSL -o "$tarball.part" "$URL"
    mv "$tarball.part" "$tarball"
fi
echo "$SHA256  $tarball" | sha256sum -c --quiet
rm -rf "$OUT/src/ffmpeg-$VER"
tar -C "$OUT/src" -xf "$tarball"

build_ps5() {
    rm -rf "$OUT/build/ps5" "$OUT/install/ps5"
    mkdir -p "$OUT/build/ps5" "$OUT/install/ps5"
    (
        export PS5_PAYLOAD_SDK=$SDK PATH=$SDK/bin:$PATH
        export LLVM_CONFIG=${LLVM_CONFIG:-$(command -v llvm-config || echo "$HERE/../llvm-config")}
        cd "$OUT/build/ps5"
        "$OUT/src/ffmpeg-$VER/configure" --prefix="$OUT/install/ps5" \
            --enable-cross-compile --arch=x86_64 --target-os=freebsd \
            --cc=prospero-clang --cxx=prospero-clang++ --ar=prospero-ar --ranlib=prospero-ranlib \
            --nm=prospero-nm --strip=prospero-strip --pkg-config=false "${COMMON[@]}"
        make -j"$(nproc)"
        make install
    )
    echo "ffmpeg (ps5): $OUT/install/ps5/lib"
    ls -l "$OUT/install/ps5/lib"/*.a
}

build_host() {
    rm -rf "$OUT/build/host" "$OUT/install/host"
    mkdir -p "$OUT/build/host" "$OUT/install/host"
    (
        cd "$OUT/build/host"
        "$OUT/src/ffmpeg-$VER/configure" --prefix="$OUT/install/host" \
            --cc="${HOST_CC:-cc}" --pkg-config=false "${COMMON[@]}"
        make -j"$(nproc)"
        make install
    )
    echo "ffmpeg (host): $OUT/install/host/lib"
    ls -l "$OUT/install/host/lib"/*.a
}

case $WHAT in
ps5) build_ps5 ;;
host) build_host ;;
all) build_ps5; build_host ;;
*) echo "build.sh: unknown target $WHAT (ps5, host or all)" >&2; exit 2 ;;
esac
