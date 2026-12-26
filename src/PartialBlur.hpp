#pragma once

#include <hyprutils/math/Box.hpp>
#include <hyprutils/math/Region.hpp>
#include <hyprutils/math/Vector2D.hpp>

#include <algorithm>
#include <cmath>
#include <optional>

// Blurring again only the part of a glass sample a change can reach (docs/partial-blur.md).
// Pure region maths, so tests reach it.
namespace PartialBlur {

using Hyprutils::Math::CBox;
using Hyprutils::Math::CRegion;
using Hyprutils::Math::Vector2D;

// More rectangles than this cost more in draw calls than their bounding box does in pixels.
inline constexpr size_t MAX_RECTS = 8;
// A region of more rectangles is taken as its bounding box: the maths on it runs on every commit, and
// building a region one rectangle at a time gets slow fast (measured: 2 ms for 256 of them).
inline constexpr size_t MAX_MAPPED_RECTS = 32;
// A plan redrawing more than this share of the whole sample is not worth its extra care.
inline constexpr double MAX_SHARE = 0.75;

// How far a change shows, as of the settings the sample was blurred and drawn with.
struct SReach {
    int  passTexels = 0; // how far one blur pass reads, in sample texels
    int  iterations = 0; // horizontal + vertical pass pairs
    int  lookPx     = 0; // how far from its own place a glass pixel reads the sample, in framebuffer pixels
    bool operator==(const SReach&) const = default;

    [[nodiscard]] int blurTexels() const { return passTexels * iterations; }
};

// Where the sample lies in the framebuffer.
struct SGrid {
    int    width = 1, height = 1;     // sample size, texels
    int    originX = 0, originY = 0;  // framebuffer pixel under texel (0, 0)
    double scaleX = 1.0, scaleY = 1.0; // texels per framebuffer pixel
    CBox   read;                      // framebuffer pixels the sample is read from

