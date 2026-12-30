#include "GlassPassElement.hpp"
#include "Diagnostics.hpp"
#include "GlassDecoration.hpp"
#include "GlassSnapshotElement.hpp"
#include "Globals.hpp"
#include "PluginConfig.hpp"
#include "WindowGeometry.hpp"

#include <cmath>

CGlassPassElement::CGlassPassElement(const SGlassPassData& data)
    : m_data(data) {}

std::vector<UP<IPassElement>> CGlassPassElement::draw(Render::CRenderContext& ctx) {
    // debug:mode = hints_only: keep every hint below (damage, live blur,
    // simplification bypass) but do none of the GL work, to isolate the
    // render pass's own cost from the glass pipeline's.
    if (currentDebugMode() == EDebugMode::HINTS_ONLY)
        return {};

    if (!m_data.decoration.valid())
        return {};

    // Hyprland renders a floating window over fullscreen more than once per
    // frame; every copy but the last queued is a no-op, so the glass is applied
    // exactly once and samples the framebuffer as it is under the last copy.
    if (!m_data.decoration->isCurrentGlassPass(m_data.frameSerial, m_data.queueIndex))
        return {};

    m_data.decoration->renderPass(ctx, ctx.m_data.pMonitor.lock(), m_data.alpha, m_data.xray);

    return {};
}

std::optional<CBox> CGlassPassElement::paddedLogicalBox(Render::CRenderContext& ctx) const {
    if (!m_data.decoration.valid())
        return std::nullopt;

    auto window = m_data.decoration->getOwner();
    if (!window)
        return std::nullopt;

    const auto monitor = ctx.m_data.pMonitor.lock();
    auto box = WindowGeometry::computeWindowBox(window, monitor);
    if (!box)
        return std::nullopt;

    // IPassElement::boundingBox() is a monitor-local LOGICAL coordinate
    // contract; computeWindowBox() returns physical pixels for renderPass()'s
    // own use, so convert back and expand by our sampling padding here.
    const float scale = monitor->m_scale > 0.0f ? monitor->m_scale : 1.0f;
    box->scale(1.0 / scale).expand(GlassRenderer::SAMPLE_PADDING_PX / scale).noNegativeSize().round();
    if (!std::isfinite(box->x) || !std::isfinite(box->y) || !std::isfinite(box->w) || !std::isfinite(box->h) || box->w <= 0.0 || box->h <= 0.0)
        return std::nullopt;

    return box;
}

std::optional<CBox> CGlassPassElement::boundingBox(Render::CRenderContext& ctx) {
    return paddedLogicalBox(ctx);
}

bool CGlassPassElement::needsLiveBlur(Render::CRenderContext& ctx) {
    // debug:mode = gl_work_only: run the GL pipeline but withhold these
    // hints, isolating their render-pass cost (full re-render) from the
    // pipeline's own GL cost.
    if (currentDebugMode() == EDebugMode::GL_WORK_ONLY)
        return false;

    // Must agree with boundingBox() on whether a box exists: Hyprland's
    // CRenderPass::render() asserts a bounding box for any element reporting
    // live blur ("No bounding box for an element with live blur is illegal",
    // Pass.cpp) and aborts the compositor if it's absent. A truthy result
    // here also guarantees the decoration, its window and its monitor are
    // all valid, since paddedLogicalBox() checks each of them.
    if (!paddedLogicalBox(ctx).has_value())
        return false;

    const auto monitor = ctx.m_data.pMonitor.lock();
    const auto window   = m_data.decoration->getOwner();
    if (!monitor || !window)
        return false;

    const auto box = WindowGeometry::computeWindowBox(window, monitor);
    if (!box)
        return false;

    // Only expand damage/exempt occlusion when the cached background actually
    // needs a fresh sample this frame — a cache hit needs neither (see the
    // "Cache hit" case in renderPass()), from the same box renderPass() uses.
    if (!m_data.decoration->wantsBackgroundResample(ctx, monitor, *box, m_data.xray))
        return false;

    // An x-ray snapshot that already covers the box is sampled instead of the
    // frame. One that does not needs this hint: it un-occludes the background
    // under opaque windows so the snapshot copy picks it up this frame.
    return !(m_data.xray && xraySnapshotCovering(monitor, ctx.m_data.currentFB, *box));
}

CRegion CGlassPassElement::opaqueRegion(Render::CRenderContext&) {
    // The live blur hint has done its work by the time CRenderPass::simplify() asks this: what lies under
    // the glass stays drawn. Left set, planBackdropScopes() also has Hyprland copy the frame's damage, a
    // whole screen over a video wallpaper, for each window that resamples: a backdrop for its own blur,
    // which glass never reads. Hyprland 0.57.
    needsLiveBlurCached = false;
    return {};
}

bool CGlassPassElement::needsPrecomputeBlur(Render::CRenderContext&) {
    return false;
}

bool CGlassPassElement::disableSimplification(Render::CRenderContext&) {
    // Left enabled, including under debug:mode = gl_work_only: an element
    // whose padded box misses the render pass's damage is safely discarded.
    // One that survives discard still draws its whole box, so needsLiveBlur
    // above is what keeps the background beneath that box correct, not this.
    return false;
}

void CGlassPassElement::discard(Render::CRenderContext& ctx) {
    // CRenderPass::render() calls this in place of draw() for an element
    // simplify() dropped — renderPass() never runs for it, so it's otherwise
    // invisible to every other counter this file records. The only way
    // `hyprctl hyprglass stats` can show how many glass windows exist versus
    // how many are actually being kept current.
    if (const auto monitor = ctx.m_data.pMonitor.lock())
        Diagnostics::recordWindowPassDiscarded(monitor->m_id);

    IPassElement::discard(ctx);
}
