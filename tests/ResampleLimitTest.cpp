// Checks of the resample limit (ResampleLimit) over streams of changes, timer included: no framework, no Hyprland, no GL.
// Runs every check and exits non-zero if any failed.
#include "ResampleLimit.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <optional>
#include <random>
#include <vector>

namespace {

using namespace std::chrono_literals;
using TTime = CResampleLimit::TTime;
using TSpan = std::chrono::nanoseconds;

int s_failures = 0;

void check(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "ok    " : "FAILED", what);
    if (!ok)
        s_failures++;
}

const TTime START = TTime{} + 1h; // the clock is far from its epoch on a real machine

TSpan every(double fps) {
    return TSpan(static_cast<int64_t>(1e9 / fps));
}

std::vector<TTime> steady(double fps, int count) {
    std::vector<TTime> changes;
    for (int i = 0; i < count; i++)
        changes.push_back(START + i * every(fps));
    return changes;
}

struct SRun {
    std::vector<TTime> samples;
    int                alone = 0; // samples the timer took, in a frame of their own
};

// The changes one by one, and between them the timer, as markBackgroundDirty() and flushDeferredResample() do.
SRun run(CResampleLimit& limit, const std::vector<TTime>& changes, int64_t fps) {
    SRun       result;
    const auto flushUntil = [&](TTime end) {
        while (limit.dueAt() && *limit.dueAt() < end) {
            const TTime now = *limit.dueAt();
            limit.clearDue();
            if (limit.allows(now, fps)) {
                result.samples.push_back(now);
                result.alone++;
            }
        }
    };
    for (const TTime now : changes) {
        flushUntil(now);
        if (limit.allows(now, fps))
            result.samples.push_back(now);
    }
    flushUntil(TTime::max());
    return result;
}

// Between any two samples, no more of them than the limit gives in that time, but for the quarter interval one may come early.
bool withinLimit(const std::vector<TTime>& samples, int64_t fps) {
    const TSpan interval = every(static_cast<double>(fps));
    TTime       latest   = TTime::min(); // of sample time less its place, times the interval
    for (size_t i = 0; i < samples.size(); i++) {
        const TTime place = samples[i] - static_cast<int64_t>(i) * interval;
        if (latest != TTime::min() && place + interval / 4 < latest)
            return false;
        latest = std::max(latest, place);
    }
    return true;
}

void videoChecks() {
    {
        CResampleLimit limit;
        const auto     changes = steady(24, 240);
        const SRun     result  = run(limit, changes, 30);
        check(result.samples == changes, "24 fps under a limit of 30: every frame is sampled, as it comes");
    }
    {
        CResampleLimit limit;
        const auto     changes = steady(24, 2400); // 100 seconds
        const SRun     result  = run(limit, changes, 10);
        std::printf("       24 fps under a limit of 10: %zu samples in 100 s, %d of them alone\n", result.samples.size(), result.alone);
        check(result.samples.size() <= 1001 && result.samples.size() > 900, "24 fps under a limit of 10: close to 10 a second and not above");
        check(result.alone <= 1, "and each goes with a frame of the video, but for the last");
    }
    {
        std::mt19937       rng(20261230);
        std::vector<TTime> changes = steady(30, 3000);
        for (auto& change : changes)
            change += std::chrono::microseconds(std::uniform_int_distribution<int>(-4000, 4000)(rng));
        CResampleLimit limit;
        const SRun     result = run(limit, changes, 30);
        check(result.samples == changes, "30 fps, each frame up to 4 ms early or late, under a limit of 30: none is lost");
    }
    {
        std::mt19937       rng(20261230);
        std::vector<TTime> changes = steady(24, 2400);
        for (auto& change : changes)
            change += std::chrono::microseconds(std::uniform_int_distribution<int>(-9000, 9000)(rng));
        CResampleLimit limit;
        const SRun     result = run(limit, changes, 30);
        check(result.samples.size() < changes.size() && result.alone <= 1, "24 fps, up to 9 ms off: a frame held back waits for the next, not for the timer");
    }
}

