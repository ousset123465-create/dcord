#!/usr/bin/env bash
# ps5-discord - Build and run the host text-coverage check (no GL, no console).
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# usage: tools/text-coverage.sh [out.png]
#
# Needs HarfBuzz in .deps/src (make libs, or tools/build-deps.sh) and, for the
# CJK sample, tools/fetch-cjk-font.sh. Exits non-zero if any check fails.

set -euo pipefail
root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
cxx=$(command -v "${HOST_CXX:-clang++}")
cc=$(command -v "${HOST_CC:-clang}")
hb="$root/.deps/src/harfbuzz-11.2.1/src"
[[ -f $hb/harfbuzz.cc ]] || { echo "HarfBuzz missing: run make libs once" >&2; exit 1; }
build="$root/build/text-coverage"
mkdir -p "$build"
[[ -f $build/harfbuzz.o ]] || "$cxx" -std=c++17 -O2 -w -fno-exceptions -fno-rtti -DHB_NO_MT -c "$hb/harfbuzz.cc" -o "$build/harfbuzz.o"
"$cc" -std=c11 -O2 -w -c "$root/src/third_party/stb/truetype.c" -o "$build/truetype.o"
"$cxx" -std=c++20 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-omit-frame-pointer \
    -I"$root/src" -isystem "$hb" \
    "$root/tools/text-coverage/text_coverage.cpp" "$root/src/gfx/font.cpp" "$root/src/gfx/shaper.cpp" \
    "$build/truetype.o" "$build/harfbuzz.o" -o "$build/text_coverage"
# Never let a failed check pass silently: run without errexit, keep the log,
# and fail on the program's status OR any "[FAIL]" line OR a missing "OK:" summary.
log="$build/last-run.log"
set +e
"$build/text_coverage" "$root/assets" "$@" 2>&1 | tee "$log"
status=${PIPESTATUS[0]}
set -e
fails=$(grep -c '^  \[FAIL\]' "$log" || true)
echo
echo "== text-coverage summary: exit=$status, FAIL lines=$fails =="
echo "   PASS lines=$(grep -c '^  \[PASS\]' "$log" || true)  FAIL lines=$fails"
if [[ $status -ne 0 || $fails -ne 0 ]] || ! grep -q '^OK: 0 failure(s)' "$log"; then
    echo "text-coverage: FAILED" >&2
    exit 1
fi
echo "text-coverage: OK"
