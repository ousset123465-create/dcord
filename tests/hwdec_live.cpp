// SPDX-License-Identifier: AGPL-3.0-or-later
// Host test for hardware decode of live video as the default (app/src/discord/hwdec_live.hpp,
// app/src/discord/hwdec_sps.hpp). No PS5: a mock HwBackend stands in for libSceVideodec2.
//   SPS through the VUI (reorder gate), parameter sets by id, create failure, submit failure,
//   a fault (library dead), the no-output watchdog, the 10 s hang watch, a keyframe-less start,
//   a mid-stream restart (recreate, no Reset), page-out and end-of-stream destroy, bad frames,
//   the memory budget (concurrent decoders capped), and the downgrade after two failures.
// g++ -std=c++20 -Wall -Wextra -Werror -pthread -Iapp/src tests/hwdec_live.cpp
#include "discord/hwdec_live.hpp"

#include <cassert>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace vdec = hui::vdec;

static int cases;
#define CASE(name) (std::printf("ok %s\n", name), ++cases)

// ---- building real H.264 parameter sets -------------------------------------------------------
struct BitWriter
{
    std::vector<std::uint8_t> bytes;
    unsigned bit = 0;
    void u1(unsigned b)
    {
        if (bit == 0)
            bytes.push_back(0);
        if (b)
            bytes.back() |= static_cast<std::uint8_t>(0x80u >> bit);
        bit = (bit + 1) & 7;
    }
    void u(unsigned k, std::uint32_t v)
    {
        for (int i = static_cast<int>(k) - 1; i >= 0; --i)
            u1((v >> i) & 1u);
    }
    void ue(std::uint32_t v)
    {
        const std::uint32_t x = v + 1;
        unsigned len = 0;
        while ((x >> len) > 1)
            ++len;
        for (unsigned i = 0; i < len; ++i)
            u1(0);
        u(len + 1, x);
    }
    void trailing()
    {
        u1(1);
        while (bit)
            u1(0);
    }
};

// Annex-B NAL with emulation prevention.
static void put_nal(std::vector<std::uint8_t> &out, std::uint8_t header, const std::vector<std::uint8_t> &rbsp)
{
    const std::uint8_t sc[4] = {0, 0, 0, 1};
    out.insert(out.end(), sc, sc + 4);
    out.push_back(header);
    unsigned zeros = 0;
    for (std::uint8_t b : rbsp)
    {
        if (zeros >= 2 && b <= 3)
        {
            out.push_back(3);
            zeros = 0;
        }
        out.push_back(b);
        zeros = b ? 0 : zeros + 1;
    }
}

struct SpsSpec
{
    unsigned profile = 100, constraints = 0, level = 31, id = 0;
    unsigned w_mbs = 80, h_mbs = 45; // 1280x720
    unsigned bit_depth = 8;
    bool vui = true, restriction = true;
    unsigned reorder = 0;
    bool timing = true;
};

static std::vector<std::uint8_t> sps_rbsp(const SpsSpec &s)
{
    BitWriter b;
    b.u(8, s.profile);
    b.u(8, s.constraints);
    b.u(8, s.level);
    b.ue(s.id);
    if (s.profile == 100)
    {
        b.ue(1);                 // chroma_format_idc 4:2:0
        b.ue(s.bit_depth - 8);   // luma
        b.ue(s.bit_depth - 8);   // chroma
        b.u1(0);                 // qpprime
        b.u1(0);                 // no scaling matrix
    }
    b.ue(0);       // log2_max_frame_num_minus4
    b.ue(2);       // poc type 2
    b.ue(1);       // max_num_ref_frames
    b.u1(0);       // gaps
    b.ue(s.w_mbs - 1);
    b.ue(s.h_mbs - 1);
    b.u1(1);       // frame_mbs_only
    b.u1(1);       // direct_8x8
    b.u1(0);       // no cropping
    b.u1(s.vui);
    if (s.vui)
    {
        b.u1(0); // aspect
        b.u1(0); // overscan
        b.u1(1); // video signal type
        b.u(3, 5);
        b.u1(0);
        b.u1(1); // colour description
        b.u(8, 1);
        b.u(8, 1);
        b.u(8, 1);
        b.u1(0); // chroma loc
        b.u1(s.timing);
        if (s.timing)
        {
            b.u(32, 1);
            b.u(32, 60);
            b.u1(0);
        }
        b.u1(0); // nal hrd
        b.u1(0); // vcl hrd
        b.u1(0); // pic_struct
        b.u1(s.restriction);
        if (s.restriction)
        {
            b.u1(1);
            b.ue(2);
            b.ue(1);
            b.ue(16);
            b.ue(16);
            b.ue(s.reorder);
            b.ue(1 + s.reorder);
        }
    }
    b.trailing();
    return b.bytes;
}

