# UI fonts, licences and legal position

## Font chain (app/src/app/font_chain.hpp)
Baked Nunito Sans (OFL) first, then at runtime via HarfBuzz/stb_truetype: Noto Sans, Noto Emoji, Noto Sans Math,
Symbols, Symbols2, Hebrew, Arabic, Thai, Armenian, Georgian, Devanagari, Bengali, Tamil, Telugu, Kannada, Malayalam,
optional Noto Sans CJK SC (fetched by app/tools/fetch-cjk-font.sh, pinned by SHA-256, not committed), then DejaVu Sans.
A code point no face has draws one tofu box (U+25A1) and is reported once to the log.

## Licences
- Noto fonts, Nunito Sans, Noto Sans CJK: SIL Open Font License 1.1 (texts in app/assets/fonts/*LICENSE*).
- DejaVu Sans: Bitstream Vera licence (free to use/embed/redistribute; the name may not be used for modified versions).
- HarfBuzz: MIT. stb_truetype: public domain/MIT.

## Memory cap
The glyph cache is bounded (page count x page size, LRU eviction; the coverage test checks 2 pages of 256x256 stay
within budget while evicting). CJK is rasterised on demand, never preloaded.

## Legal position
Only the layout structure is matched. No gg sans, no Discord Blurple; the app uses its own accent colour and
OFL/MIT-licensed faces and icons.
