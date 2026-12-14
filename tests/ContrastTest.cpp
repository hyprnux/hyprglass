// Plain checks of the gain maths (SurfaceContrast): no framework, no Hyprland, no GL.
// Runs every check and exits non-zero if any failed.
#include "SurfaceContrast.hpp"

#include <cmath>
#include <cstdio>

using namespace SurfaceContrast;

namespace {

int s_failures = 0;

void check(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "ok    " : "FAILED", what);
    if (!ok)
        s_failures++;
}

TCells uniformCells(float level) {
    TCells cells;
    for (auto& cell : cells)
        cell = {{level, level, level}, 1.0f};
    return cells;
}

// the dark theme's own defaults, no adaptive dim or boost, a near-black style tint, the theme's gain colour 0F0F17
SSettings darkSettings(float target, float styleAlpha) {
    SSettings settings;
    settings.tone       = {0.82f, 0.90f, 0.80f, 0.15f, 0.0f, 0.0f, 0.0f};
    settings.tint       = {0.05f, 0.05f, 0.07f};
    settings.gain       = {0.059f, 0.059f, 0.090f};
    settings.text       = {0.961f, 0.961f, 0.980f};
    settings.styleAlpha = styleAlpha;
    settings.target     = target;
    return settings;
}

} // namespace