static std::vector<std::uint8_t> pps_rbsp(unsigned pps_id = 0, unsigned sps_id = 0)
{
    BitWriter b;
    b.ue(pps_id);
    b.ue(sps_id);
    b.u1(0);
    b.u1(0);
    b.ue(0);
    b.ue(0);
    b.ue(0);
    b.u1(0);
    b.u(2, 0);
    b.ue(0); // pic_init_qp_minus26 (se 0)
    b.ue(0); // pic_init_qs_minus26
    b.ue(0); // chroma_qp_index_offset
    b.u1(1);
    b.u1(0);
    b.u1(0);
    b.trailing();
    return b.bytes;
}

static std::vector<std::uint8_t> key_unit(const SpsSpec &s, bool with_params = true)
{
    std::vector<std::uint8_t> u;
    if (with_params)
    {
        put_nal(u, 0x67, sps_rbsp(s));
        put_nal(u, 0x68, pps_rbsp(0, s.id));
    }
    put_nal(u, 0x65, {0x88, 0x84, 0x00, 0x33, 0xff});
    return u;
}
static std::vector<std::uint8_t> p_unit() { std::vector<std::uint8_t> u; put_nal(u, 0x41, {0x9a, 0x02, 0x04}); return u; }

// ---- the mock decoder ----------------------------------------------------------------------------
struct MockBackend final : vdec::HwBackend
{
    bool open_ = false, dead_ = false;
    unsigned mw = 0, mh = 0;
    std::vector<std::string> ops;
    std::vector<std::uint64_t> held;
    int open_rc = 0;           // != 0: open refused
    int decode_rc = 0;         // != 0: every decode returns it
    bool fault_next = false;   // the next decode faults (dead)
    bool no_output = false;    // decodes accepted, never a picture
    bool error_pictures = false;
    std::vector<std::uint8_t> first_unit; // bytes of the first decode after each open
    bool want_first = false;
    std::uint8_t px[64 * 48 * 3 / 2] = {};

