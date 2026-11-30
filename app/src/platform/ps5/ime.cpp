// ps5-discord - The system keyboard (IME dialog).
// SPDX-License-Identifier: AGPL-3.0-or-later
//
// The SDK ships the libSceImeDialog stub but no header; the parameter block
// follows the console's (PS4-era) layout, as homebrew SDKs document it.

#include "gfx/utf8.hpp"
#include "platform/ps5/ime.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include "platform/ps5/sce_module.hpp"
#include "platform/ps5/system.hpp"

namespace
{

using hui::ps5::resolve;

struct ImeDialogParam
{
    std::int32_t user_id;
    std::int32_t type; // 0: default text
    std::uint64_t supported_languages; // 0: all
    std::int32_t enter_label; // 0: default
    std::int32_t input_method; // 0: default
    void *filter;
    std::uint32_t option;
    std::uint32_t max_text_length;
    char16_t *input_text_buffer;
    float pos_x;
    float pos_y;
    std::int32_t horizontal_alignment; // 1: centre
    std::int32_t vertical_alignment;   // 1: centre
    const char16_t *placeholder;
    const char16_t *title;
    std::int8_t reserved[16];
};
static_assert(sizeof(ImeDialogParam) == 96, "IME dialog parameter layout");

struct ImeDialogResult
{
    std::int32_t end_status; // 0: OK, 1: cancelled, 2: aborted
    std::int8_t reserved[12];
};

extern "C"
{
    int sceSysmoduleLoadModule(std::uint16_t id);
    int sceKernelLoadStartModule(const char *path, std::size_t argc, const void *argv, std::uint32_t flags,
                                 void *option, int *result);
    const char *sceKernelGetFsSandboxRandomWord();
}

// The dialog's functions, resolved at run time: a native title does not get
// libSceImeDialog loaded for it (calling the bare import jumped to 0).
struct ImeApi
{
    int (*common_init)() = nullptr; // sceCommonDialogInitialize, needed before any dialog
    int (*init)(const ImeDialogParam *, void *) = nullptr;
    int (*status)() = nullptr; // 1: running, 2: finished
    int (*result)(ImeDialogResult *) = nullptr;
    int (*term)() = nullptr;
    bool ok() const
    {
        return common_init && init && status && result && term;
    }
};

// Kept once found; looked for again on the next open until then (the core may
// not be up yet).
const ImeApi &ime_api()
{
    static ImeApi api;
    if (api.ok())
        return api;
    constexpr std::uint16_t kImeDialogModule = 0x0096; // SCE_SYSMODULE_IME_DIALOG
    const int sys_rc = sceSysmoduleLoadModule(kImeDialogModule);
    // System libraries sit under the title's sandbox, not /system.
    const std::string dir = std::string("/") + sceKernelGetFsSandboxRandomWord() + "/common/lib/";
    const int common = sceKernelLoadStartModule((dir + "libSceCommonDialog.sprx").c_str(), 0, nullptr, 0, nullptr,
                                                nullptr);
    const int ime = sceKernelLoadStartModule((dir + "libSceImeDialog.sprx").c_str(), 0, nullptr, 0, nullptr, nullptr);
    ImeApi a;
    resolve(common, "libSceCommonDialog.sprx", "sceCommonDialogInitialize", a.common_init);
    resolve(ime, "libSceImeDialog.sprx", "sceImeDialogInit", a.init);
    resolve(ime, "libSceImeDialog.sprx", "sceImeDialogGetStatus", a.status);
    resolve(ime, "libSceImeDialog.sprx", "sceImeDialogGetResult", a.result);
    resolve(ime, "libSceImeDialog.sprx", "sceImeDialogTerm", a.term);
    hui::sys::log("[IME] sysmodule=0x%08x common=0x%x ime=0x%x found=%d%d%d%d%d", static_cast<unsigned>(sys_rc),
                  static_cast<unsigned>(common), static_cast<unsigned>(ime), !!a.common_init, !!a.init, !!a.status,
                  !!a.result, !!a.term);
    if (a.ok())
    {
        const int rc = a.common_init();
        hui::sys::log("[IME] common dialog init=0x%08x", static_cast<unsigned>(rc));
        api = a;
    }
    return api;
}

// UTF-8 to UTF-16 and back, enough for chat text (surrogate pairs included).
std::size_t to_utf16(const std::string &in, char16_t *out, std::size_t cap)
{
    std::size_t n = 0;
    for (std::size_t i = 0; i < in.size() && n + 2 < cap;)
    {
        // Strict decoding: ill-formed bytes become U+FFFD instead of garbage units.
        std::uint32_t cp = hui::gfx::utf8::decode(in, &i);
        if (cp >= 0x10000)
        {
            cp -= 0x10000;
            out[n++] = static_cast<char16_t>(0xd800 + (cp >> 10));
            out[n++] = static_cast<char16_t>(0xdc00 + (cp & 0x3ff));
        }
        else
            out[n++] = static_cast<char16_t>(cp);
    }
    out[n] = 0;
    return n;
}

std::string to_utf8(const char16_t *in)
{
    std::string out;
    for (std::size_t i = 0; in[i]; ++i)
    {
        std::uint32_t cp = in[i];
        if (cp >= 0xd800 && cp < 0xdc00 && in[i + 1] >= 0xdc00 && in[i + 1] < 0xe000)
            cp = 0x10000 + ((cp - 0xd800) << 10) + (in[++i] - 0xdc00);
        hui::gfx::utf8::encode(cp, &out); // a lone surrogate becomes U+FFFD
    }
    return out;
}

} // namespace

namespace hui::ps5
{

bool Ime::open(int user_id, const std::string &title, const std::string &initial)
{
    if (state_ == State::open)
        return false;
    to_utf16(initial, buffer_, sizeof buffer_ / sizeof buffer_[0]);
    to_utf16(title, title_, sizeof title_ / sizeof title_[0]);
    ImeDialogParam param{};
    param.user_id = user_id;
    param.max_text_length = 2000; // Discord's limit for a message
    param.input_text_buffer = buffer_;
    param.pos_x = 960.0f;
    param.pos_y = 540.0f;
    param.horizontal_alignment = 1;
    param.vertical_alignment = 1;
    param.title = title_;
    const ImeApi &api = ime_api();
    if (!api.ok())
        return false;
    const int rc = api.init(&param, nullptr);
    sys::log("[IME] open rc=0x%08x", static_cast<unsigned>(rc));
    if (rc < 0)
        return false;
    state_ = State::open;
    return true;
}

Ime::State Ime::poll()
{
    if (state_ != State::open)
    {
        const State out = state_;
        if (out == State::done || out == State::cancelled)
            state_ = State::idle; // reported once
        return out;
    }
    const ImeApi &api = ime_api();
    if (api.status() != 2)
        return State::open;
    ImeDialogResult result{};
    api.result(&result);
    api.term();
    text_ = to_utf8(buffer_);
    state_ = State::idle;
    return result.end_status == 0 ? State::done : State::cancelled;
}

} // namespace hui::ps5
