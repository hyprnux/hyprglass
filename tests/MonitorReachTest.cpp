// Checks of the box maths deciding which monitors a glass lands on (MonitorReach): no Hyprland, no GL.
// Runs every check and exits non-zero if any failed. Needs hyprutils for CBox.
#include "MonitorReach.hpp"

#include <cmath>
#include <cstdio>
#include <initializer_list>

using namespace MonitorReach;
using Hyprutils::Math::CBox;
using Hyprutils::Math::Vector2D;

namespace {

int s_failures = 0;

void check(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "ok    " : "FAILED", what);
    if (!ok)
        s_failures++;
}

bool near(double a, double b) {
    return std::fabs(a - b) < 1e-6;
}

bool is(const std::optional<CBox>& area, double x, double y, double w, double h) {
    if (!area) {
        std::printf("       got no area\n");
        return false;
    }
    const bool same = near(area->x, x) && near(area->y, y) && near(area->w, w) && near(area->h, h);
    if (!same)
        std::printf("       got %g,%g %gx%g, expected %g,%g %gx%g\n", area->x, area->y, area->w, area->h, x, y, w, h);
    return same;
}

// GlassRenderer::SAMPLE_PADDING_PX, in device pixels: logical padding is this over the monitor's scale
constexpr double PADDING_PX = 60.0;

} // namespace

int main() {
    // three monitors in layout coordinates: a rotated 2560x1440, a 3840x2160 at 1.25, another rotated one
    const CBox   left{-1440, 0, 1440, 2560};
    const CBox   middle{0, 0, 3072, 1728};
    const CBox   right{3072, 0, 1440, 2560};
    const double leftPadding   = PADDING_PX / 1.0;
    const double middlePadding = PADDING_PX / 1.25;
    const double rightPadding  = PADDING_PX / 1.0;

    // an 18 px gap at a monitor edge is narrower than the sampling margin: the margin alone reaches nothing
    {
        const CBox onRight{3090, 500, 600, 400};
        check(!sampledArea(onRight, middle, middlePadding), "a window 18 px right of a monitor's edge samples nothing of it");
        check(is(sampledArea(onRight, right, rightPadding), 3072, 440, 678, 520), "it samples its own monitor, the margin cut at the edge");

        const CBox onMiddle{2454, 500, 600, 400};
        check(!sampledArea(onMiddle, right, rightPadding), "a window 18 px left of a monitor's edge samples nothing of it");
        check(is(sampledArea(onMiddle, middle, middlePadding), 2406, 452, 666, 496), "scale 1.25: the margin is 48 logical px, cut at the edge");

        const CBox onLeft{-618, 100, 600, 400};
        check(!sampledArea(onLeft, middle, middlePadding), "a window 18 px left of the origin monitor samples nothing of it");
        check(is(sampledArea(onLeft, left, leftPadding), -678, 40, 678, 520), "negative monitor origin: the area is in layout coordinates");
    }

    // a window really across two monitors samples both, each cut to that monitor with that monitor's margin
    {
        const CBox across{2600, 300, 1404, 900};
        check(is(sampledArea(across, middle, middlePadding), 2552, 252, 520, 996), "straddling: its part on the scaled monitor");
        check(is(sampledArea(across, right, rightPadding), 3072, 240, 992, 1020), "straddling: its part on the rotated monitor");
        check(!sampledArea(across, left, leftPadding), "straddling two monitors reaches no third one");

        const CBox oneColumn{3071, 500, 600, 400};
        check(is(sampledArea(oneColumn, middle, middlePadding), 3023, 452, 49, 496), "one column of glass over the edge is enough");
    }

    // portrait after rotation: lower than a landscape panel of the same mode would go
    {
        const CBox low{-700, 2000, 600, 400};
        check(is(sampledArea(low, left, leftPadding), -760, 1940, 720, 520), "a rotated monitor reaches below 1440");
        check(!sampledArea(low, CBox{-1440, 0, 2560, 1440}, leftPadding), "the same box misses a landscape monitor of that mode");
    }

    // entirely off a monitor, up to touching it
    {
        check(!sampledArea(CBox{6000, 100, 600, 400}, right, rightPadding), "far off: nothing");
        check(!sampledArea(CBox{3072, 500, 600, 400}, middle, middlePadding), "starting at the far edge: nothing");
        check(!sampledArea(CBox{2472, 500, 600, 400}, right, rightPadding), "ending at the near edge: nothing");
        check(!sampledArea(CBox{100, 1728, 600, 400}, middle, middlePadding), "starting at the bottom edge: nothing");
        check(!sampledArea(CBox{100, -400, 600, 400}, middle, middlePadding), "ending at the top edge: nothing");
        check(!sampledArea(CBox{100, 100, 0, 400}, middle, middlePadding), "an empty box reaches nothing, whatever the margin");
    }

    // reaches(): a box relative to the monitor's origin, against the monitor's transformed size
    {
        const Vector2D landscape{3840, 2160};
        check(reaches(CBox{10, 10, 100, 100}, landscape), "inside");
        check(reaches(CBox{-99, 10, 100, 100}, landscape) && reaches(CBox{3839, 10, 100, 100}, landscape) &&
                  reaches(CBox{10, -99, 100, 100}, landscape) && reaches(CBox{10, 2159, 100, 100}, landscape),
              "one pixel over any edge reaches");
        check(!reaches(CBox{-100, 10, 100, 100}, landscape) && !reaches(CBox{3840, 10, 100, 100}, landscape) &&
                  !reaches(CBox{10, -100, 100, 100}, landscape) && !reaches(CBox{10, 2160, 100, 100}, landscape),
              "touching any edge from outside does not");
        check(reaches(CBox{-10, -10, 4000, 2400}, landscape), "a box covering the whole monitor reaches");
        check(!reaches(CBox{10, 10, 0, 100}, landscape) && !reaches(CBox{10, 10, 100, 0}, landscape) && !reaches(CBox{10, 10, -5, 100}, landscape),
              "no size, no reach");
        check(reaches(CBox{100, 2000, 50, 50}, Vector2D{1440, 2560}) && !reaches(CBox{100, 2000, 50, 50}, Vector2D{2560, 1440}),
              "the transformed size decides on a rotated monitor");
    }

    if (s_failures)
        std::printf("%d check(s) failed\n", s_failures);
    else
        std::printf("all checks passed\n");
    return s_failures ? 1 : 0;
}
