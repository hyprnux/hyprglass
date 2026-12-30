// Checks of the region maths of a partial blur (PartialBlur) against a CPU replay of the sample blit, the blur
// passes and the reads of the glass shader: no framework, no Hyprland, no GL.
// Runs every check and exits non-zero if any failed. Needs hyprutils and pixman for CRegion.
#include "PartialBlur.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <random>
#include <string>
#include <vector>

using namespace PartialBlur;

namespace {

int s_failures = 0;

void check(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "ok    " : "FAILED", what);
    if (!ok)
        s_failures++;
}

int rectCount(const CRegion& region) {
    int count = 0;
    region.forEachRect([&](const auto&) { count++; });
    return count;
}

bool contains(const CRegion& outer, const CRegion& inner) {
    return inner.copy().subtract(outer).empty();
}

bool same(const CRegion& a, const CRegion& b) {
    return contains(a, b) && contains(b, a);
}

bool isBox(const CRegion& region, double x, double y, double w, double h) {
    const bool ok = same(region, CRegion(x, y, w, h));
    if (!ok) {
        const CBox got = region.copy().getExtents();
        std::printf("       got %g,%g %gx%g in %d rects, expected %g,%g %gx%g\n", got.x, got.y, got.w, got.h, rectCount(region), x, y, w, h);
    }
    return ok;
}

// `count` one-pixel rectangles, none touching another
CRegion scattered(int count, int columns, int spacing) {
    CRegion region;
    for (int i = 0; i < count; i++)
        region.add((i % columns) * spacing, (i / columns) * spacing, 1, 1);
    return region;
}

// ── replay of src/GlassRenderer.cpp: sampleMapFor(), gridOf(), the blit of sampleBackground() ──
// and of gaussianblur.frag. None of it goes through the region maths under test.

constexpr int SAMPLE_PADDING_PX = 60;

struct SSampleMap {
    int   fullWidth, fullHeight, srcX0, srcY0, srcX1, srcY1, readX0, readY0, readX1, readY1, width, height;
    float scaleX, scaleY;
};

struct SCase {
    int     framebufferWidth = 0, framebufferHeight = 0;
    int     x = 0, y = 0, width = 0, height = 0; // the window, framebuffer pixels
    int     downscale  = 1;
    float   radius     = 0.0f;
    int     iterations = 1;
    int     lookPx     = 2;
    CRegion changed; // framebuffer pixels whose content changes
    CRegion told;    // what planFor() is told of it
};

SSampleMap sampleMapFor(const SCase& c) {
    const auto bounded = [](double value, double low, double high) { return value > low ? std::min(value, high) : low; };
    const double fbw = c.framebufferWidth, fbh = c.framebufferHeight;
    const double left   = bounded(c.x, 0.0, fbw);
    const double top    = bounded(c.y, 0.0, fbh);
    const double right  = bounded(c.x + c.width, left, fbw);
    const double bottom = bounded(c.y + c.height, top, fbh);
    const double width  = bounded(c.width, 0.0, fbw);
    const double height = bounded(c.height, 0.0, fbh);

    SSampleMap map;
    map.fullWidth  = static_cast<int>(width) + 2 * SAMPLE_PADDING_PX;
    map.fullHeight = static_cast<int>(height) + 2 * SAMPLE_PADDING_PX;
    map.srcX0      = static_cast<int>(bounded(c.x, 0.0, fbw - width)) - SAMPLE_PADDING_PX;
    map.srcY0      = static_cast<int>(bounded(c.y, 0.0, fbh - height)) - SAMPLE_PADDING_PX;
    map.srcX1      = map.srcX0 + map.fullWidth;
    map.srcY1      = map.srcY0 + map.fullHeight;
    map.readX0     = std::max(map.srcX0, static_cast<int>(left) - SAMPLE_PADDING_PX);
    map.readY0     = std::max(map.srcY0, static_cast<int>(top) - SAMPLE_PADDING_PX);
    map.readX1     = std::min(map.srcX1, static_cast<int>(right) + SAMPLE_PADDING_PX);
    map.readY1     = std::min(map.srcY1, static_cast<int>(bottom) + SAMPLE_PADDING_PX);
    map.width      = std::max(1, map.fullWidth / c.downscale);
    map.height     = std::max(1, map.fullHeight / c.downscale);
    map.scaleX     = static_cast<float>(map.width) / map.fullWidth;
    map.scaleY     = static_cast<float>(map.height) / map.fullHeight;
    return map;
}

SGrid gridOf(const SSampleMap& map, const SCase& c) {
    SGrid grid;
    grid.width   = map.width;
    grid.height  = map.height;
    grid.originX = map.srcX0;
    grid.originY = map.srcY0;
    grid.scaleX  = static_cast<double>(map.width) / map.fullWidth;
    grid.scaleY  = static_cast<double>(map.height) / map.fullHeight;
    grid.read    = CBox{static_cast<double>(map.readX0), static_cast<double>(map.readY0), static_cast<double>(map.readX1 - map.readX0),
                        static_cast<double>(map.readY1 - map.readY0)}
                    .intersection(CBox{0.0, 0.0, static_cast<double>(c.framebufferWidth), static_cast<double>(c.framebufferHeight)});
    return grid;
}

// The framebuffer pixels one texel of the sample is filtered from, along one axis. A texel the blit misses is cleared.
struct STexel {
    std::array<int, 4>   pixel{};
    std::array<float, 4> weight{};
    int                  taps = 0; // 0: cleared
    bool                 cleared() const { return taps == 0; }

    // one filtered read at `at`, where pixel centres are whole numbers, of the pixels first to last
    void read(double at, float share, int first, int last) {
        int    low    = static_cast<int>(std::floor(at));
        double weight = at - low;
        if (weight > 1.0 - 1.0 / 512) { // below what a filter unit resolves
            low++;
            weight = 0.0;
        } else if (weight < 1.0 / 512)
            weight = 0.0;
        add(std::clamp(low, first, last), static_cast<float>(1.0 - weight) * share);
        if (weight > 0.0)
            add(std::clamp(low + 1, first, last), static_cast<float>(weight) * share);
    }

  private:
    void add(int at, float share) {
        pixel[taps]    = at;
        weight[taps++] = share;
    }
};

