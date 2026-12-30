#pragma once

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <optional>

// When glass over a backdrop that keeps changing takes its next sample (live_resample_fps). Pure, so tests reach it.
class CResampleLimit {
  public:
    using TTime = std::chrono::steady_clock::time_point;

    // Whether a change at `now` may be sampled now. One held back goes with a later change, in the frame that
    // one draws anyway: a frame of its own costs as much as the sample the limit saves. Only when the changes
    // stop is the last one due alone, at dueAt().
    [[nodiscard]] bool allows(TTime now, int64_t fps) {
        if (fps > 0) {
            const auto interval = std::chrono::nanoseconds(1'000'000'000 / fps);
            // Changes come on their own clock. One a little early is let through and the next waits longer for
            // it: a 30 fps video under a limit of 30 would otherwise lose the frames that come early.
            if (now + interval / 4 < m_last + interval) {
                m_dueAt = now + std::max<std::chrono::nanoseconds>(interval, STOPPED_AFTER);
                return false;
            }
            m_last = std::max(now, m_last + interval);
        }
        m_dueAt.reset();
        return true;
    }

    // A sample past the limit: the next one is counted from it, or from the change let through early if that is later.
    void restart(TTime now) {
        m_last = std::max(m_last, now);
        m_dueAt.reset();
    }

    // A sample past the limit because the glass below took one. Counted on its clock, not from now: a clock of its
    // own lets the next change through a frame before the one below, and each change is then sampled twice.
    void follow(const CResampleLimit& below) {
        m_last = std::max(m_last, below.m_last);
        m_dueAt.reset();
    }

    // Set while a change is held back.
    [[nodiscard]] const std::optional<TTime>& dueAt() const { return m_dueAt; }
    void                                      clearDue() { m_dueAt.reset(); }

  private:
    // Longer than a 24 fps video waits between frames (42 ms), or each one that comes early costs a frame.
    static constexpr auto STOPPED_AFTER = std::chrono::milliseconds(60);

    TTime                m_last{}; // up to a quarter interval ahead of the sample it stands for
    std::optional<TTime> m_dueAt;
};
