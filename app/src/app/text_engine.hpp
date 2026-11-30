// ps5-discord - Text beyond the baked fonts: HarfBuzz-shaped fallback faces.
// SPDX-License-Identifier: AGPL-3.0-or-later

#pragma once

#include <initializer_list>
#include <string>

#include "gfx/font.hpp"
#include "gfx/renderer.hpp"
#include "gfx/shaper.hpp"

namespace hui::app
{

// Loads the fallback faces (app/font_chain.hpp: Noto Sans, Noto Emoji, Noto
// Math/Symbols, script faces, Noto Sans CJK, DejaVu Sans, then the console's
// own fonts) into shaper, bounds its atlas cache, and lets every baked font
// fall back to it. Code points no face has are drawn as a box and logged once
// ("[TEXT] no font has U+XXXX"). Call shaper.upload(renderer.batch()) once
// per frame after composing and before presenting. Pass every baked font:
// one left out draws non-Latin text as boxes.
void attach_text_engine(gfx::Shaper &shaper, gfx::Renderer &renderer, const std::string &fonts_dir,
                        std::initializer_list<gfx::Font *> fonts);

} // namespace hui::app