std::vector<STexel> blitAxis(int texels, int readFrom, int readTo, int mapFrom, int mapTo, float scale, int framebuffer, bool quarter) {
    int from = readFrom, to = readTo;
    int dstFrom = static_cast<int>((from - mapFrom) * scale);
    int dstTo   = texels - static_cast<int>((mapTo - to) * scale);
    if (from < 0) {
        dstFrom += static_cast<int>(-from * scale);
        from = 0;
    }
    if (to > framebuffer) {
        dstTo -= static_cast<int>((to - framebuffer) * scale);
        to = framebuffer;
    }

    std::vector<STexel> axis(texels);
    for (int t = std::max(0, dstFrom); t < std::min(texels, dstTo); t++) {
        if (quarter) { // quartersample.frag: two filtered reads, a pixel to each side of the texel's centre
            const double at = (t + 0.5) / scale + mapFrom - 0.5;
            axis[t].read(at - 1.0, 0.5f, from, to - 1);
            axis[t].read(at + 1.0, 0.5f, from, to - 1);
        } else // GL_LINEAR: the texel's centre mapped into the source, between the two nearest pixel centres
            axis[t].read(from + (t + 0.5 - dstFrom) * (to - from) / (dstTo - dstFrom) - 0.5, 1.0f, 0, framebuffer - 1);
    }
    return axis;
}

struct SBlit {
    std::vector<STexel> x, y;
};

// sampleBackground() truncates its destination offset once for the padding the read leaves out and again for the part
// off the framebuffer. Both at one end, at half resolution, put the blit up to two texels before the grid's place.
// quartersample.frag places each texel by the grid itself: there it only decides which texels are drawn.
bool truncatedTwice(const SSampleMap& map, const SCase& c) {
    return c.downscale == 2 &&
        ((map.readX0 > map.srcX0 && map.readX0 < 0) || (map.readX1 < map.srcX1 && map.readX1 > c.framebufferWidth) ||
         (map.readY0 > map.srcY0 && map.readY0 < 0) || (map.readY1 < map.srcY1 && map.readY1 > c.framebufferHeight));
}

SBlit blitOf(const SSampleMap& map, const SCase& c) {
    return {blitAxis(map.width, map.readX0, map.readX1, map.srcX0, map.srcX1, map.scaleX, c.framebufferWidth, c.downscale == 4),
            blitAxis(map.height, map.readY0, map.readY1, map.srcY0, map.srcY1, map.scaleY, c.framebufferHeight, c.downscale == 4)};
}

// Values, or flags saying "depends on a pixel or texel that is not what it should be".
template <typename T>
struct SImage {
    int            width, height;
    std::vector<T> values;

    SImage(int w, int h, T fill = T{}) : width(w), height(h), values(static_cast<size_t>(w) * h, fill) {}
    T*       row(int y) { return values.data() + static_cast<size_t>(y) * width; }
    const T* row(int y) const { return values.data() + static_cast<size_t>(y) * width; }
};

using SPixels = SImage<float>;
using SFlags  = SImage<uint8_t>;

template <typename Each>
void forEachIn(const CRegion& region, int width, int height, Each&& each) {
    region.forEachRect([&](const auto& rect) {
        for (int y = std::max(0, rect.y1); y < std::min(height, rect.y2); y++) {
            for (int x = std::max(0, rect.x1); x < std::min(width, rect.x2); x++)
                each(x, y);
        }
    });
}

SFlags flagsOf(const CRegion& region, int width, int height) {
    SFlags flags(width, height, 0);
    forEachIn(region, width, height, [&](int x, int y) { flags.row(y)[x] = 1; });
    return flags;
}

void blit(const SPixels& framebuffer, SPixels& sample, const SBlit& axes, const CRegion& clip) {
    forEachIn(clip, sample.width, sample.height, [&](int x, int y) {
        const STexel &h = axes.x[x], &v = axes.y[y];
        if (h.cleared() || v.cleared()) {
            sample.row(y)[x] = 0.0f;
            return;
        }
        float sum = 0.0f;
        for (int j = 0; j < v.taps; j++) {
            const float* row = framebuffer.row(v.pixel[j]);
            for (int i = 0; i < h.taps; i++)
                sum += row[h.pixel[i]] * h.weight[i] * v.weight[j];
        }
        sample.row(y)[x] = sum;
    });
}

// the taps of gaussianblur.frag, its pairs of filtered reads split back into whole texels
struct SKernel {
    static constexpr int  FARTHEST = 9;
    int                   reach    = 0;
    std::array<float, 19> weight{};
};

SKernel kernelFor(float radius) {
    SKernel     kernel;
    const float sigma     = std::max(radius / 3.0f, 0.001f);
    const float invSigma2 = -0.5f / (sigma * sigma);
    const int   samples   = std::min(static_cast<int>(std::ceil(radius)), 8);

    double     total = 1.0;
    const auto add   = [&](int offset, double weight) {
        if (weight <= 0.0)
            return;
        kernel.weight[offset + SKernel::FARTHEST] += static_cast<float>(weight);
        kernel.reach = std::max(kernel.reach, std::abs(offset));
    };
    add(0, 1.0);
    for (int i = 1; i <= samples; i += 2) {
        const float x1 = i, x2 = i + 1;
        const float w1   = std::exp(x1 * x1 * invSigma2);
        const float w2   = i + 1 <= samples ? std::exp(x2 * x2 * invSigma2) : 0.0f;
        const float wSum = w1 + w2;
        if (wSum < 0.0001f)
            continue;
        const float offset   = (x1 * w1 + x2 * w2) / wSum;
        int         low      = static_cast<int>(std::floor(offset));
        double      fraction = offset - low;
        if (fraction > 1.0 - 1.0 / 512) {
            low++;
            fraction = 0.0;
        } else if (fraction < 1.0 / 512)
            fraction = 0.0;
        for (const int side : {1, -1}) {
            add(side * low, wSum * (1.0 - fraction));
            add(side * (low + 1), wSum * fraction);
        }
        total += 2.0 * wSum;
    }
    for (auto& weight : kernel.weight)
        weight = static_cast<float>(weight / total);
    return kernel;
}

void accumulate(float& sum, float value, float weight) {
    sum += value * weight;
}
void accumulate(uint8_t& flag, uint8_t value, float) {
    flag |= value;
}