int main() {
    // the contrast formula against known values
    check(std::fabs(contrastRatio({0, 0, 0}, {1, 1, 1}) - 21.0f) < 0.01f, "black on white is 21:1");
    check(std::fabs(contrastRatio({0.5f, 0.5f, 0.5f}, {0.5f, 0.5f, 0.5f}) - 1.0f) < 0.0001f, "a colour on itself is 1:1");

    const float style = 0.10f;

    // off: no gain, whatever lies behind
    {
        const auto white = uniformCells(1.0f);
        check(targetAlpha(white, darkSettings(0.0f, style)) == 0.0f, "target 0 returns no gain");
        check(targetAlpha(white, darkSettings(-3.0f, style)) == 0.0f, "a negative target returns no gain");
    }

    // a lighter backdrop needs a stronger tint
    {
        const auto  white  = uniformCells(1.0f);
        const auto  dark   = uniformCells(0.05f);
        const auto  settings = darkSettings(4.5f, style);
        const float onWhite  = targetAlpha(white, settings);
        const float onDark   = targetAlpha(dark, settings);
        check(onWhite > onDark, "white cells need a higher alpha than dark cells");
        check(onDark == 0.0f, "dark cells already read: no gain");
        check(onWhite > 0.0f, "white cells need a gain");
    }

    // bounds, over a sweep of backdrops and targets
    {
        bool inBounds  = true;
        bool reached   = true;
        int  needsGain = 0;
        for (float level = 0.0f; level <= 1.0f; level += 0.1f) {
            for (float target : {1.5f, 3.0f, 4.5f, 7.0f}) {
                const auto     cells    = uniformCells(level);
                const auto     settings = darkSettings(target, style);
                const float    alpha    = targetAlpha(cells, settings);
                inBounds = inBounds && alpha >= 0.0f && alpha <= ALPHA_CEILING;
                // a target this alpha could not reach is not asked of the check
                if (worstContrast(cells, settings, ALPHA_CEILING) >= target)
                    reached = reached && worstContrast(cells, settings, alpha) >= target;
                if (alpha > 0.0f)
                    needsGain++;
            }
        }
        check(inBounds, "the gain alpha is never below 0 nor above 0.9");
        check(reached, "every cell reaches the target when it is reachable");
        check(needsGain > 0, "the sweep includes backdrops that need a gain");
    }

    // the worst cell decides, not the average
    {
        auto cells = uniformCells(0.05f);
        cells[27]  = {{1.0f, 1.0f, 1.0f}, 1.0f};
        const auto settings = darkSettings(4.5f, style);
        const float alpha   = targetAlpha(cells, settings);
        check(alpha > 0.0f, "one bright cell calls for a gain over an otherwise dark backdrop");
        check(worstContrast(cells, settings, alpha) >= 4.5f, "that bright cell reaches the target");
    }

    // cells off the screen do not count
    {
        auto cells = uniformCells(0.05f);
        cells[0]   = {{1.0f, 1.0f, 1.0f}, 0.0f};
        check(targetAlpha(cells, darkSettings(4.5f, style)) == 0.0f, "a cell with no coverage is ignored");
    }

    // unreachable: the ceiling, unless it shows the worst cell no better
    {
        const auto cells = uniformCells(1.0f);
        check(targetAlpha(cells, darkSettings(21.0f, style)) == ALPHA_CEILING, "an unreachable target gives the ceiling");
        // a gain colour as light as the text only makes it worse: dropped
        auto same = darkSettings(4.5f, style);
        same.gain = same.text;
        check(targetAlpha(cells, same) == 0.0f, "a gain that shows the worst cell no better is dropped");
    }

    // a style whose tint is white at 0.05: the gain lays the theme colour over it and still reaches 4.5
    {
        const auto cells = uniformCells(1.0f);
        auto       white = darkSettings(4.5f, 0.05f);
        white.tint       = {1.0f, 1.0f, 1.0f};
        const float alpha = targetAlpha(cells, white);
        check(alpha > 0.3f && alpha <= ALPHA_CEILING && worstContrast(cells, white, alpha) >= 4.5f, "a white style tint over a white backdrop reaches 4.5 through the gain");
    }

    // the accent mix moves the colour toward the accent by the amount
    {
        const SRgb base{0.0f, 0.0f, 0.0f};
        const SRgb accent{1.0f, 0.5f, 0.0f};
        check(mixAccent(base, accent, 0.0f).r == 0.0f, "accent_mix 0 leaves the color as set");
        check(mixAccent(base, accent, 1.0f).g == 0.5f, "accent_mix 1 is the accent");
        check(std::fabs(mixAccent(base, accent, 0.5f).r - 0.5f) < 0.0001f, "accent_mix 0.5 is halfway");
        check(mixAccent(base, accent, 7.0f).r == 1.0f, "accent_mix past 1 is clamped to the accent");
        check(mixAccent(base, accent, -1.0f).r == 0.0f, "a negative accent_mix is clamped to the color as set");
    }

    // the ease: faster up than down, and it settles
    {
        const float up   = stepAlpha(0.1f, 0.5f, 0.05f) - 0.1f;
        const float down = 0.5f - stepAlpha(0.5f, 0.1f, 0.05f);
        check(up > down, "the alpha rises faster than it falls");

        CAlphaEase ease;
        check(!ease.step(0.1f, 0.0f) && ease.alpha() == 0.1f, "the first step snaps");
        bool  moving = ease.step(0.5f, 0.016f);
        int   frames = 0;
        while (moving && frames < 1000) {
            moving = ease.step(0.5f, 0.016f);
            frames++;
        }
        check(!moving && ease.alpha() == 0.5f, "the ease settles on its target");
        check(!ease.step(0.5f, 0.016f), "a settled ease asks for no more frames");

        moving = ease.step(0.1f, 0.016f);
        frames = 0;
        while (moving && frames < 2000) {
            moving = ease.step(0.1f, 0.016f);
            frames++;
        }
        check(!moving && ease.alpha() == 0.1f, "the ease settles going down too");
    }

    // local map: a bright patch in a dark backdrop, on a 6 x 4 grid of 100 px cells
    {
        const SGrid grid{6, 4};
        TLocalCells cells{};
        for (int i = 0; i < grid.nx * grid.ny; i++)
            cells[i] = {{0.05f, 0.05f, 0.05f}, 1.0f};
        cells[1 * grid.nx + 4] = {{1.0f, 1.0f, 1.0f}, 1.0f};

        auto settings     = darkSettings(4.5f, style);
        settings.spreadPx = 200.0f;
        SLocalTargets map;
        localTargets(cells, grid, 600.0, 400.0, settings, map);

        // each cell has at least what its own colour needs (no dim or boost here, so the tone does not depend on the neighbours)
        bool enough = true;
        for (int i = 0; i < grid.nx * grid.ny; i++) {
            TCells own = uniformCells(cells[i].color.r);
            enough     = enough && map.alpha[i] + 0.0001f >= targetAlpha(own, settings);
        }
        check(enough, "the local alpha reaches what each cell needs");

        // the fade is no steeper than 1 / spread per pixel
        bool smooth = true;
        const float limit = 100.0f / settings.spreadPx + 0.0001f;
        for (int y = 0; y < grid.ny; y++) {
            for (int x = 0; x + 1 < grid.nx; x++)
                smooth = smooth && std::fabs(map.alpha[y * grid.nx + x] - map.alpha[y * grid.nx + x + 1]) <= limit;
        }
        for (int y = 0; y + 1 < grid.ny; y++) {
            for (int x = 0; x < grid.nx; x++)
                smooth = smooth && std::fabs(map.alpha[y * grid.nx + x] - map.alpha[(y + 1) * grid.nx + x]) <= limit;
        }
        check(smooth, "neighbouring cells differ by no more than cell size over spread");

        bool peak = map.alpha[1 * grid.nx + 4] > 0.0f;
        for (int i = 0; i < grid.nx * grid.ny; i++)
            peak = peak && map.alpha[i] <= map.alpha[1 * grid.nx + 4] + 0.0001f;
        check(peak, "the gain is strongest at the bright cell");

        TLocalCells flat{};
        for (int i = 0; i < grid.nx * grid.ny; i++)
            flat[i] = {{0.6f, 0.6f, 0.6f}, 1.0f};
        SLocalTargets even;
        localTargets(flat, grid, 600.0, 400.0, settings, even);
        bool same = true;
        for (int i = 1; i < grid.nx * grid.ny; i++)
            same = same && std::fabs(even.alpha[i] - even.alpha[0]) < 0.0001f && std::fabs(even.lum[i] - even.lum[0]) < 0.0001f;
        check(same, "a uniform backdrop gives a flat map");
    }

    // floor and ceiling: never under the floor, never over the ceiling when the target is out of reach
    {
        bool aboveFloor = true;
        for (float level = 0.0f; level <= 1.0f; level += 0.1f) {
            auto settings    = darkSettings(4.5f, style);
            settings.gainFloor = 0.2f;
            aboveFloor = aboveFloor && targetAlpha(uniformCells(level), settings) >= 0.2f;
            settings.target = 0.0f;
            aboveFloor = aboveFloor && targetAlpha(uniformCells(level), settings) == 0.2f;
        }
        check(aboveFloor, "the gain alpha is never under adaptive_floor");

        auto settings        = darkSettings(21.0f, style);
        settings.gainCeiling = 0.5f;
        check(targetAlpha(uniformCells(1.0f), settings) == 0.5f, "an unreachable target stops at adaptive_ceiling");
    }

    // the local grid: at least one cell, at most the map's size, whatever the box
    {
        const SGrid none = gridFor(0.0, 0.0);
        const SGrid huge = gridFor(1.0e6, 1.0e6);
        check(none.nx == 1 && none.ny == 1, "an empty box gets a 1 x 1 grid");
        check(huge.nx <= MAP_MAX_AXIS && huge.ny <= MAP_MAX_AXIS && huge.nx * huge.ny <= MAP_MAX_CELLS, "a huge box stays within the map");
        const SGrid expected{6, 4};
        check(gridFor(600.0, 400.0) == expected, "a 600 x 400 box gets 100 px cells");
    }

    std::printf(s_failures == 0 ? "all checks passed\n" : "%d check(s) failed\n", s_failures);
    return s_failures == 0 ? 0 : 1;
}
