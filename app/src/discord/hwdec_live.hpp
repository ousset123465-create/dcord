// ps5-discord - Hardware decode of live video as the default, with software as the safety net.
// SPDX-License-Identifier: AGPL-3.0-or-later
//
// Pure (no system calls, the clock comes in as an argument); tests/hwdec_live.cpp runs it on the
// host against a mock HwBackend. Four parts:
//
//  - HwBudget: decoder memory. Each decoder reserves kHwDecoderReserve (103 MiB: the brief's ~103 MB
//    per 1080p AVC decoder, above the 95.5 MB the live 1080p config measures with 4 MiB AU slots).
//    At most min(VLIVE_BUDGET, budget / reserve) decoders at once, the live-tile cap.
//
//  - HwStreamSession: one stream's hardware decoder.
//      waiting_key --keyframe, gate ok, slot--> running --first good picture--> serving()
//      running --failure--> fallback (software; retried at the next keyframe)
//      2nd failure, or the library dead --> downgraded (software for good)
//      gate says no --> ineligible (software; re-checked at each keyframe)
//      stop() (page-out, unsubscribe, end of stream) --> waiting_key, the decoder closed
//    It is created lazily at the first keyframe and destroyed on stream end or page-out. Access units
//    go through the existing HwFeeder, with no Flush per frame. A failure is one of: open/allocation
//    refused, a fault, 32 decode errors without a picture, 8 error pictures in a row, or the
//    no-output watchdog (units going in and no picture out for kNoOutputMs). It closes the
//    decoder at once (or, if the library is dead, never calls it again), gives the slot back, and
//    logs ONE line. A decoder is never left half-open.
//
//  - HwDecodePolicy: on by default when the cached startup probe was sound and the pref is not 0.
//    A stream that fails twice downgrades the whole launch to software, with one log line.
//
//  - HwHangWatch: a decode call that never returns cannot be cancelled. The decode thread stamps
//    each call. Another thread (the video thread, never the UI thread) sees a stamp older than
//    10 s and abandons that decoder: the viewer goes back to software at once, and if the call
//    ever returns, the decode thread destroys the decoder and stops.
#pragma once

#include "discord/hwdec_sps.hpp"
#include "discord/vdec_hw.hpp"

#include "../../../src/video_live.h"

#include <atomic>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <memory>
#include <mutex>
#include <set>
#include <string>