    int open(unsigned w, unsigned h, std::string *why) override
    {
        ops.push_back("open " + std::to_string(w) + "x" + std::to_string(h));
        if (open_rc)
        {
            if (why)
                *why = "refused";
            return open_rc;
        }
        open_ = true;
        mw = w, mh = h;
        held.clear();
        want_first = true;
        return 0;
    }
    bool is_open() const override { return open_ && !dead_; }
    unsigned max_w() const override { return mw; }
    unsigned max_h() const override { return mh; }
    void pic(std::uint64_t pts, vdec::HwPicture *p)
    {
        std::memset(px, static_cast<int>(pts & 0xff), sizeof px);
        p->y = px;
        p->uv = px + 64 * 48;
        p->width = 64, p->height = 48, p->pitch = 64;
        p->error = error_pictures;
    }
    int decode(const std::uint8_t *au, std::size_t n, std::uint64_t pts, vdec::HwPicture *p) override
    {
        assert(open_ && !dead_); // never called half-open or dead
        ops.push_back("decode " + std::to_string(pts));
        if (want_first)
        {
            first_unit.assign(au, au + n);
            want_first = false;
        }
        if (fault_next)
        {
            dead_ = true;
            return vdec::kHwDead;
        }
        if (decode_rc)
            return decode_rc;
        if (no_output)
            return 0;
        held.push_back(pts);
        if (held.size() > 1)
        {
            pic(held.front(), p);
            held.erase(held.begin());
            return 1;
        }
        return 0;
    }
    int flush(vdec::HwPicture *p) override
    {
        assert(open_ && !dead_);
        ops.push_back("flush");
        if (held.empty() || no_output)
            return 0;
        pic(held.front(), p);
        held.erase(held.begin());
        return 1;
    }
    int reset() override
    {
        ops.push_back("reset");
        held.clear();
        return 0;
    }
    void close() override
    {
        if (dead_)
            return;
        if (open_)
            ops.push_back("close");
        open_ = false;
        held.clear();
    }
    bool dead() const override { return dead_; }
    std::uint64_t direct_bytes() const override { return 0; }
    std::uint64_t flexible_bytes() const override { return 0; }
    int count(const char *prefix) const
    {
        int k = 0;
        for (const std::string &o : ops)
            k += o.rfind(prefix, 0) == 0;
        return k;
    }
};

static std::uint64_t g_us = 0;
static std::uint64_t clock_us() { return g_us += 50; }

struct Logs
{
    std::vector<std::string> lines;
    vdec::HwLog fn()
    {
        return [this](const char *l) { lines.emplace_back(l); };
    }
    int count(const char *needle) const
    {
        int k = 0;
        for (const std::string &l : lines)
            k += l.find(needle) != std::string::npos;
        return k;
    }
};

// A stream: keeps the seq and the units' bytes alive while the session reads them.
struct Stream
{
    std::uint64_t seq = 0;
    std::uint32_t gen = 1;
    std::int64_t now = 1000;
    std::vector<std::uint64_t> got;
    vdec::HwFeeder::Sink sink()
    {
        return [this](const vdec::HwPicture &p, const vdec::HwFrameMeta &m) {
            assert(p.y[0] == static_cast<std::uint8_t>(m.seq & 0xff)); // the picture is its unit's
            got.push_back(m.seq);
        };
    }
    void send(vdec::HwStreamSession &s, const std::vector<std::uint8_t> &u, unsigned flags, unsigned w = 0,
              unsigned h = 0, std::int64_t step_ms = 33)
    {
        vfwd_hdr r{};
        r.seq = ++seq;
        r.gen = gen;
        r.flags = flags;
        r.au_len = static_cast<std::uint32_t>(u.size());
        r.at_us = seq * 1000;
        r.width = w, r.height = h;
        now += step_ms;
        s.feed(r, u.empty() ? nullptr : u.data(), now, sink());
    }
    void key(vdec::HwStreamSession &s, const SpsSpec &sp = {}, bool params = true, unsigned extra = 0)
    {
        send(s, key_unit(sp, params), VFWD_FLAG_KEY | extra, sp.w_mbs * 16, sp.h_mbs * 16);
    }
    void p(vdec::HwStreamSession &s, std::int64_t step_ms = 33) { send(s, p_unit(), 0, 0, 0, step_ms); }
    void eos(vdec::HwStreamSession &s)
    {
        send(s, {}, VFWD_FLAG_EOS);
    }
};

