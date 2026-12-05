// ps5-discord - Which live streams the hardware decoder may take, and their parameter sets.
// SPDX-License-Identifier: AGPL-3.0-or-later
//
// Pure (no system calls); tests/hwdec_live.cpp runs it on the host.
//
// The gate (hw_stream_gate): libSceVideodec2's output carries no PTS, and HwFeeder pairs each
// picture with the unit it came from in decode order. That holds only when the stream never
// reorders. So the hardware decoder takes an H.264 stream only when its SPS says
// max_num_reorder_frames == 0 (VUI bitstream_restriction), or when the profile itself forbids
// B-frames (Baseline / Constrained Baseline, Constrained High). It must also be 8-bit 4:2:0
// progressive, at a size HwDecoder is configured for. Every other stream stays on the core's
// software decoder. The rule is EdGlantine's, proven on the console in EVO-PLAYER-PS5 (GPL-3.0):
// only the rule is taken, no code. HEVC is not wired in HwDecoder (AVC config only), so it never
// reaches this gate.
//
// The cache (ParamSets): SPS and PPS kept by id from every unit that carries them. A keyframe that
// arrives without them in-band (some senders send them once) gets the cached ones in front, so a
// decoder recreated after a fallback or a page-out can start at any IDR.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <map>
#include <string>
#include <vector>

