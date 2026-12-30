#pragma once

#include <algorithm>
#include <cmath>

// How a blur setting becomes passes over a smaller sample (docs/blur.md). Pure maths, so tests reach it.
namespace GlassRenderer {

// Half resolution makes a pass 4x cheaper. A weaker blur than this shows the larger texels.
inline constexpr int   BLUR_DOWNSCALE_MAX       = 2;
inline constexpr float BLUR_DOWNSCALE_THRESHOLD = 0.35f; // min blur_strength for downscale

// Quarter resolution, for a blur at least this wide there: variance, in quarter-resolution texels.
inline constexpr int   BLUR_DOWNSCALE_QUARTER    = 4;
inline constexpr float BLUR_QUARTER_MIN_VARIANCE = 2.0f;
// The variance the larger texels add by themselves, averaged on the way in and interpolated on the way
// out: (4^2 - 2^2) / 12 + (4^2 - 2^2) / 6 framebuffer pixels, in quarter-resolution texels.
inline constexpr float BLUR_QUARTER_OWN_VARIANCE = 3.0f / 16.0f;

// Tap cap in gaussianblur.frag's `min(int(ceil(blurRadius)), 8)` (Shaders.hpp) — the
// per-pass radius where taps stop tracking radius 1:1 and the shader's designed ~3 sigma
// coverage starts truncating. Named here so foldBlurPasses() cannot drift from the shader's cap.
inline constexpr float BLUR_SHADER_TAP_CAP = 8.0f;

// Result of folding N blur passes at a fixed radius into fewer, larger-radius passes.
// See foldBlurPasses().
struct SFoldedBlur {
    float radius;
    int   iterations;
};

// Gaussian semigroup identity: N passes at `radius` produce the same total blur as one pass
// at `radius * sqrt(N)`, so N passes of sigma compound rather than average (blurBackground()
// reuses the same radius every pass). Finds the smallest pass count N' whose own per-pass
// radius (r_total / sqrt(N')) stays at or under the shader's tap cap, preserving the
// requested total blur while cutting fetches. Only ever returns fewer passes than requested:
// when the derived N' would be >= the input iterations (the fold would cost the same amount
// of work or more — e.g. a wide single-pass radius needing many passes to stay untruncated),
// the input is returned unchanged.
[[nodiscard]] inline SFoldedBlur foldBlurPasses(float radius, int iterations) noexcept {
    const float totalRadius      = radius * std::sqrt(static_cast<float>(iterations));
    const float cappedRatio      = totalRadius / BLUR_SHADER_TAP_CAP;
    const int   foldedIterations = std::max(1, static_cast<int>(std::ceil(cappedRatio * cappedRatio)));

    if (foldedIterations >= iterations)
        return {radius, iterations};

    return {totalRadius / std::sqrt(static_cast<float>(foldedIterations)), foldedIterations};
}

// How a style blurs its sample, in sample texels, after blur_fold.
struct SBlur {
    float radius     = 0.0f;
    int   iterations = 1;
    int   downscale  = 1;
};

// Variance, in texels, of one gaussianblur.frag pass: under sigma^2, as its taps stop short.
[[nodiscard]] inline float blurPassVariance(float radius) noexcept {
    const float sigma  = std::max(radius / 3.0f, 0.001f);
    const int   taps   = static_cast<int>(std::ceil(std::min(radius, BLUR_SHADER_TAP_CAP)));
    float       total  = 1.0f;
    float       spread = 0.0f;
    for (int tap = 1; tap <= taps; tap++) {
        const float squared = static_cast<float>(tap * tap);
        const float weight  = 2.0f * std::exp(-0.5f * squared / (sigma * sigma));
        total += weight;
        spread += weight * squared;
    }
    return spread / total;
}

// The same blur over a sample of quarter resolution, or `half` itself where the larger texels could show.
[[nodiscard]] inline SBlur quarterBlur(const SBlur& half) noexcept {
    // what the half-resolution passes really spread, not what they were asked to: a wide one is cut short
    const float variance = blurPassVariance(half.radius) * static_cast<float>(half.iterations) / 4.0f - BLUR_QUARTER_OWN_VARIANCE;
    if (!(variance >= BLUR_QUARTER_MIN_VARIANCE))
        return half;

    const float capSigma   = BLUR_SHADER_TAP_CAP / 3.0f;
    const int   iterations = std::max(1, static_cast<int>(std::ceil(variance / (capSigma * capSigma))));
    const float wanted     = variance / static_cast<float>(iterations);
    const float radius     = 3.0f * std::sqrt(wanted);
    // these passes stop short a little too: widen them by what that loses
    return {radius * std::sqrt(wanted / blurPassVariance(radius)), iterations, BLUR_DOWNSCALE_QUARTER};
}

[[nodiscard]] inline SBlur blurOf(float strength, int iterations, bool fold, bool allowQuarter) noexcept {
    SBlur blur;
    blur.downscale  = strength >= BLUR_DOWNSCALE_THRESHOLD ? BLUR_DOWNSCALE_MAX : 1;
    blur.radius     = strength * 12.0f / static_cast<float>(blur.downscale);
    blur.iterations = std::clamp(iterations, 1, 5);
    if (!fold)
        return blur;

    const SFoldedBlur folded = foldBlurPasses(blur.radius, blur.iterations);
    blur.radius     = folded.radius;
    blur.iterations = folded.iterations;
    return allowQuarter && blur.downscale == BLUR_DOWNSCALE_MAX ? quarterBlur(blur) : blur;
}

// Sample texels per texel of the frosted copy (Frost.hpp), each way. Over a quarter-resolution sample the copy is
// not made smaller still: its taps are capped, so larger texels would spread a strong frost_blur wider.
[[nodiscard]] constexpr int frostShrink(int downscale) noexcept {
    return downscale == BLUR_DOWNSCALE_QUARTER ? 1 : 2;
}

} // namespace GlassRenderer