// One pass over `clip`, reading along x or y, clamped to the edge as the texture is.
template <typename T>
void pass(const SImage<T>& from, SImage<T>& to, bool horizontal, const SKernel& kernel, const CRegion& clip) {
    clip.forEachRect([&](const auto& rect) {
        const int x1 = std::max(0, rect.x1), x2 = std::min(to.width, rect.x2);
        for (int y = std::max(0, rect.y1); y < std::min(to.height, rect.y2); y++) {
            T* out = to.row(y);
            std::fill(out + x1, out + x2, T{});
            for (int k = -kernel.reach; k <= kernel.reach; k++) {
                const float weight = kernel.weight[k + SKernel::FARTHEST];
                if (weight <= 0.0f)
                    continue;
                if (horizontal) {
                    const T*  in    = from.row(y);
                    const int first = std::clamp(-k, x1, x2), last = std::clamp(from.width - k, first, x2);
                    for (int x = x1; x < first; x++)
                        accumulate(out[x], in[0], weight);
                    for (int x = first; x < last; x++)
                        accumulate(out[x], in[x + k], weight);
                    for (int x = last; x < x2; x++)
                        accumulate(out[x], in[from.width - 1], weight);
                } else {
                    const T* in = from.row(std::clamp(y + k, 0, from.height - 1));
                    for (int x = x1; x < x2; x++)
                        accumulate(out[x], in[x], weight);
                }
            }
        }
    });
}

template <typename T>
void wholeBlur(SImage<T>& sample, const SKernel& kernel, int iterations) {
    SImage<T>     temporary(sample.width, sample.height);
    const CRegion all(0, 0, sample.width, sample.height);
    for (int i = 0; i < iterations; i++) {
        pass(sample, temporary, true, kernel, all);
        pass(temporary, sample, false, kernel, all);
    }
}

// ── one partial refresh against a whole one ─────────────────────────────────

SReach reachOf(const SCase& c) {
    SReach reach;
    if (c.radius > 0.0f) {
        reach.passTexels = static_cast<int>(std::ceil(std::min(c.radius, 8.0f)));
        reach.iterations = c.iterations;
    }
    reach.lookPx = c.lookPx;
    return reach;
}

// How far outside `source` the blit reads for a texel of `input`, in pixels; 0 when it reads nothing outside.
int sourceShortBy(const SPlan& plan, const SBlit& axes, const SCase& c) {
    const SFlags source = flagsOf(plan.source, c.framebufferWidth, c.framebufferHeight);
    int          farthest = 0;
    forEachIn(plan.input, static_cast<int>(axes.x.size()), static_cast<int>(axes.y.size()), [&](int x, int y) {
        const STexel &tx = axes.x[x], &ty = axes.y[y];
        if (tx.cleared() || ty.cleared())
            return;
        for (int j = 0; j < ty.taps; j++) {
            for (int i = 0; i < tx.taps; i++) {
                const int px = tx.pixel[i], py = ty.pixel[j];
                if (source.row(py)[px])
                    continue;
                int nearest = c.framebufferWidth + c.framebufferHeight;
                plan.source.forEachRect([&](const auto& rect) {
                    nearest = std::min(nearest, std::max({rect.x1 - px, px - rect.x2 + 1, rect.y1 - py, py - rect.y2 + 1}));
                });
                farthest = std::max(farthest, nearest);
            }
        }
    });
    return farthest;
}

// The texels a whole blur changes, followed tap by tap from the changed pixels.
SFlags touchedBy(const SCase& c, const SBlit& axes, const SKernel& kernel, int iterations) {
    const SFlags changed = flagsOf(c.changed, c.framebufferWidth, c.framebufferHeight);
    SFlags       touched(static_cast<int>(axes.x.size()), static_cast<int>(axes.y.size()), 0);
    forEachIn(CRegion(0, 0, touched.width, touched.height), touched.width, touched.height, [&](int x, int y) {
        const STexel &tx = axes.x[x], &ty = axes.y[y];
        for (int j = 0; j < ty.taps; j++) {
            for (int i = 0; i < tx.taps; i++)
                touched.row(y)[x] |= changed.row(ty.pixel[j])[tx.pixel[i]];
        }
    });
    wholeBlur(touched, kernel, iterations);
    return touched;
}

bool allIn(const SFlags& texels, const CRegion& region) {
    const SFlags in = flagsOf(region, texels.width, texels.height);
    for (size_t i = 0; i < texels.values.size(); i++) {
        if (texels.values[i] && !in.values[i])
            return false;
    }
    return true;
}

struct SOutcome {
    bool   contained = true, sourceCovers = true, outputCovers = true, passesClean = true, shownCovers = true;
    bool   twice     = false; // truncatedTwice()
    double difference = 0.0;
    bool   empty = false, worth = false;
};