namespace hui::vdec
{

using HwLog = std::function<void(const char *line)>;

inline std::string hw_fmt(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
inline std::string hw_fmt(const char *fmt, ...)
{
    char b[512];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    return b;
}

// ---- memory budget -----------------------------------------------------------------------------
inline constexpr std::uint64_t kHwDecoderReserve = 103ull << 20; // per decoder, 1080p AVC, conservative
inline constexpr std::uint64_t kHwBudgetBytes = 2 * kHwDecoderReserve;

class HwBudget
{
  public:
    explicit HwBudget(std::uint64_t bytes = kHwBudgetBytes, unsigned max_decoders = VLIVE_BUDGET)
        : bytes_(bytes), max_(max_decoders)
    {
    }
    unsigned capacity() const
    {
        const std::uint64_t by_bytes = bytes_ / kHwDecoderReserve;
        return static_cast<unsigned>(std::min<std::uint64_t>(by_bytes, max_));
    }
    // A slot for user (the same user twice holds one slot). false: none left.
    bool acquire(const std::string &user)
    {
        std::lock_guard<std::mutex> lock(m_);
        if (held_.count(user))
            return true;
        if (held_.size() >= capacity())
            return false;
        held_.insert(user);
        return true;
    }
    void release(const std::string &user)
    {
        std::lock_guard<std::mutex> lock(m_);
        held_.erase(user);
    }
    unsigned in_use() const
    {
        std::lock_guard<std::mutex> lock(m_);
        return static_cast<unsigned>(held_.size());
    }
    bool holds(const std::string &user) const
    {
        std::lock_guard<std::mutex> lock(m_);
        return held_.count(user) != 0;
    }

  private:
    mutable std::mutex m_;
    std::uint64_t bytes_;
    unsigned max_;
    std::set<std::string> held_;
};

// ---- one stream --------------------------------------------------------------------------------
struct HwSessionConfig
{
    std::int64_t no_output_ms = 2000;       // units going in (2+ unanswered) and no picture this long
    unsigned max_errors_before_picture = 32; // decode errors tolerated without a picture between
    unsigned bad_frame_limit = 8;           // pictures flagged error in a row
    unsigned max_failures = 2;              // then downgraded
};

enum class HwSessionState
{
    waiting_key,
    running,
    fallback,
    ineligible,
    downgraded,
};

inline const char *hw_state_name(HwSessionState s)
{
    switch (s)
    {
    case HwSessionState::waiting_key: return "waiting_key";
    case HwSessionState::running: return "running";
    case HwSessionState::fallback: return "fallback";
    case HwSessionState::ineligible: return "ineligible";
    case HwSessionState::downgraded: return "downgraded";
    }
    return "?";
}

class HwStreamSession
{
  public:
    HwStreamSession(std::string user, HwBackend &b, HwBudget &budget, HwLog log, HwSessionConfig cfg = {},
                    HwFeeder::Clock clock = hw_now_us)
        : user_(std::move(user)), b_(b), budget_(budget), log_(std::move(log)), cfg_(cfg), clock_(clock)
    {
    }
    ~HwStreamSession() { stop("session closed"); }
    HwStreamSession(const HwStreamSession &) = delete;
    HwStreamSession &operator=(const HwStreamSession &) = delete;

    // One forwarded record (h, then h.au_len bytes at au; au may be null for EOS). now_ms: the
    // caller's steady clock. Pictures go to sink (only good ones, in order).
    void feed(const vfwd_hdr &h, const std::uint8_t *au, std::int64_t now_ms, const HwFeeder::Sink &sink)
    {
        if (state_ == HwSessionState::downgraded)
            return;
        if (au && h.au_len)
            params_.learn(au, h.au_len);
        if (h.flags & VFWD_FLAG_EOS)
        {
            if (state_ == HwSessionState::running)
                run_one(h, au, now_ms, sink); // the feeder drains the last picture out
            stop("stream ended");
            return;
        }
        const bool key = (h.flags & VFWD_FLAG_KEY) && h.au_len && au;
        if (state_ != HwSessionState::running)
        {
            if (!key)
            {
                ++skipped_;
                want_key_ = true;
                return;
            }
            start(h, au, now_ms, sink);
            return;
        }
        if (key)
        {
            std::size_t n = 0;
            const std::uint8_t *unit = params_.complete_key(au, h.au_len, &scratch_, &n);
            AvcSps s;
            if (unit && avc_sps_parse(unit, n, &s))
            {
                const HwGate g = hw_stream_gate(s);
                if (!g.ok) // the sender changed its stream to one the decoder may not take
                {
                    close_decoder();
                    state_ = HwSessionState::ineligible;
                    gate_why_ = g.why;
                    say(hw_fmt("[HWDEC] stream %s: software (%s)", user_.c_str(), g.why));
                    return;
                }
            }
            if (unit)
            {
                vfwd_hdr h2 = h;
                h2.au_len = static_cast<std::uint32_t>(n);
                run_one(h2, unit, now_ms, sink);
                return;
            }
        }
        run_one(h, au, now_ms, sink);
    }

    // Between records (an empty poll): the no-output watchdog.
    void tick(std::int64_t now_ms) { watchdog(now_ms); }

    // Page-out, unsubscribe, end of stream: the decoder closed and its slot back. Not a failure.
    void stop(const char *why)
    {
        if (state_ != HwSessionState::running)
            return;
        const bool had_pictures = pictures_ > 0;
        close_decoder();
        state_ = HwSessionState::waiting_key;
        say(hw_fmt("[HWDEC] stream %s: decoder closed (%s)%s", user_.c_str(), why,
                   had_pictures ? "" : ", it had made no picture"));
    }

    HwSessionState state() const { return state_; }
    // Hardware pictures are flowing: the viewer may stop asking the core for software frames.
    bool serving() const { return state_ == HwSessionState::running && pictures_ > 0; }
    bool downgraded() const { return state_ == HwSessionState::downgraded; }
    bool library_dead() const { return b_.dead(); }
    unsigned failures() const { return failures_; }
    const std::string &last_reason() const { return last_reason_; }
    const std::string &user() const { return user_; }
    unsigned pictures() const { return pictures_; }
    unsigned skipped() const { return skipped_; }
    unsigned starts() const { return starts_; }
    // true once after units were skipped for want of a keyframe (the next GET asks for one).
    bool take_want_key()
    {
        bool w = want_key_;
        if (feeder_)
            w = feeder_->take_want_key() || w;
        want_key_ = false;
        return w;
    }
    const HwFeeder *feeder() const { return feeder_.get(); }
    HwFeeder *feeder() { return feeder_.get(); }

  private:
    void say(const std::string &line)
    {
        if (log_)
            log_(line.c_str());
    }

    void start(const vfwd_hdr &h, const std::uint8_t *au, std::int64_t now_ms, const HwFeeder::Sink &sink)
    {
        std::size_t n = 0;
        const std::uint8_t *unit = params_.complete_key(au, h.au_len, &scratch_, &n);
        if (!unit)
        {
            want_key_ = true;
            note_once("keyframe without SPS/PPS and none cached");
            return;
        }
        AvcSps s;
        if (!avc_sps_parse(unit, n, &s))
        {
            want_key_ = true;
            note_once("keyframe SPS unreadable");
            return;
        }
        const HwGate g = hw_stream_gate(s);
        if (!g.ok)
        {
            if (state_ != HwSessionState::ineligible || gate_why_ != g.why)
                say(hw_fmt("[HWDEC] stream %s: software (%s)", user_.c_str(), g.why));
            state_ = HwSessionState::ineligible;
            gate_why_ = g.why;
            return;
        }
        if (!budget_.acquire(user_))
        {
            note_once(hw_fmt("no decoder slot (%u of %u in use, %llu MiB each)", budget_.in_use(), budget_.capacity(),
                             static_cast<unsigned long long>(kHwDecoderReserve >> 20))
                          .c_str());
            return;
        }
        feeder_ = std::make_unique<HwFeeder>(b_, clock_);
        state_ = HwSessionState::running;
        ++starts_;
        pictures_ = 0;
        unanswered_ = 0;
        errors_since_pic_ = 0;
        bad_streak_ = 0;
        noted_.clear();
        say(hw_fmt("[HWDEC] stream %s: hardware decoder starting at keyframe seq=%llu %ux%u profile=%u reorder=%u "
                   "(attempt %u, failures %u of %u)",
                   user_.c_str(), static_cast<unsigned long long>(h.seq), s.width, s.height, s.profile,
                   s.max_num_reorder_frames, starts_, failures_, cfg_.max_failures));
        vfwd_hdr h2 = h;
        h2.au_len = static_cast<std::uint32_t>(n);
        run_one(h2, unit, now_ms, sink);
    }

    void note_once(const char *what)
    {
        if (noted_ == what)
            return;
        noted_ = what;
        say(hw_fmt("[HWDEC] stream %s: software for now (%s)", user_.c_str(), what));
    }

    void run_one(const vfwd_hdr &h, const std::uint8_t *au, std::int64_t now_ms, const HwFeeder::Sink &sink)
    {
        const HwFeedStats before = feeder_->stats();
        bool got = false;
        auto wrapped = [&](const HwPicture &pic, const HwFrameMeta &m) {
            got = true;
            if (sink)
                sink(pic, m);
        };
        feeder_->feed(h, au, wrapped);
        if (feeder_->failed())
            return fail(feeder_->fail_reason());
        const HwFeedStats &st = feeder_->stats();
        const unsigned decoded = st.decodes - before.decodes;
        const unsigned errors = st.decode_errors - before.decode_errors;
        const unsigned bad = st.picture_errors - before.picture_errors;
        if (got)
        {
            pictures_ += st.pictures - before.pictures;
            unanswered_ = 0;
            errors_since_pic_ = 0;
            bad_streak_ = 0;
        }
        if (bad)
        {
            bad_streak_ += bad;
            if (bad_streak_ >= cfg_.bad_frame_limit)
                return fail(hw_fmt("bad frames: %u error pictures in a row", bad_streak_));
        }
        if (errors)
        {
            errors_since_pic_ += errors;
            if (errors_since_pic_ >= cfg_.max_errors_before_picture)
                return fail(hw_fmt("submit failed %u times without a picture (last rc=0x%08x)", errors_since_pic_,
                                   static_cast<unsigned>(st.last_error)));
        }
        if (decoded > errors && !got)
        {
            if (!unanswered_)
                first_unanswered_ms_ = now_ms;
            unanswered_ += decoded - errors;
        }
        watchdog(now_ms);
    }

    void watchdog(std::int64_t now_ms)
    {
        // Pipeline depth 1 holds one unit back, so two unanswered units are needed to call it stuck.
        if (state_ == HwSessionState::running && unanswered_ >= 2 &&
            now_ms - first_unanswered_ms_ >= cfg_.no_output_ms)
            fail(hw_fmt("watchdog: no picture for %lld ms over %u units", static_cast<long long>(now_ms - first_unanswered_ms_),
                        unanswered_));
    }

    // Closes the decoder (or, dead, leaves it alone: nothing more may be called) and frees the slot.
    void close_decoder()
    {
        const bool dead = b_.dead();
        if (feeder_ && !dead)
            feeder_->close();
        else if (!feeder_ && !dead && b_.is_open())
            b_.close();
        feeder_.reset();
        if (!dead) // a dead library still holds its memory: the slot stays taken
            budget_.release(user_);
        pictures_ = 0;
        unanswered_ = 0;
        errors_since_pic_ = 0;
        bad_streak_ = 0;
    }

    void fail(const std::string &why)
    {
        ++failures_;
        last_reason_ = why;
        const bool dead = b_.dead();
        close_decoder();
        want_key_ = true;
        const bool down = dead || failures_ >= cfg_.max_failures;
        state_ = down ? HwSessionState::downgraded : HwSessionState::fallback;
        say(hw_fmt("[HWDEC] stream %s: hardware decode failed (%s): software for this stream, %s (failure %u of %u)",
                   user_.c_str(), why.c_str(),
                   dead ? "decoder library dead, no retry" : down ? "no retry" : "retry at the next keyframe", failures_,
                   cfg_.max_failures));
    }

    std::string user_;
    HwBackend &b_;
    HwBudget &budget_;
    HwLog log_;
    HwSessionConfig cfg_;
    HwFeeder::Clock clock_;
    std::unique_ptr<HwFeeder> feeder_;
    ParamSets params_;
    std::vector<std::uint8_t> scratch_;
    HwSessionState state_ = HwSessionState::waiting_key;
    unsigned failures_ = 0, starts_ = 0, pictures_ = 0, skipped_ = 0;
    unsigned unanswered_ = 0, errors_since_pic_ = 0, bad_streak_ = 0;
    std::int64_t first_unanswered_ms_ = 0;
    bool want_key_ = false;
    std::string last_reason_, gate_why_, noted_;
};

// ---- the launch's policy -----------------------------------------------------------------------
class HwDecodePolicy
{
  public:
    explicit HwDecodePolicy(HwLog log = {}) : log_(std::move(log)) {}

    // The startup probe, run once (later calls return the cached answer). probe: 0 sound, else a
    // failure with *why. Cheap by contract: no allocation, no decoder (HwDecoder::probe).
    template <typename Probe>
    bool probe_once(Probe &&probe)
    {
        if (probed_)
            return probe_ok_;
        std::string why;
        const std::uint64_t t0 = hw_now_us();
        const int rc = probe(&why);
        const std::uint64_t t1 = hw_now_us();
        probed_ = true;
        probe_ok_ = rc == 0;
        probe_why_ = why;
        say(hw_fmt("[HWDEC] startup probe: %s%s%s us=%lld", probe_ok_ ? "sound, hardware decode is the default"
                                                                     : "unsound, software decode only",
                   probe_ok_ ? "" : " - ", probe_ok_ ? "" : why.c_str(), static_cast<long long>(t1 - t0)));
        return probe_ok_;
    }
    bool probed() const { return probed_; }
    bool probe_ok() const { return probe_ok_; }

    // Hardware decode may be used now (pref video_hwdec > 0, probe sound, not downgraded).
    bool allowed(int pref) const { return pref > 0 && probed_ && probe_ok_ && !downgraded_; }

    // After each session event: a stream that failed twice (or killed the library) turns hardware
    // decode off for the launch.
    void note(const HwStreamSession &s)
    {
        if (downgraded_ || !s.downgraded())
            return;
        downgrade(hw_fmt("stream %s failed %u times, last: %s", s.user().c_str(), s.failures(), s.last_reason().c_str()));
    }
    void downgrade(const std::string &why)
    {
        if (downgraded_)
            return;
        downgraded_ = true;
        reason_ = why;
        say(hw_fmt("[HWDEC] downgrade: hardware decode off for this launch (%s); software decode continues",
                   why.c_str()));
    }
    bool downgraded() const { return downgraded_; }
    const std::string &reason() const { return reason_; }

  private:
    void say(const std::string &line)
    {
        if (log_)
            log_(line.c_str());
    }
    HwLog log_;
    bool probed_ = false, probe_ok_ = false, downgraded_ = false;
    std::string probe_why_, reason_;
};

// ---- the hang watch ----------------------------------------------------------------------------
class HwHangWatch
{
  public:
    static constexpr std::int64_t kLimitMs = 10000;
    explicit HwHangWatch(std::int64_t limit_ms = kLimitMs) : limit_(limit_ms) {}
    // The decode thread, around each call into the decoder.
    void enter(std::int64_t now_ms) { since_.store(now_ms ? now_ms : 1); }
    void leave() { since_.store(0); }
    // The watching thread: true exactly once, when one call has been running for the limit.
    bool check(std::int64_t now_ms)
    {
        const std::int64_t s = since_.load();
        return s && now_ms - s >= limit_ && !abandoned_.exchange(true);
    }
    bool abandoned() const { return abandoned_.load(); }
    std::int64_t busy_ms(std::int64_t now_ms) const
    {
        const std::int64_t s = since_.load();
        return s ? now_ms - s : 0;
    }

  private:
    std::int64_t limit_;
    std::atomic<std::int64_t> since_{0};
    std::atomic<bool> abandoned_{false};
};

} // namespace hui::vdec