// ---- tests ---------------------------------------------------------------------------------------
static void test_sps_gate()
{
    SpsSpec s;
    std::vector<std::uint8_t> u = key_unit(s);
    vdec::AvcSps p;
    assert(vdec::avc_sps_parse(u.data(), u.size(), &p));
    assert(p.profile == 100 && p.width == 1280 && p.height == 720 && p.vui && p.bitstream_restriction &&
           p.max_num_reorder_frames == 0 && p.max_dec_frame_buffering == 1 && p.bit_depth_luma == 8);
    assert(vdec::hw_stream_gate(p).ok);
    s.reorder = 2;
    u = key_unit(s);
    assert(vdec::avc_sps_parse(u.data(), u.size(), &p) && p.max_num_reorder_frames == 2);
    assert(!vdec::hw_stream_gate(p).ok && std::strstr(vdec::hw_stream_gate(p).why, "reordering"));
    // High without bitstream_restriction: unknown, software. Constrained High: fine. Baseline: fine.
    s = SpsSpec{};
    s.restriction = false;
    u = key_unit(s);
    assert(vdec::avc_sps_parse(u.data(), u.size(), &p) && !p.bitstream_restriction && !vdec::hw_stream_gate(p).ok);
    s.constraints = 0x0c;
    u = key_unit(s);
    assert(vdec::avc_sps_parse(u.data(), u.size(), &p) && vdec::hw_stream_gate(p).ok);
    s = SpsSpec{};
    s.profile = 66;
    s.vui = false;
    u = key_unit(s);
    assert(vdec::avc_sps_parse(u.data(), u.size(), &p) && p.profile == 66 && vdec::hw_stream_gate(p).ok);
    // 10-bit, portrait, 4K: software.
    s = SpsSpec{};
    s.bit_depth = 10;
    u = key_unit(s);
    assert(vdec::avc_sps_parse(u.data(), u.size(), &p) && !vdec::hw_stream_gate(p).ok);
    s = SpsSpec{};
    s.w_mbs = 45, s.h_mbs = 80;
    u = key_unit(s);
    assert(vdec::avc_sps_parse(u.data(), u.size(), &p) && !vdec::hw_stream_gate(p).ok);
    s = SpsSpec{};
    s.w_mbs = 240, s.h_mbs = 135;
    u = key_unit(s);
    assert(vdec::avc_sps_parse(u.data(), u.size(), &p) && p.width == 3840 && !vdec::hw_stream_gate(p).ok);
    // 1080p (1088 coded): accepted.
    s = SpsSpec{};
    s.w_mbs = 120, s.h_mbs = 68;
    u = key_unit(s);
    assert(vdec::avc_sps_parse(u.data(), u.size(), &p) && p.width == 1920 && p.height == 1088 &&
           vdec::hw_stream_gate(p).ok);
    // Parameter sets by id: a bare IDR gets the cached SPS + PPS in front.
    vdec::ParamSets ps;
    std::vector<std::uint8_t> scratch;
    std::size_t n = 0;
    const std::vector<std::uint8_t> bare = key_unit(SpsSpec{}, false);
    assert(!ps.complete_key(bare.data(), bare.size(), &scratch, &n));
    const std::vector<std::uint8_t> full = key_unit(SpsSpec{});
    ps.learn(full.data(), full.size());
    const std::uint8_t *c = ps.complete_key(bare.data(), bare.size(), &scratch, &n);
    assert(c == scratch.data() && n == full.size() && std::memcmp(c, full.data(), n) == 0);
    assert(ps.complete_key(full.data(), full.size(), &scratch, &n) == full.data());
    CASE("SPS through the VUI: reorder 0 taken, reorder 2 / no restriction / 10-bit / portrait / 4K to software; "
         "SPS+PPS cached by id and put in front of a bare IDR");
}

