// ps5-discord - Where the launch time goes: a small ring of named steps.
// SPDX-License-Identifier: AGPL-3.0-or-later
//
// mark("fonts") records the time since the previous mark; summary() is one log line
// ("startup: assets 120 ms, fonts 340 ms, ... total 1.4 s"). Main thread only.

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>

namespace hui
{

class StartupTiming
{
  public:
    explicit StartupTiming(std::int64_t now_us) : begin_(now_us), last_(now_us) {}

    void mark(const char *name, std::int64_t now_us)
    {
        Step &step = steps_[count_ % steps_.size()]; // a ring: the newest kSteps survive
        step.name = name;
        step.us = now_us - last_;
        last_ = now_us;
        ++count_;
    }

    std::string summary(std::int64_t now_us) const
    {
        std::string out = "startup:";
        const std::size_t shown = count_ < steps_.size() ? count_ : steps_.size();
        for (std::size_t i = count_ - shown; i < count_; ++i)
        {
            const Step &step = steps_[i % steps_.size()];
            char piece[64];
            std::snprintf(piece, sizeof piece, "%s %s %lld ms", i == count_ - shown ? "" : ",", step.name,
                          static_cast<long long>(step.us / 1000));
            out += piece;
        }
        char total[48];
        std::snprintf(total, sizeof total, ", total %.2f s", static_cast<double>(now_us - begin_) / 1e6);
        return out + total;
    }

  private:
    struct Step
    {
        const char *name = "";
        std::int64_t us = 0;
    };
    std::array<Step, 24> steps_{};
    std::size_t count_ = 0;
    std::int64_t begin_, last_;
};

} // namespace hui