    [[nodiscard]] CBox texels() const { return CBox{0.0, 0.0, static_cast<double>(width), static_cast<double>(height)}; }
};

struct SPlan {
    CRegion output; // texels to blur anew
    CRegion input;  // texels that need the unblurred backdrop for it: output plus the blur's reach
    CRegion source; // framebuffer pixels the input is read from: a frame must redraw them all
    CRegion shown;  // framebuffer pixels where the glass can look different
    CRegion screen; // framebuffer pixels to redraw: source and shown
};

[[nodiscard]] inline CRegion capped(const CRegion& region, size_t rects) {
    int count = 0;
    pixman_region32_rectangles(region.pixman(), &count);
    return static_cast<size_t>(count) > rects ? CRegion(region.copy().getExtents()) : region;
}

// Region maths by hand, always rounding outward: CRegion rounds to nearest.
[[nodiscard]] inline CRegion mapped(const CRegion& region, const Vector2D& scale, const Vector2D& offset, double margin) {
    CRegion out;
    capped(region, MAX_MAPPED_RECTS).forEachRect([&](const auto& rect) {
        const double x1 = std::floor(rect.x1 * scale.x + offset.x) - margin;
        const double y1 = std::floor(rect.y1 * scale.y + offset.y) - margin;
        const double x2 = std::ceil(rect.x2 * scale.x + offset.x) + margin;
        const double y2 = std::ceil(rect.y2 * scale.y + offset.y) + margin;
        out.add(CBox{x1, y1, x2 - x1, y2 - y1});
    });
    return out;
}

[[nodiscard]] inline CRegion grown(const CRegion& region, double by, const CBox& bounds) {
    return mapped(region, {1.0, 1.0}, {0.0, 0.0}, by).intersect(bounds);
}

[[nodiscard]] inline double areaOf(const CRegion& region) {
    double area = 0.0;
    region.forEachRect([&](const auto& rect) { area += static_cast<double>(rect.x2 - rect.x1) * (rect.y2 - rect.y1); });
    return area;
}

// Layout coordinates (logical) to a monitor's framebuffer pixels.
[[nodiscard]] inline CRegion toPixels(const CRegion& layout, const Vector2D& monitorPosition, double monitorScale) {
    return mapped(layout, {monitorScale, monitorScale}, {-monitorPosition.x * monitorScale, -monitorPosition.y * monitorScale}, 0.0);
}

[[nodiscard]] inline CRegion toLayout(const CRegion& pixels, const Vector2D& monitorPosition, double monitorScale) {
    return mapped(pixels, {1.0 / monitorScale, 1.0 / monitorScale}, monitorPosition, 0.0);
}

// What the pass pair `iteration` must write for the ones after it to be right: the horizontal
// pass, then the vertical one. The last vertical pass writes `output` itself.
[[nodiscard]] inline CRegion horizontalTarget(const CRegion& output, const SReach& reach, int iteration, const CBox& texels) {
    return grown(output, static_cast<double>(reach.passTexels) * (reach.iterations - iteration), texels);
}
[[nodiscard]] inline CRegion verticalTarget(const CRegion& output, const SReach& reach, int iteration, const CBox& texels) {
    return grown(output, static_cast<double>(reach.passTexels) * (reach.iterations - 1 - iteration), texels);
}

// `changed` in framebuffer pixels. An empty output: the change is outside what the sample reads.
[[nodiscard]] inline SPlan planFor(const CRegion& changed, const SGrid& grid, const SReach& reach) {
    const auto toTexels = [&](const CRegion& pixels) {
        // two texels more: a scaled blit reads its neighbours, and its offsets are truncated at a screen edge
        return mapped(pixels, {grid.scaleX, grid.scaleY}, {-grid.originX * grid.scaleX, -grid.originY * grid.scaleY}, 2.0).intersect(grid.texels());
    };
    const auto toFramebuffer = [&](const CRegion& texels, double margin) {
        return mapped(texels, {1.0 / grid.scaleX, 1.0 / grid.scaleY}, {static_cast<double>(grid.originX), static_cast<double>(grid.originY)}, margin)
            .intersect(grid.read);
    };

    SPlan   plan;
    const CRegion seen = capped(changed.copy().intersect(grid.read), MAX_RECTS);
    if (seen.empty())
        return plan;

    plan.output = grown(toTexels(seen), reach.blurTexels(), grid.texels());
    plan.input  = grown(plan.output, reach.blurTexels(), grid.texels());
    plan.source = toFramebuffer(plan.input, 3.0);
    plan.shown  = toFramebuffer(plan.output, reach.lookPx + 1.0);
    plan.screen = plan.shown.copy().add(plan.source);
    return plan;
}

[[nodiscard]] inline bool worthIt(const SPlan& plan, const SGrid& grid) {
    return areaOf(plan.screen) <= MAX_SHARE * grid.read.w * grid.read.h;
}

// What changed behind a glass since its sample: nothing, an area in layout coordinates, or all of it.
class CStale {
  public:
    // nullopt: everything
    void add(const std::optional<CRegion>& changed) {
        m_any = true;
        if (!changed)
            m_whole = true;
        if (m_whole)
            m_area.clear();
        else
            m_area = capped(m_area.add(*changed), MAX_MAPPED_RECTS);
    }
    void clear() {
        m_any = m_whole = false;
        m_area.clear();
    }

    [[nodiscard]] bool covers(const std::optional<CRegion>& changed) const {
        return m_whole || (m_any && changed && changed->copy().subtract(m_area).empty());
    }
    [[nodiscard]] bool any() const { return m_any; }
    [[nodiscard]] bool whole() const { return m_whole; }
    // nullopt: everything. Only for any().
    [[nodiscard]] std::optional<CRegion> change() const { return m_whole ? std::nullopt : std::optional(m_area); }

  private:
    bool    m_any   = false;
    bool    m_whole = false;
    CRegion m_area;
};

} // namespace PartialBlur