SOutcome replay(const SCase& c, std::mt19937& rng) {
    const SSampleMap map    = sampleMapFor(c);
    const SGrid      grid   = gridOf(map, c);
    const SReach     reach  = reachOf(c);
    const SPlan      plan   = planFor(c.told, grid, reach);
    const SBlit      axes   = blitOf(map, c);
    const SKernel    kernel = kernelFor(c.radius);
    const int        w = map.width, h = map.height, fbw = c.framebufferWidth, fbh = c.framebufferHeight;
    const CRegion    texels(grid.texels()), read(grid.read), all(0, 0, w, h);

    SOutcome outcome;
    outcome.empty = plan.output.empty();
    outcome.worth = worthIt(plan, grid);

    outcome.contained = contains(texels, plan.output) && contains(texels, plan.input) && contains(plan.input, plan.output) && contains(read, plan.source) &&
        contains(read, plan.shown) && contains(read, plan.screen) && same(plan.screen, plan.source.copy().add(plan.shown));

    outcome.twice        = truncatedTwice(map, c);
    outcome.sourceCovers = sourceShortBy(plan, axes, c) == 0;
    const SFlags touched = touchedBy(c, axes, kernel, reach.iterations);
    outcome.outputCovers = allIn(touched, plan.output);

    // the passes: with everything outside `input` garbage, the sample takes nothing from it
    if (reach.blurTexels() > 0 && !outcome.empty) {
        SFlags input(w, h, 1), temporary(w, h, 1), sample(w, h, 0);
        forEachIn(plan.input, w, h, [&](int x, int y) { input.row(y)[x] = 0; });
        for (int i = 0; i < reach.iterations; i++) {
            const bool    last = i + 1 == reach.iterations;
            const CRegion down = verticalTarget(plan.output, reach, i, grid.texels());
            pass(input, temporary, true, kernel, horizontalTarget(plan.output, reach, i, grid.texels()));
            pass(temporary, last ? sample : input, false, kernel, down);
            if (last && !same(down, plan.output))
                outcome.passesClean = false;
        }
        forEachIn(all, w, h, [&](int x, int y) {
            if (sample.row(y)[x])
                outcome.passesClean = false;
        });
    }

    // shown: every glass pixel that can read a changed texel, its filtered read and the shader's offset counted
    const SFlags     shown = flagsOf(plan.shown, fbw, fbh);
    std::vector<int> sum(static_cast<size_t>(fbw + 1) * (fbh + 1), 0); // shown pixels above and left of each
    for (int y = 0; y < fbh; y++) {
        for (int x = 0; x < fbw; x++)
            sum[(y + 1) * (fbw + 1) + x + 1] =
                shown.row(y)[x] + sum[y * (fbw + 1) + x + 1] + sum[(y + 1) * (fbw + 1) + x] - sum[y * (fbw + 1) + x];
    }
    const int look = c.lookPx - 2 * c.downscale; // the rest of lookPx is the filtering this replays
    const int rx1 = grid.read.x, ry1 = grid.read.y, rx2 = grid.read.x + grid.read.w, ry2 = grid.read.y + grid.read.h;
    forEachIn(all, w, h, [&](int x, int y) {
        if (!touched.row(y)[x])
            return;
        // pixel centres strictly inside the texel's footprint, widened by the offset
        const int px1 = std::max(rx1, static_cast<int>(std::floor(grid.originX + (x - 0.5) / grid.scaleX - look - 0.5)) + 1);
        const int py1 = std::max(ry1, static_cast<int>(std::floor(grid.originY + (y - 0.5) / grid.scaleY - look - 0.5)) + 1);
        const int px2 = std::min(rx2, static_cast<int>(std::ceil(grid.originX + (x + 1.5) / grid.scaleX + look - 0.5)));
        const int py2 = std::min(ry2, static_cast<int>(std::ceil(grid.originY + (y + 1.5) / grid.scaleY + look - 0.5)));
        if (px2 <= px1 || py2 <= py1)
            return;
        const int covered = sum[py2 * (fbw + 1) + px2] - sum[py1 * (fbw + 1) + px2] - sum[py2 * (fbw + 1) + px1] + sum[py1 * (fbw + 1) + px1];
        if (covered != (px2 - px1) * (py2 - py1))
            outcome.shownCovers = false;
    });

    // values: noise, the changed pixels flipped to an extreme, garbage wherever the plan asks for nothing
    const auto bit = [&rng] { return static_cast<float>(rng() & 1u); };
    SPixels    old(fbw, fbh);
    for (auto& value : old.values)
        value = static_cast<float>(rng() % 1024) / 1023.0f;
    SPixels now = old;
    forEachIn(c.changed, fbw, fbh, [&](int x, int y) { now.row(y)[x] = old.row(y)[x] < 0.5f ? 1.0f : 0.0f; });

    SPixels before(w, h), want(w, h);
    blit(old, before, axes, all);
    wholeBlur(before, kernel, reach.iterations);
    blit(now, want, axes, all);
    wholeBlur(want, kernel, reach.iterations);

    SPixels got = before;
    if (!outcome.empty) {
        SPixels framebuffer(fbw, fbh);
        for (auto& value : framebuffer.values)
            value = bit();
        forEachIn(plan.source, fbw, fbh, [&](int x, int y) { framebuffer.row(y)[x] = now.row(y)[x]; });
        if (reach.blurTexels() == 0)
            blit(framebuffer, got, axes, plan.output);
        else {
            SPixels input(w, h), temporary(w, h);
            for (auto& value : input.values)
                value = bit();
            for (auto& value : temporary.values)
                value = bit();
            blit(framebuffer, input, axes, plan.input);
            for (int i = 0; i < reach.iterations; i++) {
                pass(input, temporary, true, kernel, horizontalTarget(plan.output, reach, i, grid.texels()));
                pass(temporary, i + 1 == reach.iterations ? got : input, false, kernel, verticalTarget(plan.output, reach, i, grid.texels()));
            }
        }
    }
    for (size_t i = 0; i < got.values.size(); i++)
        outcome.difference = std::max(outcome.difference, static_cast<double>(std::fabs(got.values[i] - want.values[i])));
    return outcome;
}

std::string describe(const SCase& c) {
    const CBox changed = c.changed.copy().getExtents();
    char       text[256];
    std::snprintf(text, sizeof(text), "framebuffer %dx%d, window %d,%d %dx%d, downscale %d, radius %.2f x%d, look %d, changed %g,%g %gx%g in %d rects",
                  c.framebufferWidth, c.framebufferHeight, c.x, c.y, c.width, c.height, c.downscale, c.radius, c.iterations, c.lookPx, changed.x, changed.y,
                  changed.w, changed.h, rectCount(c.changed));
    return text;
}

// ── cases ───────────────────────────────────────────────────────────────────

// One pixel, at a place of the sample's read area that cycles with `which`
CRegion onePixel(const SGrid& grid, int which) {
    const double x1 = grid.read.x, y1 = grid.read.y, x2 = grid.read.x + grid.read.w - 1, y2 = grid.read.y + grid.read.h - 1;
    const double cx = std::floor((x1 + x2) / 2), cy = std::floor((y1 + y2) / 2);
    const std::array<std::array<double, 2>, 9> places{
        {{x1, y1}, {x2, y2}, {x1, cy}, {x2, cy}, {cx, y1}, {cx, y2}, {cx, cy}, {x2, y1}, {x1, y2}}};
    return CRegion(places[which % places.size()][0], places[which % places.size()][1], 1, 1);
}

// windows inside, odd and even, over each edge and corner of a 240x180 framebuffer, larger than it, barely on it
std::vector<SCase> edgeCases() {
    const std::array<std::array<int, 4>, 12> windows{{{60, 40, 100, 80},
                                                      {61, 41, 101, 81},
                                                      {-37, 40, 101, 80},
                                                      {60, -37, 100, 81},
                                                      {176, 40, 101, 80},
                                                      {60, 136, 100, 81},
                                                      {-37, -23, 101, 81},
                                                      {176, 136, 101, 81},
                                                      {-21, -21, 283, 223},
                                                      {-100, 40, 101, 80},
                                                      {239, 179, 101, 81},
                                                      {0, 0, 240, 180}}};
    const std::array<float, 5> radii{1.0f, 2.4f, 5.0f, 12.0f, 0.0f};

    std::vector<SCase> cases;
    int                which = 0;
    for (const auto& window : windows) {
        for (const int downscale : {1, 2, 4}) {
            for (int iterations = 1; iterations <= 5; iterations++, which++) {
                SCase c;
                c.framebufferWidth  = 240;
                c.framebufferHeight = 180;
                c.x                 = window[0];
                c.y                 = window[1];
                c.width             = window[2];
                c.height            = window[3];
                c.downscale         = downscale;
                c.radius            = radii[which % radii.size()];
                c.iterations        = iterations;
                c.lookPx            = 2 * downscale + which % 4 * 13;
                c.changed           = onePixel(gridOf(sampleMapFor(c), c), which / 2);
                c.told              = c.changed;
                cases.push_back(c);
            }
        }
    }
    return cases;
}

