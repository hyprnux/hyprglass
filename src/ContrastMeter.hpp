#pragma once

#include "GlassRenderer.hpp"
#include "SurfaceContrast.hpp"

#include <chrono>
#include <cstdint>
#include <optional>
#include <GLES3/gl32.h>
#include <hyprland/src/helpers/memory/Memory.hpp>
#include <hyprland/src/render/Framebuffer.hpp>
#include <hyprland/src/SharedDefs.hpp>

// The gain of one surface (adaptive_mode "uniform" or "local"): measures what lies behind its glass and keeps the
// gain alpha at the lowest value that reads against the text colour (SurfaceContrast.hpp
// has the maths). The measure is a small GPU pass over the blurred sample, read back
// without waiting for the GPU: a few frames later, the cells are there.
namespace SurfaceContrast {

// Frames a readback may stay pending before it is given up: the GPU did not answer.
inline constexpr int MAX_PENDING_POLLS = 120;

struct SUpdate {
    float alpha;      // the gain alpha to draw with this frame
    bool  needsFrame; // the measure or the ease is not done: the caller damages the glass for another frame
};

class CContrastMeter {
  public:
    CContrastMeter() = default;
    ~CContrastMeter();

    CContrastMeter(const CContrastMeter&)            = delete;
    CContrastMeter& operator=(const CContrastMeter&) = delete;

    // The surface's sample was rebuilt: its cells are owed.
    void sampleChanged() noexcept { m_measureOwed = true; }

    // What a surface does each draw: its resolved style says which adaptive_mode applies. Uniform and local
    // give the gain to draw with (and whether another frame is owed); pixel releases the meter and gives
    // only the adaptive_floor, if any. `sample` and `map` are the surface's cached sample and the map of the
    // box the glass shows; `caller` is as in update(); `boxLogicalPx` is the size of that box.
    struct SDrive {
        std::optional<float>        alpha; // the gain alpha, none = 0
        bool                        needsFrame = false;
        GlassRenderer::SAdaptiveMap map; // local mode: the map to draw with, texture 0 until the first one exists
    };
    [[nodiscard]] SDrive drive(const SResolveContext& resolveContext, MONITORID monitor, const SP<Render::IFramebuffer>& sample,
                               const GlassRenderer::SSampleMap& map, const SP<Render::IFramebuffer>& caller, const Vector2D& boxLogicalPx);

    // The surface measures nothing (or is gone): nothing shown, nothing held.
    void release() noexcept;

    // Deletes the GL objects released meters left behind. Needs the GL context, so drive() runs
    // it, never a destructor.
    static void flushDiscarded();

  private:
    // Uniform mode, once per draw, after the surface's sample is current.
    // `caller` is the framebuffer the glass draws into: bound again, with its viewport, on return.
    [[nodiscard]] SUpdate update(MONITORID monitor, const SP<Render::IFramebuffer>& sample, const GlassRenderer::SSampleMap& map,
                                 const SP<Render::IFramebuffer>& caller, const SSettings& settings, bool animated,
                                 std::chrono::steady_clock::time_point now);
    bool reduceAndRequest(MONITORID monitor, const SP<Render::IFramebuffer>& sample, const GlassRenderer::SSampleMap& map,
                          const SP<Render::IFramebuffer>& caller, SGrid grid, bool local);
    // adaptive_mode = local: measure at the grid of the box, work out the map, ease it, upload it when it changed
    [[nodiscard]] SDrive updateLocal(MONITORID monitor, const SP<Render::IFramebuffer>& sample, const GlassRenderer::SSampleMap& map,
                                     const SP<Render::IFramebuffer>& caller, const SSettings& settings, const Vector2D& boxLogicalPx,
                                     bool animated, std::chrono::steady_clock::time_point now);
    void uploadMap();
    void poll(MONITORID monitor);
    void abandonReadback() noexcept;
    void discardGlObjects() noexcept;

    SP<Render::IFramebuffer> m_target; // MAP_MAX_AXIS squared, RGBA8: the pass draws into its lower-left part
    GLuint                   m_buffer = 0; // pixel pack buffer of the readback
    GLsync                   m_fence  = nullptr;
    int                      m_polls  = 0;

    bool   m_measureOwed = false;
    // set once a reduction was asked for since the meter was last released: a surface that
    // starts measuring later has a sample but no cells, and must measure it once
    bool   m_asked = false;
    TCells m_cells{};
    bool   m_haveCells = false;

    // the target gain alpha is recomputed only when the cells or the settings changed
    SSettings m_lastSettings{};
    bool      m_targetValid  = false;
    float     m_cachedTarget = 0.0f;

    // local mode
    bool            m_local = false;      // the mode the state above belongs to
    bool            m_reqLocal = false;   // the pending readback is a local one
    SGrid           m_reqGrid{GRID, GRID}; // the grid of the pending readback
    SGrid           m_cellsGrid{GRID, GRID}; // the grid of the cells held
    TLocalCells     m_localCells{};
    SLocalTargets   m_localTargets{};
    CLocalEase      m_localEase;
    Vector2D        m_lastBox{-1.0, -1.0};
    bool            m_mapDirty = false;
    GLuint          m_mapTex = 0;
    SGrid           m_mapGrid{0, 0};      // the size of the texture

    CAlphaEase                            m_ease;
    std::chrono::steady_clock::time_point m_lastStep{};
};

} // namespace SurfaceContrast