void rateChecks() {
    std::mt19937 rng(20261231);
    const auto   between = [&rng](int low, int high) { return std::uniform_int_distribution<int>(low, high)(rng); };
    bool         within = true, lands = true, soon = true;
    for (int round = 0; round < 2000; round++) {
        const int64_t      fps = std::vector<int64_t>{1, 10, 24, 30, 60, 144}[round % 6];
        std::vector<TTime> changes;
        TTime              now = START;
        for (int burst = between(1, 4); burst > 0; burst--) {
            const int frame = std::vector<int>{4167, 6944, 16667, 33333, 41667}[between(0, 4)]; // microseconds
            for (int i = between(1, 120); i > 0; i--)
                changes.push_back(now += std::chrono::microseconds(frame + between(-frame / 4, frame / 4)));
            now += std::chrono::milliseconds(between(0, 400));
        }
        CResampleLimit limit;
        const SRun     result = run(limit, changes, fps);
        within &= withinLimit(result.samples, fps);
        lands &= result.samples.back() >= changes.back() && !limit.dueAt();
        soon &= result.samples.back() <= changes.back() + std::max<TSpan>(every(static_cast<double>(fps)), 60ms);
    }
    check(within, "bursts at 24 to 240 Hz: never above the limit on average");
    check(lands, "the last change always gets its sample");
    check(soon, "an interval after it at most, or 60 ms where that is longer");
}

void restartChecks() {
    CResampleLimit limit;
    check(limit.allows(START, 10) && !limit.dueAt(), "the first change is sampled at once");
    check(!limit.allows(START + 20ms, 10) && limit.dueAt() == START + 120ms, "one within the interval is held back, due an interval later");
    check(!limit.allows(START + 40ms, 10) && limit.dueAt() == START + 140ms, "a later one takes the deadline with it");
    limit.restart(START + 50ms);
    check(!limit.dueAt(), "a restart drops the deadline");
    check(!limit.allows(START + 120ms, 10) && limit.allows(START + 125ms, 10), "and counts the interval from it, less the quarter a change may come early");
    limit.restart(START + 130ms); // the last one counts as taken at 150 ms
    check(!limit.allows(START + 210ms, 10) && limit.allows(START + 225ms, 10), "a restart never gives back what an early change has used");
}

void noLimitChecks() {
    CResampleLimit limit;
    const auto     changes = steady(240, 500);
    const SRun     result  = run(limit, changes, 0);
    check(result.samples == changes && result.alone == 0, "limit 0: every change is sampled, none waits");
    check(limit.allows(START + 10s, 10) && !limit.allows(START + 10s + 1ms, 10) && limit.dueAt() && limit.allows(START + 10s + 2ms, 0) && !limit.dueAt(),
          "turning the limit off lets a held change through and drops its deadline");
}

// Two glasses, one over the other, and a change every frame behind both. The one below is told first; when its limit lets
// a held change through it takes the one above with it, if that one sampled since: CGlassDecoration::applyDirtyMark()
// and resampleAfterGlassBelow(). The one above starts a frame ahead of it.
void stackChecks() {
    bool within = true, together = true;
    for (const int hertz : {24, 30, 60, 75, 120, 144, 165, 240}) {
        for (const int64_t fps : {10, 24, 30, 60}) {
            CResampleLimit       below, above;
            std::optional<TTime> heldSince;
            std::vector<TTime>   belowSamples, aboveSamples;
            if (above.allows(START, fps))
                aboveSamples.push_back(START);
            for (int i = 1; i < hertz * 20; i++) {
                const TTime now   = START + i * every(hertz);
                bool        taken = false;
                if (below.allows(now, fps)) {
                    belowSamples.push_back(now);
                    if (heldSince && aboveSamples.back() >= *heldSince && !above.dueAt()) {
                        above.follow(below);
                        taken = true;
                    }
                    heldSince.reset();
                } else if (!heldSince)
                    heldSince = now;
                if (!taken)
                    taken = above.allows(now, fps);
                if (taken)
                    aboveSamples.push_back(now);
            }
            // the frame ahead costs one sample, once, in the first second
            within &= withinLimit({std::ranges::lower_bound(aboveSamples, START + 1s), aboveSamples.end()}, fps);
            together &= aboveSamples.size() <= belowSamples.size() + 2;
        }
    }
    check(within, "glass over glass, changes at 24 to 240 Hz: the one above stays within the limit too");
    check(together, "and samples as often as the one below");
}

} // namespace

int main() {
    videoChecks();
    rateChecks();
    restartChecks();
    noLimitChecks();
    stackChecks();

    if (s_failures)
        std::printf("%d check(s) failed\n", s_failures);
    else
        std::printf("all checks passed\n");
    return s_failures ? 1 : 0;
}
