#pragma once

#include "ContrastMeter.hpp"
#include "Contour.hpp"
#include "DrawOrder.hpp"
#include "GlassRenderer.hpp"
#include "PluginConfig.hpp"

#include <array>
#include <chrono>
#include <optional>
#include <hyprland/src/desktop/view/LayerSurface.hpp>
#include <hyprland/src/desktop/view/Popup.hpp>
#include <hyprland/src/render/Framebuffer.hpp>
#include <hyprutils/math/Region.hpp>

class CGlassLayerSurface {
  public:
    // What the glass sits behind: the layer surface itself, or one of the popups Hyprland
    // draws for it in its separate popups pass.
    enum class ETarget { SURFACE, POPUP };

    // No popup: the glass of the layer surface itself.
    explicit CGlassLayerSurface(PHLLS layerSurface, WP<Desktop::View::CPopup> popup = {});
    ~CGlassLayerSurface();

    [[nodiscard]] ETarget target() const { return m_target; }

    // POPUP: the popup, nullptr once it is gone. CPopup is shared-owned, so locking it is safe.
    [[nodiscard]] SP<Desktop::View::CPopup> popup() const;

    // The glass box in global-logical coordinates, the family BackgroundDamageObserver's
    // damagedBox uses. Nullopt: nothing to glass (popup not drawn, layer or popup gone).
    [[nodiscard]] std::optional<CBox> globalBox() const;

    // globalBox() in monitor-local framebuffer pixels: the box every sample, mask and
    // composite of this state is computed in.
    [[nodiscard]] std::optional<CBox> pixelBox(PHLMONITOR monitor) const;

    // pixelBox() padded in monitor-local logical coordinates: the boundingBox() of both pass elements.
    [[nodiscard]] std::optional<CBox> paddedLogicalBox(PHLMONITOR monitor) const;

    // The surface draws what this glass shows on top (the layer's surface tree, or its popup's),
    // so its commits are content, not background.
    [[nodiscard]] bool ownsContentSurface(const SP<CWLSurfaceResource>& surface) const;

    // Where the glass mask for this layer comes from this frame. CONTOUR cuts like
    // ALPHA_THRESHOLD and also traces the outline for the edge (see Contour.hpp).
    enum class EMaskSource { ALPHA_THRESHOLD, PROTOCOL_REGION, CONTOUR, NONE };

    // Phase 1 (pre-surface): sample+blur background, redirect currentFB → temp FBO
    void sampleAndRedirect(Render::CRenderContext& ctx, PHLMONITOR monitor, float alpha, bool xray);

    // Resolved once per frame where the pass element is queued. Never for the surface
    // of a background or bottom layer: it renders before the snapshot is taken.
    [[nodiscard]] bool resolveXray() const;

    // The x-ray snapshot holds everything this layer would sample.
    [[nodiscard]] bool xraySnapshotCovers(Render::CRenderContext& ctx, PHLMONITOR monitor) const;

    // The cached sample is missing or stale, so sampleAndRedirect() takes a new one.
    // CGlassLayerPassElement::needsLiveBlur() asks the same question before the draw:
    // both must get the same answer, so neither keeps a copy of the conditions.
    [[nodiscard]] bool wantsBackgroundResample(PHLMONITOR monitor, const CBox& layerBox, bool xray) const;

    // Phase 2 (post-surface): restore currentFB, apply glass masked by temp FBO, blit surface
    void compositeAndRestore(Render::CRenderContext& ctx, PHLMONITOR monitor, float alpha, EMaskSource maskSource);

    void damageIfMoved();

    // Content below committed damage in our sample region — resample next frame
    void markBackgroundDirty();

    [[nodiscard]] bool sampledSince(std::chrono::steady_clock::time_point since) const { return m_lastSampleAt >= since; }

    // False for content Hyprland draws after this glass, or that its x-ray snapshot never holds.
    [[nodiscard]] bool canSample(DrawOrder::EPlane plane) const;

    // Applies a mark markBackgroundDirty() owed under the rate limit once its
    // deadline passed, or re-arms the shared timer for it.
    void flushDeferredResample(std::chrono::steady_clock::time_point now);

    [[nodiscard]] bool liveResampleEnabled() const;

    // mask_mode = contour: the app committed new content, so the outline field is stale.
    // Rebuilt on the layer's next draw, at most every Contour::MIN_REBUILD_INTERVAL.
    void markContourContentChanged();

    // The field is held, so a commit of this layer's own content matters.
    [[nodiscard]] bool holdsContour() const { return m_contour.held(); }