static void test_create_failure_and_downgrade()
{
    MockBackend b;
    vdec::HwBudget budget;
    Logs log;
    vdec::HwDecodePolicy policy(log.fn());
    assert(policy.probe_once([](std::string *) { return 0; }) && policy.allowed(1) && !policy.allowed(0));
    vdec::HwStreamSession s("42", b, budget, log.fn(), {}, clock_us);
    Stream st;
    b.open_rc = static_cast<int>(0x80020003);
    st.key(s);
    assert(s.state() == vdec::HwSessionState::fallback && s.failures() == 1 && !b.is_open() && !budget.holds("42"));
    assert(log.count("hardware decode failed (decoder open failed)") == 1 && log.count("retry at the next keyframe") == 1);
    policy.note(s);
    assert(!policy.downgraded() && policy.allowed(1));
    st.p(s); // software until the next keyframe: nothing opened
    assert(b.count("open") == 1 && s.take_want_key());
    st.key(s); // the retry fails too: second failure
    assert(s.failures() == 2 && s.downgraded() && !b.is_open() && !budget.holds("42"));
    assert(log.count("no retry (failure 2 of 2)") == 1);
    policy.note(s);
    policy.note(s);
    assert(policy.downgraded() && !policy.allowed(1) && log.count("[HWDEC] downgrade:") == 1);
    b.open_rc = 0;
    st.key(s); // downgraded: never opened again
    assert(b.count("open") == 2);
    // the cached probe: one run, one line; unsound means never allowed
    int runs = 0;
    vdec::HwDecodePolicy bad(log.fn());
    auto probe = [&](std::string *why) { ++runs; *why = "sysmodule load rc=0x8002000a"; return -1; };
    assert(!bad.probe_once(probe) && !bad.probe_once(probe) && runs == 1 && !bad.allowed(2));
    assert(log.count("startup probe: unsound") == 1);
    CASE("create failure: one line, decoder closed, slot freed, software, retry at next key; second failure "
         "downgrades the launch (one line); probe cached");
}

static void test_one_failure_then_recovers()
{
    MockBackend b;
    vdec::HwBudget budget;
    Logs log;
    vdec::HwStreamSession s("7", b, budget, log.fn(), {}, clock_us);
    Stream st;
    b.open_rc = -1;
    st.key(s);
    assert(s.failures() == 1);
    b.open_rc = 0;
    st.key(s);
    assert(s.state() == vdec::HwSessionState::running && !s.serving()); // no picture yet: software still shown
    st.p(s);
    assert(s.serving() && st.got.size() == 1 && budget.holds("7"));
    for (int i = 0; i < 20; ++i)
        st.p(s);
    assert(st.got.size() == 21 && s.failures() == 1 && b.count("flush") == 0); // no Flush per frame
    CASE("one failure, then the next keyframe brings hardware back; serving only after the first picture; no Flush "
         "per frame");
}

static void test_submit_failure()
{
    {
        MockBackend b;
        vdec::HwBudget budget;
        Logs log;
        vdec::HwStreamSession s("1", b, budget, log.fn(), {}, clock_us);
        Stream st;
        st.key(s);
        st.p(s);
        assert(s.serving());
        b.decode_rc = static_cast<int>(0x811d0205);
        // each error makes the feeder wait for a key; keyframes keep coming and keep failing
        for (int i = 0; i < 31; ++i)
            st.key(s);
        assert(s.state() == vdec::HwSessionState::running && s.failures() == 0);
        st.key(s); // the 32nd error without a picture
        assert(s.state() == vdec::HwSessionState::fallback && !b.is_open() && !budget.holds("1"));
        assert(log.count("submit failed 32 times without a picture (last rc=0x811d0205)") == 1);
    }
    {
        // A fault inside Decode: the library is dead. Nothing more is called (no close), the slot stays
        // held (its memory is the library's), the stream is downgraded at once.
        MockBackend b;
        vdec::HwBudget budget;
        Logs log;
        vdec::HwStreamSession s("2", b, budget, log.fn(), {}, clock_us);
        Stream st;
        st.key(s);
        b.fault_next = true;
        const std::size_t ops = b.ops.size();
        st.p(s);
        assert(s.downgraded() && s.library_dead() && b.ops.size() == ops + 1 && budget.holds("2"));
        assert(log.count("decoder library dead, no retry") == 1);
        st.key(s);
        assert(b.ops.size() == ops + 1);
    }
    CASE("submit failure: 32 errors without a picture fall back (one line); a fault leaves the library alone and "
         "downgrades");
}

