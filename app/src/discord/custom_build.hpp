// SPDX-License-Identifier: AGPL-3.0-or-later
// The installed app's custom-build marker (/app0/assets/BUILD-ID, docs/CUSTOM-BUILD.md):
// on a custom build the app never asks for, offers, starts or applies an upstream update,
// and its core fallback is only ever the core bundled in /app0/assets.
#pragma once

#include <cstdio>
#include <string>

#include "../../../src/build_id.h"

namespace discord
{

struct CustomBuild
{
    bool custom = false; // CUSTOM=1
    std::string id;      // BUILD_ID, "" when none
};

// Parsed from marker text (BUILD_ID=..., CUSTOM=1); the pure part, for tests.
inline CustomBuild custom_build_from(const char *text)
{
    char id[BUILD_ID_MAX];
    CustomBuild build;
    build.custom = build_id_parse(text, id, sizeof id) != 0;
    build.id = id;
    return build;
}

// Read once: the installed files do not change while the app runs. A stock build (no file)
// and the host build are not custom.
inline const CustomBuild &custom_build()
{
    static const CustomBuild build = [] {
        char text[512];
        std::size_t n = 0;
        if (FILE *f = std::fopen("/app0/" BUILD_ID_FILE, "rb"))
        {
            n = std::fread(text, 1, sizeof text - 1, f);
            std::fclose(f);
        }
        text[n] = 0;
        return custom_build_from(text);
    }();
    return build;
}

// What Settings shows instead of the update button.
inline std::string custom_build_line(const std::string &id)
{
    return "Custom build " + (id.empty() ? std::string("(no id)") : id) + " - upstream updates disabled";
}

} // namespace discord
