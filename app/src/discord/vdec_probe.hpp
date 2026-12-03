// ps5-discord - Hardware video decoder probe, stage 1 (feasibility only).
// SPDX-License-Identifier: AGPL-3.0-or-later
//
// Can a registered app module reach libSceVideodec2, which an elfldr payload cannot (decode
// fails there with errno 5200)? Stage 1 answers only the first part. It loads the sysmodule,
// opens the library, resolves six functions BY NAME and calls exactly one of them,
// sceVideodec2QueryComputeMemoryInfo, which only reports a size. It allocates nothing, creates
// no compute queue or decoder and decodes nothing. Stage 2 comes only after these numbers look sane.
//
// Struct layout and ids: the hardware-verified ProsperoLight transcription (sce_videodec2.h,
// videodec2-abi.md). A wrong layout can fault the console's library instead of returning an
// error, and a fault in the query ends the app: so every step is logged, and flushed, BEFORE it
// runs. The last line in the log is then the step that faulted.
//
// Pure: everything that touches the system comes in through Platform, so the host test runs
// every path with stubs (tests/vdec_probe.cpp). The PS5 side is app/src/platform/ps5/vdec_probe.cpp.
#pragma once

#include <cctype>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>

namespace hui::vdec
{

inline constexpr std::uint16_t kSysmoduleVideodec2 = 0x00CF; // SCE_SYSMODULE_VIDEODEC2 (207)
inline constexpr const char *kLibrary = "libSceVideodec2.sprx";

// SceVideodec2ComputeMemoryInfo: zero it, then size = sizeof. cpu_gpu_size is the output.
struct ComputeMemoryInfo
{
    std::uint64_t size;
    std::uint64_t cpu_gpu_size;
    void *cpu_gpu;
};
static_assert(sizeof(ComputeMemoryInfo) == 24, "SceVideodec2ComputeMemoryInfo is 24 bytes");
static_assert(offsetof(ComputeMemoryInfo, cpu_gpu_size) == 8 && offsetof(ComputeMemoryInfo, cpu_gpu) == 16,
              "SceVideodec2ComputeMemoryInfo field offsets");

using QueryComputeFn = std::int32_t (*)(ComputeMemoryInfo *);

// Resolved and logged; only the first is ever called in stage 1.
inline constexpr const char *kSymbols[] = {
    "sceVideodec2QueryComputeMemoryInfo", "sceVideodec2AllocateComputeQueue",
    "sceVideodec2QueryDecoderMemoryInfo", "sceVideodec2CreateDecoder",
    "sceVideodec2Decode",                 "sceVideodec2DeleteDecoder",
};
inline constexpr std::size_t kSymbolCount = sizeof kSymbols / sizeof *kSymbols;

// What the probe needs from the system.
struct Platform
{
    virtual ~Platform() = default;
    virtual int load_sysmodule(std::uint16_t id) = 0;
    // The library's handle (>= 0) or a negative error code; *path = what was opened.
    virtual int open_library(std::string *path) = 0;
    virtual int dlsym(int handle, const char *symbol, void **address) = 0;
    virtual std::uintptr_t core_dlsym(const char *library, const char *symbol) = 0;
    // One finished line, no newline. Must be on disk before it returns: the next step may fault.
    virtual void emit(const char *line) = 0;
};

enum class Outcome
{
    module_unavailable, // sysmodule load failed and the library did not open: nothing resolved
    query_unresolved,   // the query function was not found: nothing called
    query_failed,       // the query returned non-zero
    query_ok,           // rc 0: cpu_gpu_size logged
};

inline const char *outcome_name(Outcome o)
{
    switch (o)
    {
    case Outcome::module_unavailable:
        return "module_unavailable";
    case Outcome::query_unresolved:
        return "query_unresolved";
    case Outcome::query_failed:
        return "query_failed";
    case Outcome::query_ok:
        return "query_ok";
    }
    return "unknown";
}

namespace detail
{
inline void emitf(Platform &p, const char *format, ...) __attribute__((format(printf, 2, 3)));
inline void emitf(Platform &p, const char *format, ...)
{
    char line[320];
    va_list args;
    va_start(args, format);
    const int n = std::vsnprintf(line, sizeof line, format, args);
    va_end(args);
    if (n >= 0)
        p.emit(line);
}
} // namespace detail

// The vdec_probe pref from its file's text: "vdec_probe <n>" (as the core's prefs files) or a bare
// "<n>". Missing, unreadable or out of range (0..1): 0, off.
inline int parse_pref(const std::string &text)
{
    const char *at = text.c_str();
    if (text.rfind("vdec_probe", 0) == 0)
        at += 10;
    while (std::isspace(static_cast<unsigned char>(*at)))
        ++at;
    if (*at < '0' || *at > '9')
        return 0;
    char *end = nullptr;
    const long v = std::strtol(at, &end, 10);
    while (std::isspace(static_cast<unsigned char>(*end)))
        ++end;
    return *end == 0 && v >= 0 && v <= 1 ? static_cast<int>(v) : 0;
}

// Stage 1, start to end, on the calling thread. build: the app's version string (for the log).
inline Outcome run(Platform &p, const char *build)
{
    using detail::emitf;
    emitf(p, "vdec-probe start stage=1 build=%s", build && *build ? build : "unknown");

    // 1. The sysmodule. rc 0 is loaded (a second load of a loaded module also counts).
    emitf(p, "vdec-probe step=sysmodule id=0x%04x calling", kSysmoduleVideodec2);
    const int load_rc = p.load_sysmodule(kSysmoduleVideodec2);
    emitf(p, "vdec-probe step=sysmodule id=0x%04x rc=0x%08x", kSysmoduleVideodec2, static_cast<unsigned>(load_rc));

    // 2. The library handle, as the app's other system libraries (sce_module.hpp).
    std::string path;
    emitf(p, "vdec-probe step=library calling");
    const int handle = p.open_library(&path);
    emitf(p, "vdec-probe step=library path=%s rc=0x%08x", path.empty() ? "-" : path.c_str(),
          static_cast<unsigned>(handle));
    // Any other non-zero load code is accepted only if the library is in the process anyway.
    if (load_rc != 0 && handle < 0)
    {
        emitf(p, "vdec-probe done result=%s", outcome_name(Outcome::module_unavailable));
        return Outcome::module_unavailable;
    }

    // 3. Resolution by name: this process's dlsym first, then the core (sce_module.hpp resolve()).
    void *found[kSymbolCount] = {};
    for (std::size_t i = 0; i < kSymbolCount; ++i)
    {
        void *local = nullptr;
        int dlsym_rc = -1;
        if (handle >= 0)
            dlsym_rc = p.dlsym(handle, kSymbols[i], &local);
        std::uintptr_t core = 0;
        const bool by_dlsym = handle >= 0 && dlsym_rc == 0 && local;
        if (!by_dlsym)
            core = p.core_dlsym(kLibrary, kSymbols[i]);
        found[i] = by_dlsym ? local : reinterpret_cast<void *>(core);
        char rc_text[16];
        if (handle >= 0)
            std::snprintf(rc_text, sizeof rc_text, "0x%08x", static_cast<unsigned>(dlsym_rc));
        else
            std::snprintf(rc_text, sizeof rc_text, "skipped");
        emitf(p, "vdec-probe step=resolve sym=%s dlsym_rc=%s dlsym_addr=0x%llx core_addr=0x%llx found=%d via=%s",
              kSymbols[i], rc_text, static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(local)),
              static_cast<unsigned long long>(core), found[i] ? 1 : 0,
              by_dlsym ? "dlsym" : (core ? "core" : "none"));
    }
    if (!found[0])
    {
        emitf(p, "vdec-probe done result=%s", outcome_name(Outcome::query_unresolved));
        return Outcome::query_unresolved;
    }

    // 4. The one call. Nothing else is called; nothing is allocated, whatever it answers.
    ComputeMemoryInfo info{};
    info.size = sizeof info;
    emitf(p, "vdec-probe step=query sym=%s size=%llu calling", kSymbols[0],
          static_cast<unsigned long long>(info.size));
    const std::int32_t rc = reinterpret_cast<QueryComputeFn>(found[0])(&info);
    Outcome outcome;
    if (rc != 0)
    {
        emitf(p, "vdec-probe step=query rc=0x%08x", static_cast<unsigned>(rc));
        outcome = Outcome::query_failed;
    }
    else
    {
        emitf(p, "vdec-probe step=query rc=0x%08x cpu_gpu_size=%llu (0x%llx) size_after=%llu", static_cast<unsigned>(rc),
              static_cast<unsigned long long>(info.cpu_gpu_size), static_cast<unsigned long long>(info.cpu_gpu_size),
              static_cast<unsigned long long>(info.size));
        outcome = Outcome::query_ok;
    }
    // 5. Stop.
    emitf(p, "vdec-probe done result=%s", outcome_name(outcome));
    return outcome;
}

} // namespace hui::vdec
