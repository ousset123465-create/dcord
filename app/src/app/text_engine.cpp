// ps5-discord - Text beyond the baked fonts: HarfBuzz-shaped fallback faces.
// SPDX-License-Identifier: AGPL-3.0-or-later

#include "app/text_engine.hpp"

#include <fcntl.h>
#include <unistd.h>

#include <cstdint>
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

// Opens and closes: the same test the eager read made, without reading anything.
bool readable(const std::string &path)
{
    const int fd = ::open(path.c_str(), O_RDONLY);
    if (fd < 0)
        return false;
    ::close(fd);
    return true;
}

} // namespace

void attach_text_engine(gfx::Shaper &shaper, gfx::Renderer &renderer, const std::string &fonts_dir,
                        std::initializer_list<gfx::Font *> fonts)
{
    // A native title cannot list /preinst/common/font, so the console's own
    // CJK, Arabic and Thai fonts are named (as seen over FTP on 13.00). They
    // are read at runtime, never redistributed, and come after the shipped
    // open-licence faces (app/font_chain.hpp).
    struct System
    {
        const char *file;
        bool (*wanted)(std::uint32_t);
    };
    const System system[] = {{"SSTJpPro-Regular.otf", wants_cjk},
                             {"DFHEI5-SONY.ttf", wants_cjk},
                             {"YoonGothicProSIE760.otf", wants_cjk},
                             {"SSTArabic-Roman.otf", wants_arabic},
                             {"SSTThai-Roman.otf", wants_thai}};
    int loaded = 0, lazy = 0;
    const std::int64_t begin = sys::monotonic_us();
    for (const FallbackFont &font : fallback_chain())
    {
        const std::string path = fonts_dir + "/" + font.file;
        if (font.lazy != nullptr)
        {
            // Only checked for existence now (the CJK face is 16 MB): it is read when the
            // first code point it exists for is drawn.
            if (readable(path))
            {
                shaper.add_lazy_face(path, font.lazy);
                ++lazy;
            }
            else
                sys::log("[TEXT] fallback face %s %s", path.c_str(), font.optional ? "absent (optional)" : "failed");
            continue;
        }
        std::string data;
        if (save::read_file(path, &data, 32u << 20) && shaper.add_face(std::move(data)))
            ++loaded;
        else
            sys::log("[TEXT] fallback face %s %s", path.c_str(), font.optional ? "absent (optional)" : "failed");
    }
    for (const System &font : system)
    {
        const std::string path = std::string("/preinst/common/font/") + font.file;
        if (readable(path))
        {
            shaper.add_lazy_face(path, font.wanted);
            ++lazy;
        }
        else
            sys::log("[TEXT] fallback face %s absent (optional)", path.c_str());
    }
    sys::log("[TEXT] %d fallback faces loaded, %d lazy (read on first use), %lld ms", loaded, lazy,
             static_cast<long long>((sys::monotonic_us() - begin) / 1000));
    // CJK and emoji stay bounded: at most 8 pages of 1024 x 1024 (8 MB), the
    // least recently drawn page reused when all are full.
    shaper.set_cache(1024, 8);
    shaper.attach(renderer.batch());
    gfx::set_missing_glyph_hook(&log_missing);
    for (gfx::Font *font : fonts)
        font->set_shaper(&shaper);
}

} // namespace hui::app
