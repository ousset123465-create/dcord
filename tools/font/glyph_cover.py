#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
"""Writes src/glyph_cover.h: which code points the PS5 system fonts can draw, and a fallback for the
ones they cannot (ovl37, docs in the header).

Usage: python3 -I tools/font/glyph_cover.py <dir with the console's fonts> > src/glyph_cover.h

The fonts are the console's own (/preinst/common/font, /system/common/font2, /system_ex/common_ex/font2),
copied read-only for this; they are never committed or shipped. Only code point numbers come out.
Deterministic: the same fonts and Python's unicodedata version give the same header (both are printed
into it).
"""
import os
import struct
import sys
import unicodedata

FONTS = ["SST-Roman.otf", "SST-Medium.otf", "SSTJpPro-Regular.otf", "DFHEI5-SONY.ttf", "DFHEI5-SONY2022.ttf",
         "YoonGothicProSIE760.otf", "SSTArabic-Roman.otf", "SSTThai-Roman.otf", "SSTVietnamese-Roman.otf",
         "SIE-RDC-Pr5N-M-JPN.otf", "SCE-RDC-R-JPN.otf", "SCEPS4Yoongd-Medium.otf", "SSTAribStdB24-Regular.ttf",
         "SIE-EmojiStyle-PS5.ttf"]
# Never boxed: invisible format characters a renderer skips (joiners, variation selectors, tags, BOM,
# soft hyphen). Emoji sequences need them.
IGNORABLE = [(0x00AD, 0x00AD), (0x200B, 0x200F), (0x2060, 0x2064), (0xFE00, 0xFE0F), (0xFEFF, 0xFEFF),
             (0xE0020, 0xE007F), (0xE0100, 0xE01EF)]
# Letter-like decorations with no compatibility mapping that fancy names use: small capitals and a few
# more, to the plain letter (only used when the fonts lack the original).
MANUAL = {0x1D00: "A", 0x0299: "B", 0x1D04: "C", 0x1D05: "D", 0x1D07: "E", 0xA730: "F", 0x0262: "G",
          0x029C: "H", 0x026A: "I", 0x1D0A: "J", 0x1D0B: "K", 0x029F: "L", 0x1D0D: "M", 0x0274: "N",
          0x1D0F: "O", 0x1D18: "P", 0xA7AF: "Q", 0x0280: "R", 0xA731: "S", 0x1D1B: "T", 0x1D1C: "U",
          0x1D20: "V", 0x1D21: "W", 0x028F: "Y", 0x1D22: "Z"}


def cmap_of(path):
    d = open(path, "rb").read()
    base = struct.unpack(">I", d[12:16])[0] if d[:4] == b"ttcf" else 0
    num = struct.unpack(">H", d[base + 4:base + 6])[0]
    tables = {}
    for i in range(num):
        t, _, off, ln = struct.unpack(">4sIII", d[base + 12 + 16 * i:base + 28 + 16 * i])
        tables[t] = off
    off = tables[b"cmap"]
    cps = set()
    for i in range(struct.unpack(">H", d[off + 2:off + 4])[0]):
        pid, _, sub = struct.unpack(">HHI", d[off + 4 + 8 * i:off + 12 + 8 * i])
        if pid not in (0, 3):
            continue
        s = off + sub
        fmt = struct.unpack(">H", d[s:s + 2])[0]
        if fmt == 4:
            seg2 = struct.unpack(">H", d[s + 6:s + 8])[0]
            seg = seg2 // 2
            ends = struct.unpack(">%dH" % seg, d[s + 14:s + 14 + seg2])
            starts = struct.unpack(">%dH" % seg, d[s + 16 + seg2:s + 16 + 2 * seg2])
            deltas = struct.unpack(">%dh" % seg, d[s + 16 + 2 * seg2:s + 16 + 3 * seg2])
            ro_at = s + 16 + 3 * seg2
            ros = struct.unpack(">%dH" % seg, d[ro_at:ro_at + seg2])
            for k in range(seg):
                for c in range(starts[k], ends[k] + 1):
                    if c == 0xFFFF:
                        continue
                    if ros[k] == 0:
                        g = (c + deltas[k]) & 0xFFFF
                    else:
                        ga = ro_at + 2 * k + ros[k] + 2 * (c - starts[k])
                        g = struct.unpack(">H", d[ga:ga + 2])[0]
                        g = (g + deltas[k]) & 0xFFFF if g else 0
                    if g:
                        cps.add(c)
        elif fmt == 12:
            for k in range(struct.unpack(">I", d[s + 12:s + 16])[0]):
                a, b, g = struct.unpack(">III", d[s + 16 + 12 * k:s + 28 + 12 * k])
                for c in range(a, b + 1):
                    if g + (c - a):
                        cps.add(c)
    return cps


