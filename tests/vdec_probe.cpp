// SPDX-License-Identifier: AGPL-3.0-or-later
// The videodec2 stage-1 probe (app/src/discord/vdec_probe.hpp) with a stubbed platform: module
// load fails, a symbol is missing, the query returns an error, the query returns a size. Each path
// logs and returns; the five functions stage 1 only resolves are never called. Plus the pref parser.
#include "discord/vdec_probe.hpp"

#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

using namespace hui;

namespace
{

// Stand-in for the five functions stage 1 resolves but must never call.
extern "C" int forbidden_fn()
{
    std::fprintf(stderr, "FAIL: a function stage 1 must not call was called\n");
    std::abort();
}

struct Stub final : vdec::Platform
{
    int load_rc = 0;
    int handle = 7;
    std::vector<std::string> missing; // symbols neither dlsym nor the core finds
    bool dlsym_finds = true;          // false: only the core finds them (a native title on 13.00)
    vdec::QueryComputeFn query = nullptr;
    std::vector<std::string> lines;
    int dlsym_calls = 0, core_calls = 0;

    int load_sysmodule(std::uint16_t id) override
    {
        assert(id == 0x00CF);
        return load_rc;
    }
    int open_library(std::string *path) override
    {
        *path = "/sandbox/common/lib/libSceVideodec2.sprx";
        return handle;
    }
    void *address_of(const char *symbol) const
    {
        for (const std::string &m : missing)
            if (m == symbol)
                return nullptr;
        if (std::strcmp(symbol, vdec::kSymbols[0]) == 0)
            return reinterpret_cast<void *>(query);
        return reinterpret_cast<void *>(&forbidden_fn);
    }
    int dlsym(int h, const char *symbol, void **address) override
    {
        assert(h == handle);
        ++dlsym_calls;
        *address = dlsym_finds ? address_of(symbol) : nullptr;
        return *address ? 0 : static_cast<int>(0x80020002);
    }
    std::uintptr_t core_dlsym(const char *library, const char *symbol) override
    {
        assert(std::strcmp(library, "libSceVideodec2.sprx") == 0);
        ++core_calls;
        return reinterpret_cast<std::uintptr_t>(address_of(symbol));
    }
    void emit(const char *line) override
    {
        lines.emplace_back(line);
    }
    bool has(const char *needle) const
    {
        for (const std::string &l : lines)
            if (l.find(needle) != std::string::npos)
                return true;
        return false;
    }
    void print(const char *title) const
    {
        std::printf("--- %s\n", title);
        for (const std::string &l : lines)
            std::printf("  %s\n", l.c_str());
    }
};

Stub *g_current = nullptr;
int g_query_calls = 0;

// The "calling" line is out before the call: if the call kills the console, it is the last line.
void check_calling_line()
{
    ++g_query_calls;
    assert(g_current && !g_current->lines.empty());
    assert(g_current->lines.back() == "vdec-probe step=query sym=sceVideodec2QueryComputeMemoryInfo size=24 calling");
}
std::int32_t query_size(vdec::ComputeMemoryInfo *info)
{
    check_calling_line();
    assert(info->size == 24 && info->cpu_gpu_size == 0 && info->cpu_gpu == nullptr); // zeroed, size set
    info->cpu_gpu_size = 0x24000;
    return 0;
}
std::int32_t query_error(vdec::ComputeMemoryInfo *)
{
    check_calling_line();
    return static_cast<std::int32_t>(0x811d0200);
}

vdec::Outcome run(Stub &s)
{
    g_current = &s;
    g_query_calls = 0;
    const vdec::Outcome o = vdec::run(s, "test");
    assert(s.lines.front() == "vdec-probe start stage=1 build=test");
    assert(s.lines.back() == std::string("vdec-probe done result=") + vdec::outcome_name(o));
    for (const std::string &l : s.lines)
        assert(l.rfind("vdec-probe ", 0) == 0);
    return o;
}

} // namespace