    // A field build is due for this draw, whether the content changed or what the field depends
    // on did (see contourBuildKey()): the render pass must redraw the whole layer for it.
    [[nodiscard]] bool needsContourBuild(Render::CRenderContext& ctx, PHLMONITOR monitor, const CBox& layerBox, float alpha) const;

    // Frees the field (and the shared build targets with the last one): the layer is no
    // longer drawn with contour, or is gone.
    void releaseContour() { m_contour.release(); }

    // Decides ALPHA_THRESHOLD vs PROTOCOL_REGION vs NONE for this glass, based on
    // mask_mode and the root surface's (the layer's or the popup's) ext-background-effect-v1 state.
    [[nodiscard]] EMaskSource resolveMaskSource() const;

    [[nodiscard]] PHLLS getLayerSurface() const;

    // PROTOCOL_REGION only: the blur region's bounding box in the same
    // monitor-pixel space as layerBox/regionRects (matches transformedBlurRegion()
    // below). layerBox is the caller's already-computed pixelBox()
    // result (both call sites have one in hand; avoids recomputing it here). Used to
    // shrink the sample blit box, never the composite draw or boundingBox() (both stay
    // full-layer — see GlassLayerSurface.cpp). Nullopt when the region is empty.
    [[nodiscard]] std::optional<CBox> regionBoundingBoxAbsolute(PHLMONITOR monitor, const CBox& layerBox) const;

    // PROTOCOL_REGION only: the blur region's bounding box in global-logical
    // coordinates — the family BackgroundDamageObserver's damagedBox uses (no
    // monitor scale/transform: logical space needs none). Deliberately a
    // separate coordinate family from regionBoundingBoxAbsolute() above; reusing
    // that monitor-pixel-space box against damagedBox would be silently wrong at
    // any scale != 1 or monitor position != (0,0).
    [[nodiscard]] std::optional<CBox> regionBoundingBoxGlobal() const;

  private:
    PHLLSREF     m_layerSurface;
    WP<Desktop::View::CPopup> m_popup;
    ETarget      m_target = ETarget::SURFACE;
    SP<Render::IFramebuffer> m_sampleFramebuffer;
    SP<Render::IFramebuffer> m_surfaceTempFramebuffer;
    GlassRenderer::SSampleMap m_sampleMap;
    bool         m_hasCachedSample = false;
    bool         m_backgroundDirty = false;
    std::chrono::steady_clock::time_point m_lastDirtyMark{};
    std::chrono::steady_clock::time_point m_lastSampleAt{};
    // A mark the rate limit held back: the last change of a burst must still land.
    std::optional<std::chrono::steady_clock::time_point> m_deferredResampleAt;

    // Set at the end of sampleAndRedirect() when currentFB was actually redirected
    // to the temp FBO this frame, cleared by compositeAndRestore() after it reads it.
    // Guards against compositing against a stale temp FBO when the render pass
    // discarded the pre-surface element (see disableSimplification() in
    // GlassLayerPassElement.cpp).
    bool         m_redirectedThisFrame = false;

    void damageSampleRegion();

    // The measured sample and the eased gain (see ContrastMeter.hpp). The gain is worked out in
    // sampleAndRedirect(), while the caller's framebuffer is bound, and drawn by compositeAndRestore().
    SurfaceContrast::CContrastMeter m_contrast;
    std::optional<float>            m_gainAlpha;
    GlassRenderer::SAdaptiveMap     m_gainMap;
    // The glass box only, unlike damageSampleRegion(): the gain settling changes nothing around it.
    void damageGain();

    // The cached sample came from the x-ray snapshot: switching x-ray on or off
    // must not reuse a sample of the other.
    bool m_cachedFromSnapshot = false;

    // Last globalBox() position/size, to detect movement and expand damage
    Vector2D     m_lastPosition;
    Vector2D     m_lastSize;

    // Scene generation at last blur — skip re-sampling when only the layer
    // surface content changed (e.g. clock tick) but the background didn't.
    uint64_t     m_lastSceneGeneration = 0;

    // Transformed blur region computed by sampleAndRedirect() this frame
    // (PROTOCOL_REGION only, empty otherwise), reused by compositeAndRestore()'s
    // regionRects mask upload so the scale/translate sequence doesn't
    // run twice per frame. compositeAndRestore() recomputes via
    // transformedBlurRegion() as a defensive fallback if this is empty when it
    // shouldn't be (mask source disagreeing between the two calls in one frame).
    CRegion      m_cachedTransformedRegion;