static void test_watchdog_and_hang()
{
    MockBackend b;
    vdec::HwBudget budget;
    Logs log;
    vdec::HwStreamSession s("3", b, budget, log.fn(), {}, clock_us);
    Stream st;
    b.no_output = true;
    st.key(s);
    for (int i = 0; i < 59; ++i) // 60 units at 33 ms: 1.95 s, under the limit
        st.p(s);
    assert(s.state() == vdec::HwSessionState::running);
    st.p(s);
    st.p(s); // 2.0 s with no picture
    assert(s.state() == vdec::HwSessionState::fallback && !b.is_open() && log.count("watchdog: no picture") == 1);
    // the next keyframe resets it with a fresh decoder
    b.no_output = false;
    st.key(s);
    st.p(s);
    assert(s.serving() && b.count("open") == 2);
    // tick() alone: the stream stops sending after two unanswered units -> the watchdog still fires
    MockBackend b2;
    vdec::HwStreamSession s2("4", b2, budget, log.fn(), {}, clock_us);
    Stream st2;
    b2.no_output = true;
    st2.key(s2);
    st2.p(s2);
    s2.tick(st2.now + 1000);
    assert(s2.state() == vdec::HwSessionState::running);
    s2.tick(st2.now + 2100);
    assert(s2.state() == vdec::HwSessionState::fallback);
    // a paused stream (one unit held by the depth-1 pipeline) is not a stuck decoder
    MockBackend b3;
    vdec::HwStreamSession s3("5", b3, budget, log.fn(), {}, clock_us);
    Stream st3;
    st3.key(s3);
    s3.tick(st3.now + 60000);
    assert(s3.state() == vdec::HwSessionState::running);
    // the hang watch: once, at 10 s
    vdec::HwHangWatch w;
    w.enter(5000);
    assert(!w.check(14999) && w.busy_ms(14999) == 9999 && w.check(15000) && !w.check(20000) && w.abandoned());
    w.leave();
    assert(w.busy_ms(30000) == 0);
    CASE("watchdog: no picture for 2 s over 2+ units falls back, the next key recovers; tick() fires it without "
         "units; a paused stream is not stuck; hang watch fires once at 10 s");
}

static void test_keyframe_less_start()
{
    MockBackend b;
    vdec::HwBudget budget;
    Logs log;
    vdec::HwStreamSession s("8", b, budget, log.fn(), {}, clock_us);
    Stream st;
    for (int i = 0; i < 5; ++i)
        st.p(s);
    assert(b.ops.empty() && s.skipped() == 5 && s.take_want_key() && !s.take_want_key());
    st.key(s, {}, false); // an IDR without SPS/PPS and none cached: cannot start
    st.key(s, {}, false);
    assert(b.ops.empty() && log.count("keyframe without SPS/PPS and none cached") == 1);
    st.key(s); // with them: starts
    st.p(s);
    assert(s.serving());
    s.stop("page-out");
    st.key(s, {}, false); // a bare IDR after a page-out: the cached SPS/PPS go in front
    const std::vector<std::uint8_t> full = key_unit(SpsSpec{});
    assert(b.count("open") == 2 && b.first_unit == full);
    CASE("keyframe-less start: P units skipped and a key asked for; a bare IDR waits for parameter sets; after a "
         "page-out a bare IDR starts with the cached ones");
}