def ranges(cps):
    out = []
    for c in sorted(cps):
        if out and out[-1][1] == c - 1:
            out[-1][1] = c
        else:
            out.append([c, c])
    return out


def main():
    fdir = sys.argv[1]
    cover = set(range(0x20, 0x7F))  # ASCII is always drawn (every SST face has it)
    for name in FONTS:
        cover |= cmap_of(os.path.join(fdir, name))
    ign = set()
    for a, b in IGNORABLE:
        ign |= set(range(a, b + 1))
    drawn = lambda s: all(ord(ch) in cover for ch in s)
    maps = {}
    for cp in range(0xA0, 0x110000):
        if cp in cover or cp in ign or 0xD800 <= cp <= 0xDFFF:
            continue
        ch = chr(cp)
        if unicodedata.category(ch) in ("Cn", "Co", "Cs"):
            continue
        to = MANUAL.get(cp) or unicodedata.normalize("NFKC", ch)
        if to == ch or not to or not drawn(to) or len(to.encode()) > len(ch.encode()) or "\n" in to:
            continue
        maps[cp] = to
    marks = [cp for cp in range(0x300, 0x110000) if cp not in cover and cp not in ign and cp not in maps
             and unicodedata.category(chr(cp)) in ("Mn", "Me")]
    box = "□" if 0x25A1 in cover else "?"
    rc, rm = ranges(cover), ranges(marks)
    o = []
    w = o.append
    w("// SPDX-License-Identifier: AGPL-3.0-or-later")
    w("// GENERATED by tools/font/glyph_cover.py from the PS5 system fonts' cmaps; do not edit.")
    w("// Fonts read: %s (Unicode %s)." % (", ".join(FONTS), unicodedata.unidata_version))
    w("//")
    w("// ovl37: the in-game overlay draws text with ShellUI labels in the PS5 system font. These fonts have")
    w("// no glyph for some code points names use: all 1024 \"fancy\" Mathematical Alphanumeric Symbols")
    w("// (U+1D400..1D7FF, bold/script/double-struck letters), Hebrew, Devanagari, Georgian, Armenian, small")
    w("// capitals, many dingbats... (deliverables-37/BUILD-LOG.md). glyph_fallback() makes such text")
    w("// deterministic and visible, one code point at a time:")
    w("//   1. drawn by one of the fonts (the union of their cmaps): kept;")
    w("//   2. an invisible format character (joiners, variation selectors, tags): kept;")
    w("//   3. a compatibility form of drawn text (Unicode NFKC, plus small capitals): replaced by it, never")
    w("//      longer in bytes (a fancy bold A becomes A, a circled 1 becomes 1, a script e becomes e);")
    w("//   4. an undrawn combining mark (the accents piled on \"zalgo\" text): dropped, its letter stays;")
    w("//   5. anything else: %s (U+25A1, a white square the fonts have), never nothing." % ("a white square" if box != "?" else "'?'"))
    w("// The union is an upper bound: ShellUI may not fall back to every one of these fonts.")
    w("#pragma once")
    w("#include <stddef.h>")
    w("#include <stdint.h>")
    w("")
    w("static const uint32_t glyph_cover_ranges[][2] = {")
    for i in range(0, len(rc), 6):
        w("    " + " ".join("{0x%X, 0x%X}," % (a, b) for a, b in rc[i:i + 6]))
    w("};")
    w("static const uint32_t glyph_mark_ranges[][2] = { // undrawn combining marks (rule 4)")
    for i in range(0, len(rm), 6):
        w("    " + " ".join("{0x%X, 0x%X}," % (a, b) for a, b in rm[i:i + 6]))
    w("};")
    w("static const uint32_t glyph_ignorable_ranges[][2] = {" + " ".join("{0x%X, 0x%X}," % r for r in IGNORABLE) + "};")
    w("typedef struct { uint32_t cp; char to[5]; } glyph_map;")
    w("static const glyph_map glyph_maps[] = { // rule 3, sorted by cp")
    items = sorted(maps.items())
    for i in range(0, len(items), 6):
        w("    " + " ".join("{0x%X, \"%s\"}," % (cp, "".join("\\x%02x" % b for b in to.encode())) for cp, to in items[i:i + 6]))
    w("};")
    w("#define GLYPH_BOX \"%s\"" % "".join("\\x%02x" % b for b in box.encode()))
    w("#define GLYPH_COUNT(a) (sizeof(a) / sizeof *(a))")
    w("")
    w("static inline int glyph_in(const uint32_t (*r)[2], size_t n, uint32_t cp)")
    w("{")
    w("    size_t lo = 0, hi = n;")
    w("    while (lo < hi) {")
    w("        const size_t mid = (lo + hi) / 2;")
    w("        if (cp < r[mid][0])")
    w("            hi = mid;")
    w("        else if (cp > r[mid][1])")
    w("            lo = mid + 1;")
    w("        else")
    w("            return 1;")
    w("    }")
    w("    return 0;")
    w("}")
    w("static inline int glyph_drawn(uint32_t cp)")
    w("{")
    w("    return cp < 0x80 || glyph_in(glyph_cover_ranges, GLYPH_COUNT(glyph_cover_ranges), cp);")
    w("}")
    w("static inline const char *glyph_map_of(uint32_t cp)")
    w("{")
    w("    size_t lo = 0, hi = GLYPH_COUNT(glyph_maps);")
    w("    while (lo < hi) {")
    w("        const size_t mid = (lo + hi) / 2;")
    w("        if (cp < glyph_maps[mid].cp)")
    w("            hi = mid;")
    w("        else if (cp > glyph_maps[mid].cp)")
    w("            lo = mid + 1;")
    w("        else")
    w("            return glyph_maps[mid].to;")
    w("    }")
    w("    return NULL;")
    w("}")
    w("")
    w("// What happened to the text (for the worker's log): how many code points were replaced, boxed or")
    w("// dropped, and the first one that was not drawn (0 when every one was).")
    w("typedef struct { unsigned mapped, boxed, dropped; uint32_t first; } glyph_report;")
    w("")
    w("// src (well-formed UTF-8, NUL-terminated: utf8_safe.h makes it so) into out, cap bytes with the NUL.")
    w("// The output is never longer than the input. Returns the output's length.")
    w("static inline size_t glyph_fallback(char *out, size_t cap, const char *src, glyph_report *rep)")
    w("{")
    w("    size_t at = 0;")
    w("    const unsigned char *p = (const unsigned char *)src;")
    w("    if (!cap)")
    w("        return 0;")
    w("    while (*p) {")
    w("        size_t len = *p < 0x80 ? 1 : *p < 0xe0 ? 2 : *p < 0xf0 ? 3 : 4;")
    w("        uint32_t cp = len == 1 ? *p : len == 2 ? *p & 0x1fu : len == 3 ? *p & 0x0fu : *p & 0x07u;")
    w("        for (size_t i = 1; i < len; i++) {")
    w("            if ((p[i] & 0xc0) != 0x80) { // not well-formed after all: copy the byte as is")
    w("                len = 1;")
    w("                cp = 0x20;")
    w("                break;")
    w("            }")
    w("            cp = cp << 6 | (p[i] & 0x3fu);")
    w("        }")
    w("        const char *put = (const char *)p;")
    w("        size_t n = len;")
    w("        if (cp >= 0x80 && !glyph_drawn(cp) && !glyph_in(glyph_ignorable_ranges, GLYPH_COUNT(glyph_ignorable_ranges), cp)) {")
    w("            const char *to = glyph_map_of(cp);")
    w("            if (rep && !rep->first)")
    w("                rep->first = cp;")
    w("            if (to) {")
    w("                put = to;")
    w("                n = 0;")
    w("                while (to[n])")
    w("                    n++;")
    w("                if (rep)")
    w("                    rep->mapped++;")
    w("            } else if (glyph_in(glyph_mark_ranges, GLYPH_COUNT(glyph_mark_ranges), cp)) {")
    w("                n = 0;")
    w("                if (rep)")
    w("                    rep->dropped++;")
    w("            } else {")
    w("                put = GLYPH_BOX;")
    w("                n = sizeof GLYPH_BOX - 1;")
    w("                if (rep)")
    w("                    rep->boxed++;")
    w("            }")
    w("        }")
    w("        if (at + n + 1 > cap)")
    w("            break;")
    w("        for (size_t i = 0; i < n; i++)")
    w("            out[at++] = put[i];")
    w("        p += len;")
    w("    }")
    w("    out[at] = 0;")
    w("    return at;")
    w("}")
    sys.stdout.write("\n".join(o) + "\n")
    sys.stderr.write("cover %d code points in %d ranges; %d mappings; %d undrawn marks in %d ranges; box %r\n" %
                     (len(cover), len(rc), len(maps), len(marks), len(rm), box))


if __name__ == "__main__":
    main()