constexpr std::array<double, 7> SCALES{1.0, 1.25, 1.5, 2.0, 0.8, 0.75, 4.0 / 3.0};

SCase randomCase(std::mt19937& rng, int round, int& scaleUsed) {
    const auto between = [&rng](int low, int high) { return std::uniform_int_distribution<int>(low, high)(rng); };

    SCase c;
    c.framebufferWidth  = between(90, 360);
    c.framebufferHeight = between(70, 270);
    c.width             = between(4, c.framebufferWidth + 60);
    c.height            = between(4, c.framebufferHeight + 60);
    c.x                 = between(1 - c.width, c.framebufferWidth - 1);
    c.y                 = between(1 - c.height, c.framebufferHeight - 1);
    c.downscale         = 1 << round % 3;
    c.iterations        = 1 + round / 3 % 5;
    // as blurFor() gives them: a quarter for a wide blur, half resolution from strength 0.35 on (radius 2.1 up), full below
    if (c.downscale == 4)
        c.radius = std::uniform_real_distribution<float>(3.0f, 10.0f)(rng);
    else if (c.downscale == 2)
        c.radius = std::uniform_real_distribution<float>(2.1f, round % 5 ? 9.0f : 30.0f)(rng);
    else
        c.radius = round % 9 == 0 ? 0.0f : std::uniform_real_distribution<float>(0.2f, 8.0f)(rng);
    c.lookPx = 2 * c.downscale + between(0, 60);

    const SGrid grid = gridOf(sampleMapFor(c), c);
    const int   rx = grid.read.x, ry = grid.read.y, rw = grid.read.w, rh = grid.read.h;
    const auto  somewhere = [&](int size) {
        const int x = between(rx - 10, rx + rw + 5), y = between(ry - 10, ry + rh + 5);
        return CRegion(x, y, between(1, size), between(1, size));
    };
    scaleUsed = -1;
    switch (round % 4) {
        case 0: // one pixel
            c.told = onePixel(grid, between(0, 8));
            break;
        case 1: // a few rectangles
            for (int i = between(1, 6); i > 0; i--)
                c.told.add(somewhere(24));
            break;
        case 2: // many, past the cap
            for (int i = between(9, 60); i > 0; i--)
                c.told.add(somewhere(4));
            break;
        default: { // logical rectangles through toPixels(), a monitor at a negative position
            scaleUsed          = between(0, SCALES.size() - 1);
            const double scale = SCALES[scaleUsed];
            const Vector2D position{static_cast<double>(between(-3000, 500)), static_cast<double>(between(-2000, 300))};
            CRegion        layout;
            for (int i = between(1, 5); i > 0; i--) {
                const int x = std::floor(position.x + between(rx - 10, rx + rw) / scale);
                const int y = std::floor(position.y + between(ry - 10, ry + rh) / scale);
                const int lw = between(1, 20), lh = between(1, 20);
                layout.add(x, y, lw, lh);
                // every pixel the rectangle covers any part of, worked out here and not by the maths under test
                const double x1 = std::floor((x - position.x) * scale + 1e-7), y1 = std::floor((y - position.y) * scale + 1e-7);
                const double x2 = std::ceil((x + lw - position.x) * scale - 1e-7), y2 = std::ceil((y + lh - position.y) * scale - 1e-7);
                c.changed.add(x1, y1, x2 - x1, y2 - y1);
            }
            c.told = toPixels(layout, position, scale);
            break;
        }
    }
    if (round % 23 == 0) { // far outside what the sample reads
        scaleUsed = -1;
        c.told    = CRegion(rx + rw + 40, ry, 10, 10);
    }
    if (scaleUsed < 0)
        c.changed = c.told;
    c.changed.intersect(0, 0, c.framebufferWidth, c.framebufferHeight);
    return c;
}

void replayPlans() {
    std::mt19937 rng(20261226);

    int         contained = 0, sourceCovers = 0, outputCovers = 0, passesClean = 0, shownCovers = 0, values = 0;
    std::string firstContained, firstSource, firstOutput, firstPasses, firstShown, firstValue;
    double      worst = 0.0, worstTwice = 0.0;
    int         cases = 0, partial = 0, whole = 0, empty = 0, offScreen = 0, noBlur = 0, twice = 0, halfOffScreen = 0, quarterOffScreen = 0;
    std::array<int, 3> downscales{};
    std::array<int, 5> iterations{};
    std::array<int, 7> scales{};

    const auto run = [&](const SCase& c) {
        const SOutcome o = replay(c, rng);
        const auto     note = [&](bool ok, int& count, std::string& first) {
            if (!ok && !count++)
                first = describe(c);
        };
        note(o.contained, contained, firstContained);
        note(o.passesClean, passesClean, firstPasses);
        note(o.shownCovers, shownCovers, firstShown);
        // where the blit truncates twice, screenEdgeChecks() holds source and output to account
        if (!o.twice) {
            note(o.sourceCovers, sourceCovers, firstSource);
            note(o.outputCovers, outputCovers, firstOutput);
            note(o.difference < 0.5 / 255.0, values, firstValue);
            worst = std::max(worst, o.difference);
        } else {
            twice++;
            worstTwice = std::max(worstTwice, o.difference);
        }

        cases++;
        if (o.empty)
            empty++;
        else
            o.worth ? partial++ : whole++;
        const bool off = c.x < 0 || c.y < 0 || c.x + c.width > c.framebufferWidth || c.y + c.height > c.framebufferHeight;
        offScreen += off;
        halfOffScreen += off && c.downscale == 2 && !o.twice;
        quarterOffScreen += off && c.downscale == 4;
        noBlur += c.radius <= 0.0f;
        downscales[c.downscale / 2]++;
        iterations[c.iterations - 1]++;
    };

    for (const auto& c : edgeCases())
        run(c);
    for (int round = 0; round < 720; round++) {
        int         scale = -1;
        const SCase c     = randomCase(rng, round, scale);
        if (scale >= 0)
            scales[scale]++;
        run(c);
    }

    std::printf("       replay: %d cases (%d partial, %d not worth it, %d nothing), %d off screen, %d without blur, worst difference %.4f/255\n", cases, partial,
                whole, empty, offScreen, noBlur, worst * 255.0);
    std::printf("       %d quarter and %d half resolution off screen, plus %d where the blit truncates twice (worst difference there %.4f/255)\n",
                quarterOffScreen, halfOffScreen, twice, worstTwice * 255.0);
    const auto report = [](int count, const std::string& first) {
        if (count)
            std::printf("       %d cases, first: %s\n", count, first.c_str());
    };

    check(partial > 100 && whole > 100 && empty > 10 && offScreen > 100 && noBlur > 20 && halfOffScreen > 100 && quarterOffScreen > 100 && twice < cases / 4,
          "the replay covers windows off screen, at half and quarter resolution too, and every kind of plan");
    check(std::ranges::all_of(downscales, [](int n) { return n > 200; }) && std::ranges::all_of(iterations, [](int n) { return n > 80; }) &&
              std::ranges::all_of(scales, [](int n) { return n > 5; }),
          "the replay covers every resolution, every iteration count and every monitor scale");
    report(contained, firstContained);
    check(contained == 0, "replay: screen is source and shown, and every area stays inside the sample and what it is read from");
    report(sourceCovers, firstSource);
    check(sourceCovers == 0, "replay: every pixel the blit reads for input is in source");
    report(outputCovers, firstOutput);
    check(outputCovers == 0, "replay: every texel the change reaches in a whole blur is in output");
    report(passesClean, firstPasses);
    check(passesClean == 0, "replay: nothing outside input gets into the sample, and the last pass writes output");
    report(shownCovers, firstShown);
    check(shownCovers == 0, "replay: every pixel the glass can read a changed texel from is in shown");
    report(values, firstValue);
    check(values == 0, "replay: with garbage in all the plan does not ask for, the sample is that of a whole blur, within half an 8-bit step");
}

