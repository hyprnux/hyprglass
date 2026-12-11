#pragma once

#include <array>
#include <cstdint>

// The gain: a layer of adaptive_color over the glass, whose alpha is raised until the worst
// area behind it reaches a contrast target against the text colour. Pure maths on mean
// colours of the backdrop, with no Hyprland or GL include so it builds and tests alone.
namespace SurfaceContrast {

// Uniform mode: the backdrop is reduced to GRID x GRID cells, each its mean colour.
inline constexpr int GRID       = 8;
inline constexpr int CELL_COUNT = GRID * GRID;

// WCAG contrast ratios run from 1 to 21.
inline constexpr float TARGET_MAX = 21.0f;

// The default for the strongest gain alpha (adaptive_ceiling): past it the glass is a flat pane.
inline constexpr float ALPHA_CEILING = 0.9f;

// Time constants of the gain alpha, which rises faster than it falls: text must never wait
// for its contrast, a glass that lightens again can take its time.
inline constexpr float RISE_SECONDS = 0.12f;
inline constexpr float FALL_SECONDS = 0.6f;

// Within this of its target the alpha snaps there, so the ease ends and frames stop.
inline constexpr float SETTLE_EPSILON = 0.002f;

// adaptive_mode = "local": a soft low-resolution map of the backdrop, about MAP_CELL_PX logical px per cell.
inline constexpr int    MAP_MAX_AXIS      = 32;
inline constexpr int    MAP_MAX_CELLS     = 256;
inline constexpr double MAP_CELL_PX       = 100.0;
inline constexpr float  SPREAD_DEFAULT_PX = 200.0f; // adaptive_spread's default

// A cell the backdrop covers less than this is off the screen and does not count.
inline constexpr float MIN_COVERAGE = 0.05f;

struct SRgb {
    float r = 0.0f, g = 0.0f, b = 0.0f;
};

// One cell: its mean colour (sRGB-encoded, 0..1) and the share of it on the screen.
struct SCell {
    SRgb  color;
    float coverage = 0.0f;
};

using TCells = std::array<SCell, CELL_COUNT>;
using TLocalCells = std::array<SCell, MAP_MAX_CELLS>;

// The scalar settings the glass shader applies to the backdrop before the tint.
struct STone {
    float brightness       = 1.0f;
    float contrast         = 1.0f;
    float saturation       = 1.0f;
    float vibrancy         = 0.0f;
    float vibrancyDarkness = 0.0f;
    float adaptiveDim      = 0.0f;
    float adaptiveBoost    = 0.0f;
};

struct SSettings {
    STone tone;
    SRgb  tint;       // the style's own tint colour, as set
    SRgb  gain;       // the colour the gain lays over the glass: adaptive_color mixed toward accent_color
    SRgb  text;
    float styleAlpha = 0.0f; // the style's own tint alpha: a fixed input, the gain comes on top
    float target     = 0.0f; // adaptive_contrast; 0 or less = no automatic gain
    float spreadPx = SPREAD_DEFAULT_PX; // adaptive_spread, local mode
    float gainFloor   = 0.0f;           // adaptive_floor: the gain alpha is never under it
    float gainCeiling = ALPHA_CEILING;  // adaptive_ceiling: nor over it (a ceiling under the floor counts as the floor)
};

[[nodiscard]] float srgbToLinear(float encoded) noexcept;
[[nodiscard]] float relativeLuminance(const SRgb& color) noexcept;
// WCAG: (L1 + 0.05) / (L2 + 0.05), lighter over darker.
[[nodiscard]] float contrastRatio(const SRgb& a, const SRgb& b) noexcept;

// What liquidglass.frag does to a backdrop colour before the tint (saturation,
// brightness with adaptive dim and boost, contrast, vibrancy), not clamped like there.
[[nodiscard]] SRgb toneMap(const SRgb& color, const STone& tone) noexcept;

// The colour shown over a backdrop colour: the toned backdrop under the style's tint, then the gain colour at `alpha`, clamped to 0..1.
[[nodiscard]] SRgb shownColor(const SRgb& backdrop, const SSettings& settings, float alpha) noexcept;

// The lowest contrast against the text over the cells that are on the screen, at gain
// alpha `alpha`. 21 when no cell is.
[[nodiscard]] float worstContrast(const TCells& cells, const SSettings& settings, float alpha) noexcept;

// smoothstep(0.25, 0.55, lum): the curve adaptive_dim and adaptive_boost follow.
[[nodiscard]] float lumCurve(float lum) noexcept;

// toneMap with the dim/boost curve given instead of derived from the colour itself.
[[nodiscard]] SRgb toneMapWith(const SRgb& color, const STone& tone, float curve) noexcept;

// mix(base, accent, amount), amount clamped to 0..1.
[[nodiscard]] SRgb mixAccent(const SRgb& base, const SRgb& accent, float amount) noexcept;

// The smallest gain alpha in [gainFloor, gainCeiling] at which every cell reaches the
// target; the floor when the target is off or already met, the ceiling when it
// cannot be met, unless the ceiling shows the worst cell no better than the floor does.
[[nodiscard]] float targetAlpha(const TCells& cells, const SSettings& settings) noexcept;

// The settings' floor and ceiling as used: both in 0..1, the ceiling never under the floor.
[[nodiscard]] float gainFloorOf(const SSettings& settings) noexcept;
[[nodiscard]] float gainCeilingOf(const SSettings& settings) noexcept;

// The grid of a local map for a box of this size in logical px: about MAP_CELL_PX per cell, at most MAP_MAX_AXIS
// per axis and MAP_MAX_CELLS in all.
struct SGrid {
    int nx = 1;
    int ny = 1;
    bool operator==(const SGrid&) const = default;
};
[[nodiscard]] SGrid gridFor(double widthPx, double heightPx) noexcept;

// What a local map shows, per cell (index y * nx + x): the smoothed luminance dim and boost read, and the gain alpha.
struct SLocalTargets {
    std::array<float, MAP_MAX_CELLS> lum{};
    std::array<float, MAP_MAX_CELLS> alpha{};
};

// lum: the cell luminance blurred by a gaussian of sigma spread/2. alpha: per cell the smallest gain alpha at which it reaches
// settings.target with the tone that smoothed luminance gives it (0 when the target is off), then the upper
// envelope of (need - distance / spread): neighbours of a demanding cell are raised, no cell is ever lowered.
void localTargets(const TLocalCells& cells, SGrid grid, double widthPx, double heightPx, const SSettings& settings, SLocalTargets& out) noexcept;

// The local map over time, each cell eased like CAlphaEase (rise fast, fall slowly). The first step snaps.
class CLocalEase {
  public:
    // True while any cell is still moving.
    [[nodiscard]] bool step(const SLocalTargets& targets, SGrid grid, float seconds) noexcept;
    [[nodiscard]] const SLocalTargets& values() const noexcept { return m_values; }
    [[nodiscard]] bool seen() const noexcept { return m_seen; }
    void reset() noexcept { m_seen = false; m_moving = false; }

  private:
    SLocalTargets m_values{};
    SGrid         m_grid{};
    bool          m_seen   = false;
    bool          m_moving = false;
};

// One step of the ease from `current` to `target` over `seconds`. Rises and falls use
// their own time constant; within SETTLE_EPSILON of the target it returns the target.
[[nodiscard]] float stepAlpha(float current, float target, float seconds) noexcept;

// A surface's gain alpha over time: the same moving/settled contract as Frost::CFrostState::step.
class CAlphaEase {
  public:
    // Moves toward `target`. The first call snaps. True while still moving: the caller
    // keeps frames coming until it is not. `seconds` is the time since the previous call,
    // unused by the first step of a move.
    [[nodiscard]] bool step(float target, float seconds) noexcept;

    [[nodiscard]] float alpha() const noexcept { return m_alpha; }
    [[nodiscard]] bool  seen() const noexcept { return m_seen; }

    void reset() noexcept {
        m_alpha  = 0.0f;
        m_seen   = false;
        m_moving = false;
    }

  private:
    float m_alpha  = 0.0f;
    bool  m_seen   = false;
    bool  m_moving = false;
};

} // namespace SurfaceContrast
