// ps5-discord - The shaper's atlas pages on the GPU (kept apart from
// shaper.cpp so the host text tests build without GL).
// SPDX-License-Identifier: AGPL-3.0-or-later

#include "gfx/gl_batch.hpp"
#include "gfx/shaper.hpp"

namespace hui::gfx
{

void Shaper::attach(GlBatch &batch)
{
    AtlasBackend backend;
    backend.create = [&batch](int size, const std::uint8_t *pixels) {
        return batch.create_font_texture(size, size, pixels);
    };
    backend.update = [&batch](std::uint32_t texture, int y, int rows, int size, const std::uint8_t *pixels) {
        batch.update_font_texture(texture, y, rows, size, pixels);
    };
    attach(std::move(backend));
}

void Shaper::upload(GlBatch &)
{
    upload();
}

} // namespace hui::gfx