// The quarter-resolution read, on a sample whose size is a multiple of four: its texels are the 4x4 blocks of the grid.
void quarterSampleChecks() {
    SCase c;
    c.framebufferWidth  = 400;
    c.framebufferHeight = 300;
    c.x                 = 101;
    c.y                 = 82;
    c.width             = 120;
    c.height            = 80;
    c.downscale         = 4;
    const SSampleMap map  = sampleMapFor(c);
    const SBlit      axes = blitOf(map, c);

    std::mt19937 rng(20261230);
    SPixels      framebuffer(c.framebufferWidth, c.framebufferHeight), sample(map.width, map.height);
    for (auto& value : framebuffer.values)
        value = static_cast<float>(rng() % 1024) / 1023.0f;
    blit(framebuffer, sample, axes, CRegion(0, 0, map.width, map.height));

    double worst = 0.0;
    for (int y = 0; y < map.height; y++) {
        for (int x = 0; x < map.width; x++) {
            double mean = 0.0;
            for (int pixel = 0; pixel < 16; pixel++)
                mean += framebuffer.row(map.srcY0 + 4 * y + pixel / 4)[map.srcX0 + 4 * x + pixel % 4] / 16.0;
            worst = std::max(worst, std::fabs(mean - sample.row(y)[x]));
        }
    }
    check(map.width == 60 && map.height == 50 && worst < 1e-5, "at a quarter each texel is the mean of the 4x4 pixels under it");
}

// A window nearly as large as the screen and a little off it (a full-height window dragged down), where the half
// resolution blit truncates twice. Weak blur: there a texel short weighs most.
void screenEdgeChecks() {
    struct SScreen {
        int         width, height;
        const char* source;
        const char* output;
    };
    const std::array<SScreen, 2> screens{{{320, 180, "even screen size, blit truncated twice: every pixel it reads for input is in source",
                                           "even screen size, blit truncated twice: every texel the change reaches is in output"},
                                          {319, 179, "odd screen size, blit truncated twice: every pixel it reads for input is in source",
                                           "odd screen size, blit truncated twice: every texel the change reaches is in output"}}};
    const SKernel kernel = kernelFor(3.0f);

    bool reached = true;
    for (const auto& screen : screens) {
        int         plans = 0, sourceShort = 0, sourcePx = 0, outputShort = 0;
        std::string firstSource, firstOutput;
        for (const int over : {1, 2, 3, 4, 7, 8, 11, 12, 15, 16, 19}) {
            for (const int spare : {40, 39}) { // the window is this much smaller than the screen
                for (int edge = 0; edge < 4; edge++) {
                    SCase c;
                    c.framebufferWidth  = screen.width;
                    c.framebufferHeight = screen.height;
                    c.width             = edge < 2 ? screen.width - spare : 20;
                    c.height            = edge < 2 ? 20 : screen.height - spare;
                    c.x                 = edge == 0 ? -over : edge == 1 ? spare + over : 100;
                    c.y                 = edge == 2 ? -over : edge == 3 ? spare + over : 40;
                    c.downscale         = 2;
                    c.radius            = 3.0f;
                    c.lookPx            = 4;
                    const SSampleMap map  = sampleMapFor(c);
                    const SGrid      grid = gridOf(map, c);
                    const SBlit      axes = blitOf(map, c);
                    reached &= truncatedTwice(map, c);
                    // one pixel at the corners and middles, then walking in from both ends of the axis the window crosses
                    for (int place = 0; place < 9 + 2 * 24; place++) {
                        const bool wide    = edge < 2; // the window crosses a side edge, else the top or the bottom
                        const int  step    = (place - 9) / 2;
                        const bool fromEnd = (place - 9) % 2;
                        const int  first   = wide ? grid.read.x : grid.read.y;
                        const int  last    = first + static_cast<int>(wide ? grid.read.w : grid.read.h) - 1;
                        const int  along   = fromEnd ? last - step : first + step;
                        const int  across  = static_cast<int>(wide ? grid.read.y + grid.read.h / 2 : grid.read.x + grid.read.w / 2);
                        c.changed          = place < 9 ? onePixel(grid, place) : CRegion(wide ? along : across, wide ? across : along, 1, 1);
                        const SPlan plan   = planFor(c.changed, grid, reachOf(c));
                        const int   px     = sourceShortBy(plan, axes, c);
                        plans++;
                        sourcePx = std::max(sourcePx, px);
                        if (px && !sourceShort++)
                            firstSource = describe(c);
                        if (!allIn(touchedBy(c, axes, kernel, c.iterations), plan.output) && !outputShort++)
                            firstOutput = describe(c);
                    }
                }
            }
        }
        if (sourceShort)
            std::printf("       %d of %d plans, up to %d px outside; first: %s\n", sourceShort, plans, sourcePx, firstSource.c_str());
        check(sourceShort == 0, screen.source);
        if (outputShort)
            std::printf("       %d of %d plans; first: %s\n", outputShort, plans, firstOutput.c_str());
        check(outputShort == 0, screen.output);
    }
    check(reached, "every window of those truncates twice");
}

// ── rounding, layout and pixels ─────────────────────────────────────────────

