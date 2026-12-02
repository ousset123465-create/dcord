// ps5-discord - What of the Hub's lists is worked on each frame, and how much: the rows in view, the
// pictures started, Home's sections, the timing line. No drawing, so host tests check it
// (tests/hub_perf.cpp).
// SPDX-License-Identifier: AGPL-3.0-or-later
//
// A server with hundreds of people in voice has hundreds of rows. The model is rebuilt only when
// the snapshot changes; per frame only the rows in view are laid out as text and drawn, only their
// pictures and a screen's worth beyond are asked for, and at most a few of those start in one frame
// (a picture on disk is read and decoded on the render thread when it is first asked for).

#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>
#include <unordered_set>
#include <vector>

namespace screens::hub
{

// ---- rows in view ----
// A row laid out in a column, top to bottom, gaps between rows allowed.
struct RowSpan
{
    float y = 0, h = 0;
    bool focusable = true;
};

// Rows [first, last).
struct RowRange
{
    int first = 0, last = 0;
    int size() const
    {
        return last - first;
    }
    bool has(int row) const
    {
        return row >= first && row < last;
    }
};

// The rows that touch [top, bottom] on screen with the column scrolled by scroll. Rows are in
// order, so both ends are found by halving: the cost does not grow with the list.
inline RowRange rows_in_view(const std::vector<RowSpan> &rows, float scroll, float top, float bottom)
{
    const auto first = std::partition_point(rows.begin(), rows.end(),
                                            [&](const RowSpan &r) { return r.y + r.h - scroll < top; });
    const auto last = std::partition_point(first, rows.end(), [&](const RowSpan &r) { return r.y - scroll <= bottom; });
    return {static_cast<int>(first - rows.begin()), static_cast<int>(last - rows.begin())};
}

// The same with a screen's worth more on either side: whose names and pictures are asked for.
inline RowRange rows_near_view(const std::vector<RowSpan> &rows, float scroll, float top, float bottom)
{
    const float screen = bottom - top;
    return rows_in_view(rows, scroll, top - screen, bottom + screen);
}

// ---- pictures ----
// Lets pictures through to the app's loader a few at a time: one it has passed before always, a new
// one only while this frame has room. A refused one is asked for again next frame.
class PictureGate
{
  public:
    static constexpr int kPerFrame = 3;
    static constexpr double kMsPerFrame = 3.0; // or fewer, when one took long (a slow disk)

    void begin_frame()
    {
        started_ = 0;
        spent_ms_ = 0.0;
        held_ = 0;
    }
    bool admit(const std::string &url)
    {
        if (passed_.count(url))
            return true;
        if (started_ >= kPerFrame || spent_ms_ >= kMsPerFrame)
        {
            ++held_;
            return false;
        }
        if (passed_.size() >= 16384) // a very long session: start over, the loader still has them
            passed_.clear();
        passed_.insert(url);
        ++started_;
        return true;
    }
    bool known(const std::string &url) const
    {
        return passed_.count(url) > 0;
    }
    void spent(double ms)
    {
        spent_ms_ += ms;
    }
    bool full() const
    {
        return started_ >= kPerFrame || spent_ms_ >= kMsPerFrame;
    }
    int started() const // this frame
    {
        return started_;
    }
    int held() const // asks put off this frame
    {
        return held_;
    }

  private:
    std::unordered_set<std::string> passed_;
    int started_ = 0, held_ = 0;
    double spent_ms_ = 0.0;
};

// ---- Home's sections ----
enum class Section
{
    requests, // Friend requests, above Active Now
    offline,  // friends who are offline, last
};

// What is open, kept for the session. The open Friend requests section shows at most kRequestRows
// at a time, following the focus, so however many wait the friends below stay on screen.
struct HomeSections
{
    static constexpr int kRequestRows = 3;
    bool requests_open = false;
    bool offline_open = false;
    int request_first = 0; // the first request shown while open