int main()
{
    // 1. Module load fails and the library does not open: nothing resolved, nothing called.
    {
        Stub s;
        s.load_rc = static_cast<int>(0x805a1000);
        s.handle = static_cast<int>(0x80020002);
        assert(run(s) == vdec::Outcome::module_unavailable);
        s.print("module load fails");
        assert(s.has("step=sysmodule id=0x00cf rc=0x805a1000"));
        assert(s.has("step=library path=/sandbox/common/lib/libSceVideodec2.sprx rc=0x80020002"));
        assert(s.dlsym_calls == 0 && s.core_calls == 0 && g_query_calls == 0 && !s.has("step=resolve"));
    }
    // 2. A non-zero load code, but the library is in the process ("already loaded"): accepted.
    {
        Stub s;
        s.load_rc = 1;
        s.query = query_size;
        assert(run(s) == vdec::Outcome::query_ok && g_query_calls == 1);
        std::printf("--- load rc non-zero, library open: accepted, result query_ok\n");
    }
    // 3. The query symbol is missing: the other five are resolved and logged, nothing is called.
    {
        Stub s;
        s.missing = {vdec::kSymbols[0]};
        assert(run(s) == vdec::Outcome::query_unresolved && g_query_calls == 0);
        s.print("symbol missing");
        assert(s.has("sym=sceVideodec2QueryComputeMemoryInfo dlsym_rc=0x80020002 dlsym_addr=0x0 core_addr=0x0 "
                     "found=0 via=none"));
        for (std::size_t i = 1; i < vdec::kSymbolCount; ++i)
            assert(s.has((std::string("sym=") + vdec::kSymbols[i] + " dlsym_rc=0x00000000").c_str()));
        assert(s.dlsym_calls == 6 && s.core_calls == 1); // the core is asked only for what dlsym missed
    }
    // 4. dlsym finds nothing: every symbol through the core, as resolve() does.
    {
        Stub s;
        s.dlsym_finds = false;
        s.query = query_size;
        assert(run(s) == vdec::Outcome::query_ok);
        assert(s.dlsym_calls == 6 && s.core_calls == 6 && s.has("found=1 via=core"));
        std::printf("--- dlsym finds nothing: 6 of 6 through the core, result query_ok\n");
    }
    // 5. No handle but the module loaded: dlsym skipped, the core asked.
    {
        Stub s;
        s.handle = -1;
        s.query = query_size;
        assert(run(s) == vdec::Outcome::query_ok);
        assert(s.dlsym_calls == 0 && s.core_calls == 6 && s.has("dlsym_rc=skipped"));
        std::printf("--- no handle: dlsym skipped, the core asked, result query_ok\n");
    }
    // 6. The query returns an error: logged in hex, no size, stop.
    {
        Stub s;
        s.query = query_error;
        assert(run(s) == vdec::Outcome::query_failed && g_query_calls == 1);
        s.print("query returns an error");
        assert(s.has("step=query rc=0x811d0200") && !s.has("cpu_gpu_size"));
    }
    // 7. The query returns a size.
    {
        Stub s;
        s.query = query_size;
        assert(run(s) == vdec::Outcome::query_ok && g_query_calls == 1);
        s.print("query returns a size");
        assert(s.has("step=query rc=0x00000000 cpu_gpu_size=147456 (0x24000) size_after=24"));
        assert(s.lines.size() == 14); // start, sysmodule x2, library x2, 6 resolves, query x2, done
    }
    // 8. The pref file's text.
    {
        assert(vdec::parse_pref("vdec_probe 1\n") == 1 && vdec::parse_pref("1") == 1 && vdec::parse_pref("1\r\n") == 1);
        assert(vdec::parse_pref("vdec_probe 0") == 0 && vdec::parse_pref("") == 0 && vdec::parse_pref("2") == 0);
        assert(vdec::parse_pref("vdec_probe -1") == 0 && vdec::parse_pref("yes") == 0 && vdec::parse_pref("1 x") == 0);
        std::printf("--- pref parser: \"vdec_probe 1\" / \"1\" on; empty, 0, 2, -1, junk off\n");
    }
    std::printf("vdec-probe-test: all 8 cases PASS\n");
    return 0;
}