void roundingChecks() {
    check(isBox(toPixels(CRegion(1, 1, 1, 1), {0, 0}, 1.5), 1, 1, 2, 2), "toPixels rounds a fractional edge outward, not to the nearest pixel");
    check(isBox(toPixels(CRegion(-1919, 3, 1, 1), {-1920, 0}, 1.25), 1, 3, 2, 2), "toPixels on a monitor at a negative position");
    check(isBox(toPixels(CRegion(-2000, -900, 10, 10), {-1920, -1080}, 1.0), -80, 180, 10, 10), "toPixels left of its monitor keeps the sign");
    check(isBox(toLayout(CRegion(1, 1, 1, 1), {-1920, -1080}, 1.5), -1920, -1080, 2, 2), "toLayout rounds outward on a monitor at a negative position");
    check(isBox(toLayout(CRegion(3, 5, 4, 4), {100, -200}, 0.75), 104, -194, 6, 6), "toLayout at a scale below 1");
    check(isBox(mapped(CRegion(3, 3, 3, 3), {0.5, 0.5}, {0, 0}, 1.0), 0, 0, 4, 4), "mapped rounds outward, then adds its margin");
    check(isBox(grown(CRegion(2, 3, 4, 5), 3, CBox{0, 0, 100, 10}), 0, 0, 9, 10), "grown is cut at its bounds");
    check(toPixels(CRegion{}, {-1920, 0}, 1.25).empty() && toLayout(CRegion{}, {0, 0}, 1.5).empty() && mapped(CRegion{}, {2, 2}, {1, 1}, 4).empty(),
          "an empty area stays empty, whatever the margin");

    std::mt19937 rng(20261226);
    const auto   between = [&rng](int low, int high) { return std::uniform_int_distribution<int>(low, high)(rng); };
    bool         covers = true, tight = true, back = true;
    for (int round = 0; round < 20000; round++) {
        const double   scale = SCALES[round % SCALES.size()];
        const Vector2D position{static_cast<double>(between(-4000, 4000)), static_cast<double>(between(-3000, 3000))};
        const int      x = between(-5000, 5000), y = between(-4000, 4000), w = between(1, 300), h = between(1, 300);
        const bool     toFramebuffer = round % 2;
        const CRegion  in(x, y, w, h);
        const CBox     out = (toFramebuffer ? toPixels(in, position, scale) : toLayout(in, position, scale)).getExtents();

        // where the corners land, exactly
        const double x1 = toFramebuffer ? (x - position.x) * scale : x / scale + position.x;
        const double y1 = toFramebuffer ? (y - position.y) * scale : y / scale + position.y;
        const double x2 = toFramebuffer ? (x + w - position.x) * scale : (x + w) / scale + position.x;
        const double y2 = toFramebuffer ? (y + h - position.y) * scale : (y + h) / scale + position.y;
        covers &= out.x <= x1 + 1e-6 && out.y <= y1 + 1e-6 && out.x + out.w >= x2 - 1e-6 && out.y + out.h >= y2 - 1e-6;
        tight &= out.x > x1 - 1 - 1e-6 && out.y > y1 - 1 - 1e-6 && out.x + out.w < x2 + 1 + 1e-6 && out.y + out.h < y2 + 1 + 1e-6;

        const CRegion there   = toFramebuffer ? toPixels(in, position, scale) : toLayout(in, position, scale);
        const CRegion andBack = toFramebuffer ? toLayout(there, position, scale) : toPixels(there, position, scale);
        back &= contains(andBack, in);
    }
    check(covers, "toPixels and toLayout cover where the area lands, at every scale and position");
    check(tight, "and take less than one pixel more on each side");
    check(back, "there and back never loses a pixel");
}

// ── many rectangles ─────────────────────────────────────────────────────────

void rectangleChecks() {
    std::mt19937 rng(20261227);
    const auto   between = [&rng](int low, int high) { return std::uniform_int_distribution<int>(low, high)(rng); };
    bool         covers = true, kept = true, boxed = true;
    for (int round = 0; round < 500; round++) {
        CRegion region;
        for (int i = between(0, 40); i > 0; i--)
            region.add(between(-200, 200), between(-200, 200), between(1, 30), between(1, 30));
        for (const size_t rects : {size_t{1}, MAX_RECTS, MAX_MAPPED_RECTS}) {
            const CRegion result = capped(region, rects);
            covers &= contains(result, region);
            if (rectCount(region) <= static_cast<int>(rects))
                kept &= same(result, region);
            else {
                const CBox extents = region.copy().getExtents();
                boxed &= rectCount(result) == 1 && same(result, CRegion(extents));
            }
        }
    }
    check(covers, "capped always covers what it was given");
    check(kept, "capped keeps a region of few enough rectangles as it is");
    check(boxed, "and takes a region of more as its bounding box");

    const CRegion many = scattered(1024, 32, 10);
    check(rectCount(many) == 1024, "1024 scattered rectangles to start from");
    check(rectCount(capped(many, MAX_RECTS)) == 1 && contains(capped(many, MAX_RECTS), many), "capped: one rectangle covering all 1024");
    const CRegion pixels = toPixels(many, {-1000, -500}, 1.25);
    check(rectCount(pixels) == 1 && contains(pixels, CRegion(1250, 625, 1, 1)) && contains(pixels, CRegion(1637, 1012, 1, 1)),
          "mapping 1024 rectangles gives one, over the first and the last of them");

    SGrid grid;
    grid.width = 400;
    grid.height = 400;
    grid.read = CBox{0, 0, 800, 800};
    grid.scaleX = grid.scaleY = 0.5;
    const SReach reach{.passTexels = 8, .iterations = 3, .lookPx = 20};
    const SPlan  plan = planFor(many, grid, reach);
    check(rectCount(plan.output) == 1 && rectCount(plan.input) == 1 && rectCount(plan.source) == 1 && rectCount(plan.shown) == 1 && rectCount(plan.screen) == 1,
          "a plan for 1024 scattered changes is one rectangle each");

    const SReach near{.passTexels = 1, .iterations = 1, .lookPx = 2};
    const SPlan  few = planFor(scattered(static_cast<int>(MAX_RECTS), 4, 100), grid, near);
    check(rectCount(few.output) == static_cast<int>(MAX_RECTS), "as many changes as the cap, far apart, stay apart");
    const SPlan over = planFor(scattered(static_cast<int>(MAX_RECTS) + 1, 3, 100), grid, near);
    check(rectCount(over.output) == 1, "one more is taken as its bounding box");
}

// ── the edges of a plan ─────────────────────────────────────────────────────