    // Region bounding box the cached sample texture was taken from (same
    // coordinate space as m_cachedTransformedRegion's extents; nullopt = the
    // texture covers the full layer box). Written only when sampleAndRedirect()
    // actually samples, never on a deferred or cache-hit frame, so it always
    // describes m_sampleFramebuffer. Reused by compositeAndRestore() to build the
    // sampleUVOffset/uvScale mask uniforms that reconcile sampleBackground()'s
    // region-shrunk sample box against the full-layer quad UV (see
    // toSampleBoxUV() in Shaders.hpp) — without this, sampleBlurred() would
    // index the (now smaller) sample texture as if it still covered the whole
    // layer, warping the visible blur. Also compared frame-to-frame in
    // sampleAndRedirect() to force a resample when the region itself moves or
    // resizes with no other invalidation trigger (a layer's own commit doesn't
    // mark itself dirty).
    std::optional<CBox> m_cachedRegionSampleBox;

    // The box the background is sampled from: the blur region's bounding box in
    // PROTOCOL_REGION mode, nullopt (the whole layer box) otherwise.
    [[nodiscard]] std::optional<CBox> sampleRegionBox(PHLMONITOR monitor, const CBox& layerBox) const;

    // Surface-local logical blur region intersected to the layer's own size,
    // then scaled/translated into layerBox's pixel space —
    // shared by regionBoundingBoxAbsolute() and compositeAndRestore()'s
    // regionRects upload so both use identical, proven math.
    [[nodiscard]] CRegion transformedBlurRegion(PHLMONITOR monitor, const CBox& layerBox) const;

    // Saved currentFB pointer, restored in compositeAndRestore
    SP<Render::IFramebuffer> m_savedCurrentFB;

    // mask_mode = contour: the traced outline, rebuilt when the content changes.
    Contour::CField m_contour;

    // Brings the field up to date for this draw (a build when one is due and this frame redraws
    // the whole layer) and points maskInfo at it. False: draw with the layer's rectangle, as every
    // other layer does: no field yet, a stale one for another size, or contour unavailable.
    [[nodiscard]] bool attachContour(Render::CRenderContext& ctx, PHLMONITOR monitor, const CBox& layerBox, float alpha,
                                     const SResolveContext& resolveContext, GlassRenderer::SMaskInfo& maskInfo);

    // What a field build depends on besides its content, for this draw. attachContour() builds
    // against it and needsContourBuild() asks the render pass for a full redraw when it changed,
    // so both must read it from here. Nullopt: no field can be built for this layer.
    [[nodiscard]] std::optional<Contour::SBuildKey> contourBuildKey(PHLMONITOR monitor, const CBox& layerBox, const Vector2D& targetSize, float alpha,
                                                                    const SResolveContext& resolveContext) const;

    // The settings levels this glass reads, first set value wins: for a popup its own
    // (namespace, then layers.popups), then the layer's (namespace, then layers).
    struct SSettingsChain {
        std::array<SSurfaceGlassSettings, 4> levels;
        size_t                               count = 0;

        template <typename T>
        [[nodiscard]] std::optional<T> first(std::optional<T> SSurfaceGlassSettings::* field) const {
            for (size_t i = 0; i < count; i++) {
                if (const auto& value = levels[i].*field)
                    return value;
            }
            return std::nullopt;
        }
    };
    [[nodiscard]] SSettingsChain settingsChain() const;

    // The root surface whose content and ext-background-effect state this glass follows.
    [[nodiscard]] SP<Desktop::View::CWLSurface> contentRoot() const;
    [[nodiscard]] bool                          contentMapped() const;
    // The layer's position, size or fade (and the popup's fade) is animating.
    [[nodiscard]] bool contentAnimating() const;

    // The layer's own temp FBO, or for a popup the per-monitor one items use too (see Globals.hpp).
    [[nodiscard]] SP<Render::IFramebuffer>& tempFramebuffer(const PHLMONITOR& monitor);

    // pixelBox() the cached sample was taken at. A popup bumps no scene generation (only
    // later popups draw over it), so this is how its own move reaches its cache.
    std::optional<CBox> m_sampledPixelBox;

    // mask_threshold and mask_feather as configured, through settingsChain().
    [[nodiscard]] float resolveMaskThreshold() const;
    [[nodiscard]] float resolveMaskFeather() const;

    [[nodiscard]] bool           resolveThemeIsDark() const;
    [[nodiscard]] std::string    resolvePresetName() const;
    [[nodiscard]] ELayerMaskMode resolveMaskMode() const;
    // hg.layer() shape of this glass (a popup's from its popups table, never the layer's);
    // nullopt = the whole box
    [[nodiscard]] std::optional<SLayerShape> resolveShape() const;
};
