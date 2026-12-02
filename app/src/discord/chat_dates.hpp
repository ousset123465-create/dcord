// ps5-discord - When messages were sent: the date row between two days of a chat and the time on a
// message. Pure (no clock, no I/O): screens/chat.cpp lays the rows out, tests/chat_video_dates.cpp
// checks it.
// SPDX-License-Identifier: AGPL-3.0-or-later
//
//   date row   before the oldest loaded message and wherever the calendar day changes between two
//              messages: "Today, Tuesday, 1 December 2026" / "Yesterday, ..." / "Monday, 24 November 2025"
//   time       HH:MM (24 h) on every message that is not from today, also inside an author's run,
//              where only the first one has a name line
//   zone       the console's offset now (Snapshot::utc_offset_minutes). A message from the other side
//              of a summer-time change is an hour off: the model has no zone rules.
#pragma once

#include <cstdint>
#include <cstdio>
#include <map>
#include <string>

namespace discord::dates
{

// Days since 1970-01-01 in the console's zone (negative before it).
inline std::int64_t day_of(std::int64_t ms, int utc_offset_minutes)
{
    const std::int64_t t = ms + static_cast<std::int64_t>(utc_offset_minutes) * 60000, d = 86400000;
    return t >= 0 ? t / d : -((-t + d - 1) / d);
}

struct Civil
{
    std::int64_t year;
    int month, day; // 1..12, 1..31
};

// Howard Hinnant's days-to-civil algorithm (public domain), proleptic Gregorian.
inline Civil civil(std::int64_t days)
{
    days += 719468;
    const std::int64_t era = (days >= 0 ? days : days - 146096) / 146097;
    const std::int64_t doe = days - era * 146097;
    const std::int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const std::int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const std::int64_t mp = (5 * doy + 2) / 153;
    const int month = static_cast<int>(mp < 10 ? mp + 3 : mp - 9);
    return {yoe + era * 400 + (month <= 2 ? 1 : 0), month, static_cast<int>(doy - (153 * mp + 2) / 5 + 1)};
}

// "Monday, 24 November 2025"
inline std::string full_date(std::int64_t day)
{
    static const char *const kDays[] = {"Thursday", "Friday", "Saturday", "Sunday", "Monday", "Tuesday", "Wednesday"};
    static const char *const kMonths[] = {"January", "February", "March",     "April",   "May",      "June",
                                          "July",    "August",   "September", "October", "November", "December"};
    const Civil c = civil(day);
    char out[64];
    std::snprintf(out, sizeof out, "%s, %d %s %lld", kDays[((day % 7) + 7) % 7], c.day, kMonths[c.month - 1],
                  static_cast<long long>(c.year));
    return out;
}

// today: day_of(now); 0 or less when the clock is not known yet, then only the date.
inline std::string separator(std::int64_t day, std::int64_t today)
{
    if (today > 0 && day == today)
        return "Today, " + full_date(day);
    if (today > 0 && day == today - 1)
        return "Yesterday, " + full_date(day);
    return full_date(day);
}

// A date row goes above the message at ms: the first loaded one, or a new day.
inline bool starts_day(bool first, std::int64_t prev_ms, std::int64_t ms, int utc_offset_minutes)
{
    return first || day_of(prev_ms, utc_offset_minutes) != day_of(ms, utc_offset_minutes);
}

inline std::string hhmm(std::int64_t ms, int utc_offset_minutes)
{
    const std::int64_t minutes = (((ms / 60000 + utc_offset_minutes) % 1440) + 1440) % 1440;
    char out[8];
    std::snprintf(out, sizeof out, "%02d:%02d", static_cast<int>(minutes / 60), static_cast<int>(minutes % 60));
    return out;
}

// The date rows' words, made once per day shown and again only when today changes (midnight, or
// another zone): drawing a frame formats nothing.
class Labels
{
  public:
    const std::string &of(std::int64_t day, std::int64_t today)
    {
        if (today != today_)
        {
            today_ = today;
            words_.clear();
        }
        std::string &w = words_[day];
        if (w.empty())
        {
            w = separator(day, today);
            ++made_;
        }
        return w;
    }
    unsigned made() const { return made_; }

  private:
    std::int64_t today_ = -1;
    std::map<std::int64_t, std::string> words_;
    unsigned made_ = 0;
};

} // namespace discord::dates
