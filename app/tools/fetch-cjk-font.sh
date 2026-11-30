#!/usr/bin/env bash
# ps5-discord - Fetch Noto Sans CJK SC (SIL OFL 1.1) into assets/fonts.
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# 16 MB, so it is not committed. It covers Han (simplified and traditional
# code points), Japanese kana, Korean Hangul and fullwidth forms. Without it
# the app falls back to the console's own CJK fonts when they can be read.
# The download is pinned by SHA-256.

set -euo pipefail
root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
out="$root/assets/fonts/NotoSansCJKsc-Regular.otf"
url="https://github.com/notofonts/noto-cjk/raw/f8d157532fbfaeda587e826d4cd5b21a49186f7c/Sans/OTF/SimplifiedChinese/NotoSansCJKsc-Regular.otf"
sha=2c76254f6fc379fddfce0a7e84fb5385bb135d3e399294f6eeb6680d0365b74b
if [[ -f $out ]] && echo "$sha  $out" | sha256sum -c --status; then
    echo "$out: present"
    exit 0
fi
tmp=$(mktemp)
trap 'rm -f "$tmp"' EXIT
curl -fsSL --retry 3 -o "$tmp" "$url"
echo "$sha  $tmp" | sha256sum -c --status || { echo "checksum mismatch for $url" >&2; exit 1; }
mv "$tmp" "$out"
trap - EXIT
echo "$out: fetched"