void planChecks() {
    // a 200x100 window at 300,200, sample at half resolution
    SCase c;
    c.framebufferWidth = 800;
    c.framebufferHeight = 600;
    c.x = 300;
    c.y = 200;
    c.width = 200;
    c.height = 100;
    c.downscale = 2;
    const SGrid  grid = gridOf(sampleMapFor(c), c); // reads 240,140 320x220
    const SReach reach{.passTexels = 4, .iterations = 2, .lookPx = 30};

    // at least the margin of one texel a scaled blit needs, and no more than one over that
    const auto between = [](const CRegion& area, const CRegion& least, const CRegion& most) { return contains(area, least) && contains(most, area); };
    const auto nothing = [&](const CRegion& changed) {
        const SPlan plan = planFor(changed, grid, reach);
        return plan.output.empty() && plan.input.empty() && plan.source.empty() && plan.shown.empty() && plan.screen.empty() && worthIt(plan, grid);
    };
    check(nothing(CRegion{}), "no change, an empty plan");
    check(nothing(CRegion(230, 200, 10, 10)) && nothing(CRegion(560, 200, 10, 10)) && nothing(CRegion(300, 130, 10, 10)) && nothing(CRegion(300, 360, 10, 10)),
          "a change up to each edge of what the sample reads, from outside, gives an empty plan");
    check(nothing(CRegion(0, 0, 100, 100)) && nothing(CRegion(-500, -500, 10, 10)), "a change far off, or off the framebuffer, too");
    check(!planFor(CRegion(230, 200, 11, 1), grid, reach).output.empty() && !planFor(CRegion(559, 200, 10, 1), grid, reach).output.empty() &&
              !planFor(CRegion(300, 130, 1, 11), grid, reach).output.empty() && !planFor(CRegion(300, 359, 1, 10), grid, reach).output.empty(),
          "one pixel inside is enough for a plan");

    const SReach none{.passTexels = 0, .iterations = 0, .lookPx = 30};
    const SPlan  unblurred = planFor(CRegion(340, 240, 10, 10), grid, none);
    check(same(unblurred.input, unblurred.output), "no blur: the input is the output");
    check(between(unblurred.output, CRegion(49, 49, 7, 7), CRegion(48, 48, 9, 9)), "no blur: the changed texels and the margin a scaled blit reads");

    const SPlan small = planFor(CRegion(340, 240, 10, 10), grid, reach);
    check(between(small.output, CRegion(41, 41, 23, 23), CRegion(40, 40, 25, 25)) && between(small.input, CRegion(33, 33, 39, 39), CRegion(32, 32, 41, 41)),
          "output is the change grown by the reach, input by twice that");
    check(same(horizontalTarget(small.output, reach, 0, grid.texels()), small.input), "the first pass writes as far as the input goes");
    check(same(verticalTarget(small.output, reach, reach.iterations - 1, grid.texels()), small.output), "the last pass writes the output alone");
    check(worthIt(small, grid), "a small change in a large sample is worth it");
    check(!worthIt(planFor(CRegion(240, 140, 320, 220), grid, reach), grid), "a change of all the sample reads is not");

    SGrid square;
    square.read = CBox{10, 20, 100, 100};
    SPlan at;
    at.screen = CRegion(10, 20, 75, 100);
    check(MAX_SHARE == 0.75 && worthIt(at, square), "three quarters of the sample to redraw is still worth it");
    at.screen.add(85, 20, 1, 1);
    check(!worthIt(at, square), "one pixel more is not");
    at.screen = CRegion(10, 20, 40, 100);
    at.screen.add(60, 20, 40, 100);
    check(!worthIt(at, square), "the share is of the rectangles' area, added up");
    at.screen = CRegion(10, 20, 10, 10);
    at.screen.add(100, 110, 10, 10);
    check(worthIt(at, square), "two small corners of the sample are not the box around them");
}

// ── CStale ──────────────────────────────────────────────────────────────────

void staleChecks() {
    const CRegion here(10, 10, 20, 20), inside(12, 12, 4, 4), there(100, 100, 5, 5), across(25, 25, 10, 10);

    CStale stale;
    check(!stale.any() && !stale.whole() && !stale.covers(here) && !stale.covers(std::nullopt) && !stale.covers(CRegion{}), "new: nothing changed, nothing covered");

    stale.add(here);
    check(stale.any() && !stale.whole() && stale.change() && same(*stale.change(), here), "an area is kept as it is");
    check(stale.covers(here) && stale.covers(inside) && !stale.covers(there) && !stale.covers(across) && !stale.covers(std::nullopt),
          "it covers what lies inside it and no more, never everything");

    stale.add(there);
    check(stale.change() && same(*stale.change(), here.copy().add(there)) && stale.covers(inside) && stale.covers(there), "two areas add up");

    stale.add(std::nullopt);
    check(stale.any() && stale.whole() && !stale.change() && stale.covers(std::nullopt) && stale.covers(across), "everything covers any change");
    stale.add(here);
    check(stale.whole() && !stale.change() && stale.covers(std::nullopt), "an area added after everything does not narrow it");

    stale.clear();
    check(!stale.any() && !stale.whole() && !stale.covers(inside) && !stale.covers(std::nullopt), "cleared: nothing again");
    stale.add(there);
    check(stale.change() && same(*stale.change(), there), "nothing of the old areas comes back after clear");

    stale.add(here);
    stale.clear();
    stale.add(inside);
    check(stale.change() && same(*stale.change(), inside) && !stale.covers(there), "clear drops an area that never became everything, too");

    stale.clear();
    stale.add(std::nullopt);
    check(stale.any() && stale.whole() && !stale.change(), "everything as the first change");

    stale.clear();
    bool    bounded = true, kept = true;
    CRegion added;
    for (int i = 0; i < 1024; i++) {
        const CRegion one((i % 32) * 10, (i / 32) * 10, 1, 1);
        stale.add(one);
        added.add(one);
        bounded &= stale.change() && rectCount(*stale.change()) <= static_cast<int>(MAX_MAPPED_RECTS);
        kept &= stale.covers(one);
    }
    check(bounded, "1024 scattered adds stay within the rectangle cap after each one");
    check(kept && stale.covers(added) && !stale.whole(), "and keep covering all that was added, without becoming everything");

    stale.clear();
    stale.add(scattered(1024, 32, 10));
    check(stale.change() && rectCount(*stale.change()) == 1 && stale.covers(scattered(1024, 32, 10)), "1024 rectangles in one add, too");
}

} // namespace

int main() {
    replayPlans();
    quarterSampleChecks();
    screenEdgeChecks();
    roundingChecks();
    rectangleChecks();
    planChecks();
    staleChecks();

    if (s_failures)
        std::printf("%d check(s) failed\n", s_failures);
    else
        std::printf("all checks passed\n");
    return s_failures ? 1 : 0;
}
