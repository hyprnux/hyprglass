// Checks of the blur plan (BlurPlan) against a replay of the taps of gaussianblur.frag: no framework, no Hyprland, no GL.
// Runs every check and exits non-zero if any failed.
#include "BlurPlan.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>

using namespace GlassRenderer;

namespace {

int s_failures = 0;

void check(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "ok    " : "FAILED", what);
    if (!ok)
        s_failures++;
}

bool same(const SBlur& a, const SBlur& b) {
    return a.radius == b.radius && a.iterations == b.iterations && a.downscale == b.downscale;
}

// ── replay ──────────────────────────────────────────────────────────────────
// Widths are variances, in framebuffer pixels: those of blurs one after the other add up.

// one pass of gaussianblur.frag, in texels: pairs of taps read as one, between the two texels
double passVariance(float radius) {
    const float sigma     = std::max(radius / 3.0f, 0.001f);
    const float invSigma2 = -0.5f / (sigma * sigma);
    const int   samples   = std::min(static_cast<int>(std::ceil(radius)), 8);

    double total = 1.0, spread = 0.0;
    for (int i = 1; i <= samples; i += 2) {
        const double w1 = std::exp(i * i * invSigma2), w2 = i + 1 <= samples ? std::exp((i + 1) * (i + 1) * invSigma2) : 0.0;
        if (w1 + w2 < 0.0001)
            continue;
        total += 2.0 * (w1 + w2);
        spread += 2.0 * (w1 * i * i + w2 * (i + 1) * (i + 1));
    }
    return spread / total;
}

double passes(float radius, int iterations, int texel) {
    return passVariance(radius) * iterations * texel * texel;
}

// the mean of texel x texel pixels on the way in, linear filtering between texels on the way out
double meanOf(int texel) {
    return (texel * texel - 1) / 12.0;
}
double filtering(int texel) {
    return texel * texel / 6.0;
}

double widthOf(const SBlur& blur) {
    return meanOf(blur.downscale) + passes(blur.radius, blur.iterations, blur.downscale) + filtering(blur.downscale);
}

// The whole of a frosted glass, its copy built as CGlassDecoration::renderPass() does. The copy's own mean goes on
// from the sample's: together they are the mean over one texel of the copy.
double frostedWidth(const SBlur& base, float frostBlur, int shrink) {
    const int         texel  = base.downscale * shrink;
    const SFoldedBlur folded = foldBlurPasses(frostBlur * 12.0f / static_cast<float>(texel), 2);
    return passes(base.radius, base.iterations, base.downscale) + meanOf(texel) + passes(folded.radius, folded.iterations, texel) + filtering(texel);
}

double sigmaRatio(double variance, double other) {
    return std::sqrt(variance / other);
}

// Every setting a config can hold and some it should not, as (strength, iterations)
template <typename Each>
void forEachSetting(Each&& each) {
    for (int step = 0; step <= 600; step++) {
        for (int iterations = 1; iterations <= 5; iterations++)
            each(static_cast<float>(step) / 100.0f, iterations);
    }
}

// ── checks ──────────────────────────────────────────────────────────────────

void foldChecks() {
    const SFoldedBlur one = foldBlurPasses(3.0f, 4);
    check(one.iterations == 1 && std::fabs(one.radius - 6.0f) < 1e-5f, "four passes of radius 3 fold into one of 6");
    const SFoldedBlur kept = foldBlurPasses(12.0f, 3);
    check(kept.iterations == 3 && kept.radius == 12.0f, "a fold that would not save a pass changes nothing");

    bool fewer = true, sameTotal = true, capped = true;
    for (int step = 1; step <= 400; step++) {
        for (int iterations = 1; iterations <= 5; iterations++) {
            const float       radius = static_cast<float>(step) / 10.0f;
            const SFoldedBlur folded = foldBlurPasses(radius, iterations);
            const float       asked = radius * radius * static_cast<float>(iterations), got = folded.radius * folded.radius * static_cast<float>(folded.iterations);
            fewer &= folded.iterations >= 1 && folded.iterations <= iterations;
            sameTotal &= std::fabs(got - asked) <= 1e-4f * asked;
            capped &= folded.iterations == iterations || folded.radius <= BLUR_SHADER_TAP_CAP * 1.0001f;
        }
    }
    check(fewer, "a fold never takes more passes");
    check(sameTotal, "it asks for the same total blur");
    check(capped, "its passes stay within the shader's taps");
}