namespace hui::vdec
{

// ---- Annex-B NAL scanning ----------------------------------------------------------------------
struct Nal
{
    std::size_t start = 0; // the start code
    std::size_t hdr = 0;   // the NAL header byte
    std::size_t end = 0;   // one past the last payload byte
    unsigned type = 0;
};

inline std::vector<Nal> annexb_nals(const std::uint8_t *p, std::size_t n)
{
    std::vector<Nal> out;
    if (!p)
        return out;
    std::size_t i = 0;
    auto next_start = [&](std::size_t from, std::size_t *sc_len) -> std::size_t {
        for (std::size_t k = from; k + 2 < n; ++k)
            if (p[k] == 0 && p[k + 1] == 0)
            {
                if (p[k + 2] == 1)
                {
                    *sc_len = 3;
                    return k;
                }
                if (k + 3 < n && p[k + 2] == 0 && p[k + 3] == 1)
                {
                    *sc_len = 4;
                    return k;
                }
            }
        *sc_len = 0;
        return n;
    };
    std::size_t sc = 0;
    i = next_start(0, &sc);
    while (i < n && sc)
    {
        Nal u;
        u.start = i;
        u.hdr = i + sc;
        std::size_t sc2 = 0;
        const std::size_t nx = next_start(u.hdr, &sc2);
        u.end = nx;
        while (u.end > u.hdr && p[u.end - 1] == 0 && nx < n) // trailing zeros belong to the next start code
            --u.end;
        if (u.hdr < u.end)
        {
            u.type = p[u.hdr] & 0x1f;
            out.push_back(u);
        }
        i = nx;
        sc = sc2;
    }
    return out;
}

inline std::uint32_t annexb_types(const std::uint8_t *p, std::size_t n)
{
    std::uint32_t m = 0;
    for (const Nal &u : annexb_nals(p, n))
        m |= 1u << u.type;
    return m;
}

// ---- the SPS, through the VUI's bitstream_restriction ---------------------------------------------
struct AvcSps
{
    unsigned profile = 0, constraints = 0, level = 0, id = 0;
    unsigned chroma_format_idc = 1, bit_depth_luma = 8, bit_depth_chroma = 8;
    bool frame_mbs_only = true;
    unsigned width = 0, height = 0; // after cropping
    bool vui = false, bitstream_restriction = false;
    unsigned max_num_reorder_frames = 0, max_dec_frame_buffering = 0;
};

namespace sps_detail
{
struct Bits
{
    const std::uint8_t *p;
    std::size_t n, pos = 0; // in bits
    bool bad = false;
    unsigned u1()
    {
        if (pos >= n * 8)
        {
            bad = true;
            return 0;
        }
        const unsigned b = (p[pos >> 3] >> (7 - (pos & 7))) & 1u;
        ++pos;
        return b;
    }
    std::uint32_t u(unsigned k)
    {
        std::uint32_t v = 0;
        for (unsigned i = 0; i < k; ++i)
            v = (v << 1) | u1();
        return v;
    }
    std::uint32_t ue()
    {
        unsigned zeros = 0;
        while (!bad && u1() == 0)
            if (++zeros > 31)
            {
                bad = true;
                return 0;
            }
        if (bad)
            return 0;
        return ((1u << zeros) - 1) + u(zeros);
    }
    std::int32_t se()
    {
        const std::uint32_t k = ue();
        return k & 1 ? static_cast<std::int32_t>((k + 1) / 2) : -static_cast<std::int32_t>(k / 2);
    }
};

inline void skip_scaling_list(Bits &b, int size)
{
    int last = 8, next = 8;
    for (int j = 0; j < size && !b.bad; ++j)
    {
        if (next != 0)
            next = (last + b.se() + 256) % 256;
        last = next == 0 ? last : next;
    }
}

inline void skip_hrd(Bits &b)
{
    const unsigned cpb = b.ue() + 1;
    if (cpb > 32)
    {
        b.bad = true;
        return;
    }
    b.u(4);
    b.u(4);
    for (unsigned i = 0; i < cpb && !b.bad; ++i)
    {
        b.ue();
        b.ue();
        b.u1();
    }
    b.u(5);
    b.u(5);
    b.u(5);
    b.u(5);
}

// The RBSP of one NAL (emulation prevention removed), header byte excluded.
inline std::vector<std::uint8_t> rbsp(const std::uint8_t *p, std::size_t hdr, std::size_t end)
{
    std::vector<std::uint8_t> out;
    out.reserve(end - hdr);
    unsigned zeros = 0;
    for (std::size_t i = hdr + 1; i < end; ++i)
    {
        if (zeros >= 2 && p[i] == 3)
        {
            zeros = 0;
            continue;
        }
        zeros = p[i] ? 0 : zeros + 1;
        out.push_back(p[i]);
    }
    return out;
}
} // namespace sps_detail

// One SPS NAL (p[hdr] is its header byte). true when it parsed whole.
inline bool avc_sps_parse_nal(const std::uint8_t *p, std::size_t hdr, std::size_t end, AvcSps *o)
{
    using namespace sps_detail;
    *o = AvcSps{};
    if (end <= hdr + 3 || (p[hdr] & 0x1f) != 7)
        return false;
    const std::vector<std::uint8_t> r = rbsp(p, hdr, end);
    Bits b{r.data(), r.size()};
    o->profile = b.u(8);
    o->constraints = b.u(8);
    o->level = b.u(8);
    o->id = b.ue();
    bool separate = false;
    switch (o->profile)
    {
    case 100: case 110: case 122: case 244: case 44: case 83: case 86: case 118: case 128: case 138: case 139:
    case 134: case 135:
        o->chroma_format_idc = b.ue();
        if (o->chroma_format_idc == 3)
            separate = b.u1();
        o->bit_depth_luma = 8 + b.ue();
        o->bit_depth_chroma = 8 + b.ue();
        b.u1();
        if (b.u1())
            for (int i = 0; i < (o->chroma_format_idc != 3 ? 8 : 12) && !b.bad; ++i)
                if (b.u1())
                    skip_scaling_list(b, i < 6 ? 16 : 64);
        break;
    default:
        break;
    }
    b.ue(); // log2_max_frame_num_minus4
    const unsigned poc = b.ue();
    if (poc == 0)
        b.ue();
    else if (poc == 1)
    {
        b.u1();
        b.se();
        b.se();
        const unsigned cycle = b.ue();
        if (cycle > 255)
            return false;
        for (unsigned i = 0; i < cycle && !b.bad; ++i)
            b.se();
    }
    o->max_dec_frame_buffering = b.ue(); // max_num_ref_frames: the inferred floor (overwritten by the VUI's)
    b.u1();
    const unsigned w_mbs = b.ue() + 1, h_units = b.ue() + 1;
    o->frame_mbs_only = b.u1();
    if (!o->frame_mbs_only)
        b.u1();
    b.u1();
    unsigned cl = 0, cr = 0, ct = 0, cb = 0;
    if (b.u1())
    {
        cl = b.ue();
        cr = b.ue();
        ct = b.ue();
        cb = b.ue();
    }
    if (b.bad || w_mbs > 1024 || h_units > 1024)
        return false;
    const unsigned chroma = separate ? 0 : o->chroma_format_idc;
    const unsigned sub_w = chroma == 1 || chroma == 2 ? 2 : 1, sub_h = chroma == 1 ? 2 : 1;
    const unsigned crop_x = chroma ? sub_w : 1, crop_y = (chroma ? sub_h : 1) * (2 - (o->frame_mbs_only ? 1 : 0));
    const unsigned w = w_mbs * 16, h = h_units * 16 * (2 - (o->frame_mbs_only ? 1 : 0));
    if (crop_x * (cl + cr) >= w || crop_y * (ct + cb) >= h)
        return false;
    o->width = w - crop_x * (cl + cr);
    o->height = h - crop_y * (ct + cb);
    o->vui = b.u1();
    if (!o->vui)
        return !b.bad;
    if (b.u1()) // aspect_ratio_info_present_flag
        if (b.u(8) == 255)
        {
            b.u(16);
            b.u(16);
        }
    if (b.u1()) // overscan_info_present_flag
        b.u1();
    if (b.u1()) // video_signal_type_present_flag
    {
        b.u(3);
        b.u1();
        if (b.u1())
        {
            b.u(8);
            b.u(8);
            b.u(8);
        }
    }
    if (b.u1()) // chroma_loc_info_present_flag
    {
        b.ue();
        b.ue();
    }
    if (b.u1()) // timing_info_present_flag
    {
        b.u(32);
        b.u(32);
        b.u1();
    }
    const bool nal_hrd = b.u1();
    if (nal_hrd)
        skip_hrd(b);
    const bool vcl_hrd = b.u1();
    if (vcl_hrd)
        skip_hrd(b);
    if (nal_hrd || vcl_hrd)
        b.u1(); // low_delay_hrd_flag
    b.u1();     // pic_struct_present_flag
    o->bitstream_restriction = b.u1();
    if (o->bitstream_restriction)
    {
        b.u1();
        b.ue();
        b.ue();
        b.ue();
        b.ue();
        o->max_num_reorder_frames = b.ue();
        o->max_dec_frame_buffering = b.ue();
    }
    return !b.bad;
}

// The first SPS in an Annex-B unit.
inline bool avc_sps_parse(const std::uint8_t *p, std::size_t n, AvcSps *o)
{
    for (const Nal &u : annexb_nals(p, n))
        if (u.type == 7)
            return avc_sps_parse_nal(p, u.hdr, u.end, o);
    return false;
}

// ---- the gate --------------------------------------------------------------------------------------
struct HwGate
{
    bool ok = false;
    const char *why = ""; // for the one log line when it says no
};

inline HwGate hw_stream_gate(const AvcSps &s)
{
    const bool cs4 = s.constraints & 0x08, cs5 = s.constraints & 0x04;
    if (s.profile != 66 && s.profile != 77 && s.profile != 100)
        return {false, "profile not Baseline/Main/High"};
    if (s.chroma_format_idc != 1 || s.bit_depth_luma != 8 || s.bit_depth_chroma != 8)
        return {false, "not 8-bit 4:2:0"};
    if (!s.frame_mbs_only)
        return {false, "interlaced"};
    if (!s.width || !s.height || s.height > s.width || s.width > 1920 || s.height > 1088)
        return {false, "size outside the hardware configs (landscape up to 1920x1088)"};
    if (s.bitstream_restriction)
        return s.max_num_reorder_frames == 0 ? HwGate{true, ""} : HwGate{false, "SPS declares reordering (B-frames)"};
    if (s.profile == 66 || (s.profile == 100 && cs4 && cs5)) // Baseline, Constrained High: no B-frames
        return {true, ""};
    return {false, "SPS has no bitstream_restriction: reordering unknown"};
}

// ---- parameter sets by id ----------------------------------------------------------------------
class ParamSets
{
  public:
    // Remembers every SPS / PPS in the unit (by id, replacing an older one with the same id).
    void learn(const std::uint8_t *p, std::size_t n)
    {
        for (const Nal &u : annexb_nals(p, n))
        {
            if (u.type != 7 && u.type != 8)
                continue;
            unsigned id = 0;
            if (u.type == 7)
            {
                AvcSps s;
                if (!avc_sps_parse_nal(p, u.hdr, u.end, &s))
                    continue;
                id = s.id;
                sps_parsed_[id] = s;
            }
            else
            {
                const std::vector<std::uint8_t> r = sps_detail::rbsp(p, u.hdr, u.end);
                sps_detail::Bits b{r.data(), r.size()};
                id = b.ue();
                if (b.bad || id > 255)
                    continue;
            }
            std::vector<std::uint8_t> nal = {0, 0, 0, 1};
            nal.insert(nal.end(), p + u.hdr, p + u.end);
            (u.type == 7 ? sps_ : pps_)[id] = std::move(nal);
        }
    }
    // A keyframe unit with its parameter sets in front: the unit itself when it carries both, else
    // the cached ones prepended (into *scratch, which then holds the result). nullptr: a keyframe
    // with none in-band and none cached (it cannot start a decoder).
    const std::uint8_t *complete_key(const std::uint8_t *p, std::size_t n, std::vector<std::uint8_t> *scratch,
                                     std::size_t *out_n) const
    {
        const std::uint32_t t = annexb_types(p, n);
        const bool has_sps = t & (1u << 7), has_pps = t & (1u << 8);
        *out_n = n;
        if (has_sps && has_pps)
            return p;
        if ((!has_sps && sps_.empty()) || (!has_pps && pps_.empty()))
            return nullptr;
        scratch->clear();
        if (!has_sps)
            for (const auto &kv : sps_)
                scratch->insert(scratch->end(), kv.second.begin(), kv.second.end());
        if (!has_pps)
            for (const auto &kv : pps_)
                scratch->insert(scratch->end(), kv.second.begin(), kv.second.end());
        scratch->insert(scratch->end(), p, p + n);
        *out_n = scratch->size();
        return scratch->data();
    }
    // The newest-learned SPS for a unit: the unit's own, else the cached one with the lowest id.
    bool sps_for(const std::uint8_t *p, std::size_t n, AvcSps *o) const
    {
        if (avc_sps_parse(p, n, o))
            return true;
        if (sps_parsed_.empty())
            return false;
        *o = sps_parsed_.begin()->second;
        return true;
    }
    bool empty() const { return sps_.empty() && pps_.empty(); }
    void clear()
    {
        sps_.clear();
        pps_.clear();
        sps_parsed_.clear();
    }

  private:
    std::map<unsigned, std::vector<std::uint8_t>> sps_, pps_;
    std::map<unsigned, AvcSps> sps_parsed_;
};

} // namespace hui::vdec