static void test_restart_and_pageout()
{
    MockBackend b;
    vdec::HwBudget budget;
    Logs log;
    vdec::HwStreamSession s("9", b, budget, log.fn(), {}, clock_us);
    Stream st;
    st.key(s);
    for (int i = 0; i < 5; ++i)
        st.p(s);
    assert(st.got.size() == 5);
    // mid-stream restart (new generation, 1080p): drain, close, recreate; never Reset; not a failure
    st.gen = 2;
    SpsSpec big;
    big.w_mbs = 120, big.h_mbs = 68;
    st.key(s, big, true, VFWD_FLAG_RESTART);
    assert(st.got.size() == 6 && b.count("reset") == 0 && b.count("close") == 1 && b.ops.back() == "decode " +
                                                                                       std::to_string(st.seq));
    assert(b.mw == 1920 && b.mh == 1088 && s.failures() == 0);
    st.p(s);
    assert(st.got.size() == 7 && s.serving());
    // the sender switches to a reordering stream: closed, software, not a failure
    SpsSpec reo;
    reo.reorder = 1;
    st.key(s, reo);
    assert(s.state() == vdec::HwSessionState::ineligible && !b.is_open() && !budget.holds("9") && s.failures() == 0);
    assert(log.count("SPS declares reordering") == 1);
    st.key(s, reo); // same reason: no new line
    assert(log.count("SPS declares reordering") == 1);
    st.key(s); // back to reorder 0: hardware again
    st.p(s);
    assert(s.serving());
    // page-out: destroyed, slot back, not a failure; a P unit does not reopen; the next key does
    s.stop("page-out");
    assert(!b.is_open() && !budget.holds("9") && s.state() == vdec::HwSessionState::waiting_key && s.failures() == 0);
    assert(log.count("decoder closed (page-out)") == 1);
    const int opens = b.count("open");
    st.p(s);
    assert(b.count("open") == opens);
    st.key(s);
    st.p(s);
    // end of stream: the held picture drained out, then closed
    const std::size_t before = st.got.size();
    st.eos(s);
    assert(st.got.size() == before + 1 && !b.is_open() && !budget.holds("9") && s.state() == vdec::HwSessionState::waiting_key);
    CASE("mid-stream restart recreates (no Reset); a reordering SPS mid-stream goes to software; page-out and EOS "
         "destroy the decoder and free the slot, not failures");
}

static void test_bad_frames()
{
    MockBackend b;
    vdec::HwBudget budget;
    Logs log;
    vdec::HwStreamSession s("10", b, budget, log.fn(), {}, clock_us);
    Stream st;
    st.key(s);
    st.p(s);
    assert(s.serving());
    b.error_pictures = true;
    for (int i = 0; i < 7; ++i)
        st.p(s);
    assert(s.state() == vdec::HwSessionState::running);
    st.p(s);
    assert(s.state() == vdec::HwSessionState::fallback && log.count("bad frames: 8 error pictures in a row") == 1);
    CASE("bad frames: 8 error pictures in a row fall back");
}

static void test_budget()
{
    vdec::HwBudget budget; // 2 x 103 MiB, VLIVE_BUDGET 4: 2 decoders
    assert(budget.capacity() == 2);
    assert(vdec::HwBudget(10 * vdec::kHwDecoderReserve).capacity() == VLIVE_BUDGET);
    Logs log;
    MockBackend b1, b2, b3;
    vdec::HwStreamSession s1("a", b1, budget, log.fn(), {}, clock_us), s2("b", b2, budget, log.fn(), {}, clock_us),
        s3("c", b3, budget, log.fn(), {}, clock_us);
    Stream t1, t2, t3;
    t1.key(s1);
    t2.key(s2);
    t3.key(s3);
    assert(b1.is_open() && b2.is_open() && !b3.is_open() && budget.in_use() == 2);
    assert(log.count("no decoder slot (2 of 2 in use, 103 MiB each)") == 1 && s3.failures() == 0);
    t3.key(s3); // still none: no new line
    assert(log.count("no decoder slot") == 1);
    s1.stop("page-out");
    t3.key(s3);
    assert(b3.is_open() && budget.holds("c") && !budget.holds("a"));
    CASE("budget: 103 MiB per decoder, at most min(VLIVE_BUDGET, bytes / reserve); a third stream stays on "
         "software until a slot frees");
}

int main()
{
    test_sps_gate();
    test_create_failure_and_downgrade();
    test_one_failure_then_recovers();
    test_submit_failure();
    test_watchdog_and_hang();
    test_keyframe_less_start();
    test_restart_and_pageout();
    test_bad_frames();
    test_budget();
    std::printf("hwdec-live-test: all %d cases passed\n", cases);
    return 0;
}