void thresholdChecks() {
    const float under = std::nextafter(BLUR_DOWNSCALE_THRESHOLD, 0.0f);
    check(blurOf(under, 1, true, true).downscale == 1 && blurOf(BLUR_DOWNSCALE_THRESHOLD, 1, true, true).downscale == BLUR_DOWNSCALE_MAX,
          "half resolution starts at its threshold");
    check(blurOf(1.0f, 0, false, true).iterations == 1 && blurOf(1.0f, 99, false, true).iterations == 5, "the pass count stays from 1 to 5");
    const SBlur none = blurOf(0.0f, 3, true, true);
    check(none.radius == 0.0f && none.downscale == 1, "no blur at strength 0");

    bool unfolded = true, refused = true, atVariance = true, bothSides[2] = {};
    forEachSetting([&](float strength, int iterations) {
        const int   downscale = strength >= BLUR_DOWNSCALE_THRESHOLD ? 2 : 1;
        const SBlur off       = blurOf(strength, iterations, false, true);
        unfolded &= same(off, {strength * 12.0f / static_cast<float>(downscale), iterations, downscale});

        const SBlur half = blurOf(strength, iterations, true, false), plan = blurOf(strength, iterations, true, true);
        refused &= half.downscale == downscale;
        if (downscale != 2) {
            atVariance &= same(plan, half);
            return;
        }
        // what the passes must still spread at a quarter, in its texels
        const double wanted = passVariance(half.radius) * half.iterations / 4.0 - 3.0 / 16.0;
        if (std::fabs(wanted - BLUR_QUARTER_MIN_VARIANCE) < 1e-3)
            return; // rounding decides
        const bool quarter = wanted > BLUR_QUARTER_MIN_VARIANCE;
        atVariance &= quarter ? plan.downscale == BLUR_DOWNSCALE_QUARTER : same(plan, half);
        bothSides[quarter] = true;
    });
    check(unfolded, "blur_fold off: every pass at the configured radius, never a quarter");
    check(refused, "no quarter where it is not allowed");
    check(atVariance && bothSides[0] && bothSides[1], "a quarter exactly where the blur is wide enough there, the half-resolution plan elsewhere");
}

void quarterChecks() {
    bool   passMaths = true, fewerPasses = true;
    double narrowest = 1.0, widest = 1.0;
    int    quarters = 0;
    for (int step = 0; step <= 400; step++)
        passMaths &= std::fabs(blurPassVariance(static_cast<float>(step) / 10.0f) - passVariance(static_cast<float>(step) / 10.0f)) < 1e-2;
    forEachSetting([&](float strength, int iterations) {
        const SBlur half = blurOf(strength, iterations, true, false), quarter = blurOf(strength, iterations, true, true);
        if (quarter.downscale != BLUR_DOWNSCALE_QUARTER)
            return;
        quarters++;
        fewerPasses &= quarter.iterations >= 1 && quarter.iterations <= half.iterations;
        const double ratio = sigmaRatio(widthOf(quarter), widthOf(half));
        narrowest          = std::min(narrowest, ratio);
        widest             = std::max(widest, ratio);
    });
    std::printf("       %d plans at a quarter, %.4f to %.4f times as wide as at half resolution\n", quarters, narrowest, widest);
    check(passMaths, "the spread of a pass is that of the shader's taps");
    check(quarters > 1000 && narrowest > 0.98 && widest < 1.02, "a quarter blurs as wide as half resolution, within 2%");
    check(fewerPasses, "and never with more passes");
}

void frostChecks() {
    check(frostShrink(1) == 2 && frostShrink(BLUR_DOWNSCALE_MAX) == 2, "the frosted copy is half the size of a full or half-resolution sample");
    check(BLUR_DOWNSCALE_QUARTER * frostShrink(BLUR_DOWNSCALE_QUARTER) == BLUR_DOWNSCALE_MAX * frostShrink(BLUR_DOWNSCALE_MAX),
          "and the same size over a quarter as over half resolution");

    double narrowest = 1.0, widest = 1.0;
    forEachSetting([&](float strength, int iterations) {
        const SBlur half = blurOf(strength, iterations, true, false), quarter = blurOf(strength, iterations, true, true);
        if (quarter.downscale != BLUR_DOWNSCALE_QUARTER)
            return;
        for (int step = 1; step <= 40; step++) { // frost_blur to 10, its maximum
            const float  frostBlur = static_cast<float>(step) / 4.0f;
            const double ratio     = sigmaRatio(frostedWidth(quarter, frostBlur, frostShrink(quarter.downscale)), frostedWidth(half, frostBlur, frostShrink(half.downscale)));
            narrowest              = std::min(narrowest, ratio);
            widest                 = std::max(widest, ratio);
        }
    });
    std::printf("       frosted glass over a quarter: %.4f to %.4f times as wide as over half resolution\n", narrowest, widest);
    check(narrowest > 0.95 && widest < 1.02, "frosted glass is as wide over a quarter as over half resolution, within 5%, at every frost_blur");
}

} // namespace

int main() {
    foldChecks();
    thresholdChecks();
    quarterChecks();
    frostChecks();

    if (s_failures)
        std::printf("%d check(s) failed\n", s_failures);
    else
        std::printf("all checks passed\n");
    return s_failures ? 1 : 0;
}