    void toggle(Section s)
    {
        if (s == Section::requests)
        {
            requests_open = !requests_open;
            request_first = 0;
        }
        else
            offline_open = !offline_open;
    }
    // Which of total requests have a row.
    RowRange request_window(int total) const
    {
        if (!requests_open || total <= 0)
            return {};
        const int first = std::clamp(request_first, 0, std::max(0, total - kRequestRows));
        return {first, std::min(total, first + kRequestRows)};
    }
    // Up or down from the row-th shown request: true when the window moved instead of the focus.
    bool scroll_requests(int row, int dy, int total)
    {
        const RowRange w = request_window(total);
        if (dy > 0 && row == w.size() - 1 && w.last < total)
        {
            request_first = w.first + 1;
            return true;
        }
        if (dy < 0 && row == 0 && w.first > 0)
        {
            request_first = w.first - 1;
            return true;
        }
        return false;
    }
};

// ---- the timing line ----
// "hub frame mode=server rows=420 drawn=21 ..." for the app's log: what a frame of the Hub costs.
// Logged when the page changes (its first frame), and then once every kEveryMs.
class FrameTiming
{
  public:
    static constexpr std::int64_t kEveryMs = 5000;
    struct Frame
    {
        const char *mode = "home"; // home, server
        std::string page;          // the server's id, "" Home
        int rows = 0, drawn = 0;   // rows in the lists, rows drawn
        int loading = 0;           // people in view or a screen away without a name yet
        int pictures = 0;          // started this frame
        bool rebuilt = false;      // the model was rebuilt
        double built_ms = 0.0, update_ms = 0.0, draw_ms = 0.0; // built is part of update or draw
    };
    // The line to log after this frame, "" for none.
    std::string add(const Frame &f, std::int64_t now_ms)
    {
        ++frames_;
        rebuilds_ += f.rebuilt;
        built_ += f.built_ms;
        const double total = f.update_ms + f.draw_ms;
        sum_ += total;
        worst_ = std::max(worst_, total);
        worst_built_ = std::max(worst_built_, f.built_ms);
        const bool turned = first_ || f.page != page_;
        if (!turned && now_ms - since_ms_ < kEveryMs)
            return {};
        char line[320];
        if (turned)
            std::snprintf(line, sizeof line,
                          "hub frame mode=%s rows=%d drawn=%d built=%.2f update=%.2f draw=%.2f pictures=%d loading=%d "
                          "first=1",
                          f.mode, f.rows, f.drawn, f.built_ms, f.update_ms, f.draw_ms, f.pictures, f.loading);
        else
            std::snprintf(line, sizeof line,
                          "hub frame mode=%s rows=%d drawn=%d built=%.2f update=%.2f draw=%.2f pictures=%d loading=%d "
                          "frames=%d mean=%.2f worst=%.2f rebuilds=%d built_mean=%.2f built_worst=%.2f",
                          f.mode, f.rows, f.drawn, f.built_ms, f.update_ms, f.draw_ms, f.pictures, f.loading, frames_,
                          sum_ / frames_, worst_, rebuilds_, rebuilds_ ? built_ / rebuilds_ : 0.0, worst_built_);
        first_ = false;
        page_ = f.page;
        since_ms_ = now_ms;
        frames_ = rebuilds_ = 0;
        sum_ = worst_ = built_ = worst_built_ = 0.0;
        return line;
    }

  private:
    bool first_ = true;
    std::string page_;
    std::int64_t since_ms_ = 0;
    int frames_ = 0, rebuilds_ = 0;
    double sum_ = 0.0, worst_ = 0.0, built_ = 0.0, worst_built_ = 0.0;
};

// ---- who the core is asked to resolve ----
// Passes the people on screen without a name on to the core: at once for another server, then at
// most every kEveryMs, only when the list changed, never more than kMax ids. A server only run past
// on the rail (under kDwellMs) is never asked about.
class MemberAsk
{
  public:
    static constexpr std::size_t kMax = 60; // ids in one ask: one op 8 request
    static constexpr std::int64_t kEveryMs = 1000, kDwellMs = 250;

    // True when the app should send focus_guild now: guild is what is on screen ("" Home), ids who
    // of it has no name. list() is then what to send along ("-" nobody).
    bool update(const std::string &guild, const std::vector<std::string> &ids, std::int64_t now_ms)
    {
        if (guild != seen_)
        {
            seen_ = guild;
            seen_ms_ = now_ms;
        }
        if (now_ms - seen_ms_ < kDwellMs && !guild.empty())
            return false;
        std::string list;
        for (std::size_t i = 0; i < ids.size() && i < kMax && !guild.empty(); ++i)
            list += (i ? "," : "") + ids[i];
        if (list.empty())
            list = "-";
        const bool moved = guild != sent_ || !any_;
        if (!moved && (list == list_ || list == "-" || now_ms - sent_ms_ < kEveryMs))
            return false;
        any_ = true;
        sent_ = guild;
        sent_ms_ = now_ms;
        list_ = std::move(list);
        return true;
    }
    const std::string &guild() const
    {
        return sent_;
    }
    const std::string &list() const
    {
        return list_;
    }

  private:
    std::string seen_, sent_, list_;
    std::int64_t seen_ms_ = 0, sent_ms_ = 0;
    bool any_ = false;
};

} // namespace screens::hub
