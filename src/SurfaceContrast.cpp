#include "SurfaceContrast.hpp"

#include <algorithm>
#include <cmath>

namespace SurfaceContrast {

namespace {

constexpr float LUMA_R = 0.2126f;
constexpr float LUMA_G = 0.7152f;
constexpr float LUMA_B = 0.0722f;

// A bisection of the alpha range this many times is within 0.001 of the exact answer.
constexpr int BISECTION_STEPS = 10;

float luma(const SRgb& color) noexcept {
    return color.r * LUMA_R + color.g * LUMA_G + color.b * LUMA_B;
}

float smoothstep(float low, float high, float value) noexcept {
    const float t = std::clamp((value - low) / (high - low), 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

SRgb mix(const SRgb& a, const SRgb& b, float amount) noexcept {
    return {a.r + (b.r - a.r) * amount, a.g + (b.g - a.g) * amount, a.b + (b.b - a.b) * amount};
}

SRgb clamp01(const SRgb& color) noexcept {
    return {std::clamp(color.r, 0.0f, 1.0f), std::clamp(color.g, 0.0f, 1.0f), std::clamp(color.b, 0.0f, 1.0f)};
}

} // namespace

float srgbToLinear(float encoded) noexcept {
    const float value = std::clamp(encoded, 0.0f, 1.0f);
    return value <= 0.04045f ? value / 12.92f : std::pow((value + 0.055f) / 1.055f, 2.4f);
}

float relativeLuminance(const SRgb& color) noexcept {
    return LUMA_R * srgbToLinear(color.r) + LUMA_G * srgbToLinear(color.g) + LUMA_B * srgbToLinear(color.b);
}

float contrastRatio(const SRgb& a, const SRgb& b) noexcept {
    const float first  = relativeLuminance(a);
    const float second = relativeLuminance(b);
    return (std::max(first, second) + 0.05f) / (std::min(first, second) + 0.05f);
}

float lumCurve(float lum) noexcept {
    return smoothstep(0.25f, 0.55f, lum);
}

SRgb toneMap(const SRgb& input, const STone& tone) noexcept {
    return toneMapWith(input, tone, lumCurve(luma(input)));
}

SRgb toneMapWith(const SRgb& input, const STone& tone, float curve) noexcept {
    // the shader's blurredLum: of the backdrop, before any of the steps below
    const float backdropLum = luma(input);

    SRgb color = mix({backdropLum, backdropLum, backdropLum}, input, tone.saturation);

    const float dim = tone.brightness * (1.0f - tone.adaptiveDim * curve);
    color           = {color.r * dim, color.g * dim, color.b * dim};

    const float boost = tone.adaptiveBoost * (1.0f - curve) * 0.5f;
    color             = {color.r + boost, color.g + boost, color.b + boost};

    color = mix({0.5f, 0.5f, 0.5f}, color, tone.contrast);

    const float currentLum = luma(color);
    const float saturationSpan =
        std::max(color.r, std::max(color.g, color.b)) - std::min(color.r, std::min(color.g, color.b));
    const float darkFactor = 1.0f - tone.vibrancyDarkness * (1.0f - backdropLum);
    return mix({currentLum, currentLum, currentLum}, color, 1.0f + tone.vibrancy * saturationSpan * darkFactor);
}

SRgb shownColor(const SRgb& backdrop, const SSettings& settings, float alpha) noexcept {
    const SRgb styled = mix(toneMap(backdrop, settings.tone), settings.tint, settings.styleAlpha);
    return clamp01(mix(styled, settings.gain, alpha));
}

float worstContrast(const TCells& cells, const SSettings& settings, float alpha) noexcept {
    float worst = TARGET_MAX;
    for (const auto& cell : cells) {
        if (!(cell.coverage >= MIN_COVERAGE))
            continue;
        worst = std::min(worst, contrastRatio(settings.text, shownColor(cell.color, settings, alpha)));
    }
    return worst;
}

SRgb mixAccent(const SRgb& base, const SRgb& accent, float amount) noexcept {
    return mix(base, accent,amount > 0.0f ? std::min(amount, 1.0f) : 0.0f);
}

float gainFloorOf(const SSettings& settings) noexcept {
    // not std::clamp: a NaN reads as 0
    return settings.gainFloor > 0.0f ? std::min(settings.gainFloor, 1.0f) : 0.0f;
}

float gainCeilingOf(const SSettings& settings) noexcept {
    const float ceiling = settings.gainCeiling > 0.0f ? std::min(settings.gainCeiling, 1.0f) : 0.0f;
    return std::max(ceiling, gainFloorOf(settings));
}

float targetAlpha(const TCells& cells, const SSettings& settings) noexcept {
    const float floorAlpha = gainFloorOf(settings);
    const float ceilAlpha  = gainCeilingOf(settings);
    const float target     = settings.target > 0.0f ? std::min(settings.target, TARGET_MAX) : 0.0f;

    if (!(target > 0.0f) || !(floorAlpha < ceilAlpha))
        return floorAlpha;

    const auto reaches = [&](float alpha) { return worstContrast(cells, settings, alpha) >= target; };

    if (reaches(floorAlpha))
        return floorAlpha;

    // a tint that is no better against the text than the backdrop only makes it worse
    if (!reaches(ceilAlpha))
        return worstContrast(cells, settings, ceilAlpha) >= worstContrast(cells, settings, floorAlpha) ? ceilAlpha : floorAlpha;

    // invariant: `low` misses the target, `high` reaches it
    float low  = floorAlpha;
    float high = ceilAlpha;
    for (int step = 0; step < BISECTION_STEPS; step++) {
        const float middle = 0.5f * (low + high);
        if (reaches(middle))
            high = middle;
        else
            low = middle;
    }
    return high;
}

float stepAlpha(float current, float target, float seconds) noexcept {
    if (std::abs(target - current) <= SETTLE_EPSILON)
        return target;

    const float constant = target > current ? RISE_SECONDS : FALL_SECONDS;
    const float next     = current + (target - current) * (1.0f - std::exp(-std::max(seconds, 0.0f) / constant));
    return std::abs(target - next) <= SETTLE_EPSILON ? target : next;
}

bool CAlphaEase::step(float target, float seconds) noexcept {
    if (!m_seen) {
        m_seen   = true;
        m_alpha  = target;
        m_moving = false;
        return false;
    }

    if (m_alpha != target) {
        // the first step of a move has no previous frame to measure from
        m_alpha = stepAlpha(m_alpha, target, m_moving ? seconds : 0.0f);
    }

    m_moving = m_alpha != target;
    return m_moving;
}

SGrid gridFor(double widthPx, double heightPx) noexcept {
    const auto axis = [](double px) { return std::clamp(static_cast<int>(std::lround(px / MAP_CELL_PX)), 1, MAP_MAX_AXIS); };
    SGrid      grid{axis(widthPx), axis(heightPx)};
    while (grid.nx * grid.ny > MAP_MAX_CELLS) {
        if (grid.nx >= grid.ny)
            grid.nx--;
        else
            grid.ny--;
    }
    return grid;
}

namespace {

// The smallest gain alpha at which this cell reaches the target, shown through the tone `curve` gives it.
float cellNeed(const SCell& cell, const SSettings& settings, float curve) noexcept {
    const float floorAlpha = gainFloorOf(settings);
    const float ceilAlpha  = gainCeilingOf(settings);
    const float target     = settings.target > 0.0f ? std::min(settings.target, TARGET_MAX) : 0.0f;

    if (!(target > 0.0f) || !(floorAlpha < ceilAlpha) || !(cell.coverage >= MIN_COVERAGE))
        return floorAlpha;

    const SRgb  toned = toneMapWith(cell.color, settings.tone, curve);
    const SRgb  styled = mix(toned, settings.tint, settings.styleAlpha);
    const auto  ratio  = [&](float alpha) { return contrastRatio(settings.text, clamp01(mix(styled, settings.gain, alpha))); };

    if (ratio(floorAlpha) >= target)
        return floorAlpha;
    if (!(ratio(ceilAlpha) >= target))
        return ratio(ceilAlpha) >= ratio(floorAlpha) ? ceilAlpha : floorAlpha;

    float low  = floorAlpha;
    float high = ceilAlpha;
    for (int step = 0; step < BISECTION_STEPS; step++) {
        const float middle = 0.5f * (low + high);
        if (ratio(middle) >= target)
            high = middle;
        else
            low = middle;
    }
    return high;
}

// A gaussian of `sigma` cells along one axis, weights renormalised at the edges.
void blurAxis(std::array<float, MAP_MAX_CELLS>& values, SGrid grid, bool horizontal, float sigma) noexcept {
    if (!(sigma > 0.05f))
        return;

    const int                        length = horizontal ? grid.nx : grid.ny;
    const int                        lines  = horizontal ? grid.ny : grid.nx;
    const int                        radius = std::min(static_cast<int>(std::ceil(3.0f * sigma)), length - 1);
    std::array<float, MAP_MAX_CELLS> out{};

    for (int line = 0; line < lines; line++) {
        for (int at = 0; at < length; at++) {
            float sum = 0.0f, weights = 0.0f;
            for (int k = std::max(0, at - radius); k <= std::min(length - 1, at + radius); k++) {
                const float distance = static_cast<float>(k - at);
                const float weight   = std::exp(-0.5f * distance * distance / (sigma * sigma));
                const int   index    = horizontal ? line * grid.nx + k : k * grid.nx + line;
                sum += weight * values[index];
                weights += weight;
            }
            out[horizontal ? line * grid.nx + at : at * grid.nx + line] = weights > 0.0f ? sum / weights : 0.0f;
        }
    }
    values = out;
}

} // namespace

void localTargets(const TLocalCells& cells, SGrid grid, double widthPx, double heightPx, const SSettings& settings, SLocalTargets& out) noexcept {
    const int   count  = grid.nx * grid.ny;
    // at least 1 px: the blur's sigma in cells stays finite
    const float cellW  = std::max(static_cast<float>(widthPx / grid.nx), 1.0f);
    const float cellH  = std::max(static_cast<float>(heightPx / grid.ny), 1.0f);
    const float spread = std::clamp(settings.spreadPx, 1.0f, 100000.0f);

    // luminance of the cell mean, as the shader's blurredLum; a cell off the screen takes the average of the others
    float sum = 0.0f;
    int   seen = 0;
    for (int i = 0; i < count; i++) {
        if (cells[i].coverage >= MIN_COVERAGE) {
            out.lum[i] = luma(cells[i].color);
            sum += out.lum[i];
            seen++;
        }
    }
    const float fallback = seen > 0 ? sum / static_cast<float>(seen) : 0.5f;
    for (int i = 0; i < count; i++) {
        if (!(cells[i].coverage >= MIN_COVERAGE))
            out.lum[i] = fallback;
    }

    // what dim and boost read: sigma = spread / 2 px, in cells per axis
    blurAxis(out.lum, grid, true, 0.5f * spread / cellW);
    blurAxis(out.lum, grid, false, 0.5f * spread / cellH);

    std::array<float, MAP_MAX_CELLS> need{};
    for (int i = 0; i < count; i++)
        need[i] = cellNeed(cells[i], settings, lumCurve(out.lum[i]));

    for (int y = 0; y < grid.ny; y++) {
        for (int x = 0; x < grid.nx; x++) {
            float best = gainFloorOf(settings);
            for (int v = 0; v < grid.ny; v++) {
                for (int u = 0; u < grid.nx; u++) {
                    const float dx = static_cast<float>(u - x) * cellW;
                    const float dy = static_cast<float>(v - y) * cellH;
                    best           = std::max(best, need[v * grid.nx + u] - std::sqrt(dx * dx + dy * dy) / spread);
                }
            }
            out.alpha[y * grid.nx + x] = std::min(best, gainCeilingOf(settings));
        }
    }
}

bool CLocalEase::step(const SLocalTargets& targets, SGrid grid, float seconds) noexcept {
    const int count = grid.nx * grid.ny;

    if (!m_seen || !(grid == m_grid)) {
        m_values = targets;
        m_grid   = grid;
        m_seen   = true;
        m_moving = false;
        return false;
    }

    // the first step of a move has no previous frame to measure from
    const float dt     = m_moving ? seconds : 0.0f;
    bool        moving = false;
    for (int i = 0; i < count; i++) {
        m_values.alpha[i] = stepAlpha(m_values.alpha[i], targets.alpha[i], dt);
        m_values.lum[i]   = stepAlpha(m_values.lum[i], targets.lum[i], dt);
        moving            = moving || m_values.alpha[i] != targets.alpha[i] || m_values.lum[i] != targets.lum[i];
    }
    m_moving = moving;
    return moving;
}

} // namespace SurfaceContrast
