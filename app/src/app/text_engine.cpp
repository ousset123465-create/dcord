// ps5-discord - Text beyond the baked fonts: HarfBuzz-shaped fallback faces.
// SPDX-License-Identifier: AGPL-3.0-or-later

#include "app/text_engine.hpp"

#include <unordered_set>
#include <utility>
#include <vector>

#include "app/font_chain.hpp"
#include "core/save_file.hpp"
#include "platform/ps5/system.hpp"

namespace hui::app
{

namespace
{

// Once per code point: enough to name the script a font is missing for.
void log_missing(std::uint32_t codepoint)
{
    static std::unordered_set<std::uint32_t> seen;
    if (seen.size() < 512 && seen.insert(codepoint).second)
        sys::log("[TEXT] no font has U+%04X", static_cast<unsigned>(codepoint));
}

} // namespace

void attach_text_engine(gfx::Shaper &shaper, gfx::Renderer &renderer, const std::string &fonts_dir,
                        std::initializer_list<gfx::Font *> fonts)
{
    // A native title cannot list /preinst/common/font, so the console's own
    // CJK, Arabic and Thai fonts are named (as seen over FTP on 13.00). They
    // are read at runtime, never redistributed, and come after the shipped
    // open-licence faces (app/font_chain.hpp).
    const char *system[] = {"SSTJpPro-Regular.otf", "DFHEI5-SONY.ttf", "YoonGothicProSIE760.otf",
                            "SSTArabic-Roman.otf", "SSTThai-Roman.otf"};
    std::vector<std::pair<std::string, bool>> paths;
    for (const FallbackFont &font : fallback_chain())
        paths.emplace_back(fonts_dir + "/" + font.file, font.optional);
    for (const char *name : system)
        paths.emplace_back(std::string("/preinst/common/font/") + name, true);
    int loaded = 0;
    for (const auto &[path, optional] : paths)
    {
        std::string data;
        // 32 MiB: Noto Sans CJK is 16 MB, the console's own CJK faces about as much.
        if (save::read_file(path, &data, 32u << 20) && shaper.add_face(std::move(data)))
            ++loaded;
        else
            sys::log("[TEXT] fallback face %s %s", path.c_str(), optional ? "absent (optional)" : "failed");
    }
    sys::log("[TEXT] %d fallback faces loaded", loaded);
    // CJK and emoji stay bounded: at most 8 pages of 1024 x 1024 (8 MB), the
    // least recently drawn page reused when all are full.
    shaper.set_cache(1024, 8);
    shaper.attach(renderer.batch());
    gfx::set_missing_glyph_hook(&log_missing);
    for (gfx::Font *font : fonts)
        font->set_shaper(&shaper);
}

} // namespace hui::app
