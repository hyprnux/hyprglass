#pragma once

#include "ContrastMeter.hpp"
#include "Frost.hpp"
#include "GlassRenderer.hpp"
#include "PartialBlur.hpp"
#include "PluginConfig.hpp"

#include <chrono>
#include <functional>
#include <optional>
#include <unordered_map>
#include <hyprland/src/desktop/view/window/Window.hpp>
#include <hyprland/src/render/decorations/IHyprWindowDecoration.hpp>
#include <hyprland/src/render/Framebuffer.hpp>
#include <hyprland/src/SharedDefs.hpp>

class CGlassDecoration : public IHyprWindowDecoration {
  public:
    explicit CGlassDecoration(PHLWINDOW window);
    ~CGlassDecoration() override;

    [[nodiscard]] SDecorationPositioningInfo getPositioningInfo() override;
    void                                     onPositioningReply(const SDecorationPositioningReply& reply) override;
    void                                     draw(Render::CRenderContext& ctx, PHLMONITOR monitor, float const& alpha, const Render::SWindowRenderPresentation&) override;
    [[nodiscard]] eDecorationType            getDecorationType() override;
    void                                     updateWindow(PHLWINDOW window) override;
    void                                     damageEntire() override;
    [[nodiscard]] eDecorationLayer           getDecorationLayer() override;
    [[nodiscard]] uint64_t                   getDecorationFlags() override;
    [[nodiscard]] std::string                getDisplayName() override;

    [[nodiscard]] PHLWINDOW getOwner();
    void                    renderPass(Render::CRenderContext& ctx, PHLMONITOR monitor, const float& alpha, bool xray);
    void                    onFullscreenStateChanged();

    // Content below committed damage in our sample region — resample next frame.
    // Public: a future commit-driven invalidation pass calls this on any
    // decoration whose padded box overlaps a commit from outside the
    // window's own surface tree. changed: where, in layout coordinates; nullopt when
    // not known, or when it reaches the whole glass.
    void markBackgroundDirty(const std::optional<CRegion>& changed = std::nullopt);

    // Where this glass itself looks different, in layout coordinates, once `changed` below
    // it is marked. Empty when it does not.
    [[nodiscard]] CRegion glassChangedBy(const std::optional<CRegion>& changed) const;

    // Folds this window into the monitor's render-order fingerprint. Public because
    // Hyprland draws some windows without decorations (X11 menus, tooltips), so
    // draw() never runs for them and main.cpp folds them from the window stage.
    void foldRenderFingerprint(Render::CRenderContext& ctx, const PHLMONITOR& monitor, float alpha);

    // Applies a mark markBackgroundDirty() owed under the rate limit once its
    // deadline passed, or re-arms the shared timer for it.
    void flushDeferredResample(std::chrono::steady_clock::time_point now);

    // Hyprland's active window changed (window.active, every decoration): starts
    // the focus light's fade and damages the glass if it is lit.
    void onActiveWindowChanged(const PHLWINDOW& activeWindow);

    // Pure predicate: true when the cached sample must not be reused as-is
    // this frame. Called identically from CGlassPassElement::needsLiveBlur()
    // (draw()-time) and from renderPass() itself — safe to call twice, no GL
    // calls. windowBox is monitor-local physical pixels (see callers).
    [[nodiscard]] bool wantsBackgroundResample(Render::CRenderContext& ctx, PHLMONITOR monitor, const CBox& windowBox, bool xray) const {
        return resampleNeeded(ctx, monitor, windowBox, xray) != EResample::NONE;
    }

    // Owner test without the shared_ptr copy getOwner() hands out.
    [[nodiscard]] bool  ownsWindow(const PHLWINDOW& window) const { return m_window == window; }
    // self_sample as of the last rendered frame, 0 when the glass is off. Read on
    // every watched surface commit, so it must not walk the preset chain.
    [[nodiscard]] float lastSelfSample() const { return m_lastSelfSample; }

    // The monitor is gone: its framebuffers can never be reused.
    void forgetMonitor(MONITORID monitor) { m_monitorGlass.erase(monitor); }

    // True when this window sampled its backdrop at or after `since`.
    [[nodiscard]] bool sampledSince(std::chrono::steady_clock::time_point since) const { return m_lastSampleAt >= since; }

    // Glass below is redrawn next frame: sample it in that same frame, past our own rate limit,
    // or we lag one interval and owe it again. A resample already waiting on the limit covers it.
    void resampleAfterGlassBelow();

    // False while every sample comes from the x-ray snapshot, which holds no window.
    [[nodiscard]] bool samplesWindows() const;

    // Public wrappers around the private tag/config resolution below, so other
    // glass consumers that key off this window (subsurface item glass — see
    // GlassSubsurfaceState.cpp) apply exactly the same enable/disable rules and
    // theme/preset tags as the window's own glass, without duplicating them.
    [[nodiscard]] bool        isGlassEnabled() const { return resolveEnabled() == EEnabledResolution::Enabled; }
    [[nodiscard]] bool        isThemeDark() const { return resolveThemeIsDark(); }
    [[nodiscard]] std::string presetName() const { return resolvePresetName(); }

    // Weak over the UP Hyprland owns: use .get()/-> only, never .lock().
    WP<CGlassDecoration> m_self;

  private:
    PHLWINDOWREF m_window;

    // The glass as one monitor draws it. A floating window reaching two monitors is drawn on
    // both in turn, each with its own backdrop, scale and framebuffer: one shared cache is a
    // miss on every frame of both.
    struct SMonitorGlass {
        SP<Render::IFramebuffer>  sample;
        GlassRenderer::SSampleMap map;
        bool                      hasSample = false;
        // what changed behind it since that sample
        PartialBlur::CStale stale;
        // What a partial blur of this sample needs to be right; a changed setting asks for a whole one.
        PartialBlur::SReach reach;
        float               blurRadius  = 0.0f;
        bool                areaAllowed = false;
        std::chrono::steady_clock::time_point wholeSampleAt{};
        // Partial blurs keep what changed with no commit: a whole sample is due after the last one.
        std::optional<std::chrono::steady_clock::time_point> wholeDueAt;
        // from the x-ray snapshot: switching x-ray on or off must not reuse the other kind
        bool fromSnapshot = false;
        // this monitor's SGlobalState::sceneGeneration at the last real sample
        uint64_t sceneGeneration = 0;
        // Frost: the eased amount and the frosted copy of the sample (see Frost.hpp).
        Frost::CFrostState frost;
        // The measured backdrop and the eased gain alpha (see ContrastMeter.hpp).
        SurfaceContrast::CContrastMeter contrast;
    };
    std::unordered_map<MONITORID, SMonitorGlass> m_monitorGlass;

    enum class EResample { NONE, AREA, WHOLE };
    [[nodiscard]] EResample resampleNeeded(Render::CRenderContext& ctx, PHLMONITOR monitor, const CBox& windowBox, bool xray) const;

    // Whether this style can blur a part of its sample alone: no effect reads the sample as a whole.
    [[nodiscard]] bool areaAllowed(const SResolveContext& resolveContext, const SMonitorGlass& glass, bool xray) const;
    // The partial blur `changed` asks for on that monitor; nullopt when a whole one is due.
    [[nodiscard]] static std::optional<PartialBlur::SPlan> planArea(const SMonitorGlass& glass, const PHLMONITOR& monitor,
                                                                    const std::optional<CRegion>& changed);

    void applyDirtyMark(std::chrono::steady_clock::time_point now, const std::optional<CRegion>& changed);
    // Damages what the owed samples read and show, on each monitor.
    void damageStale();
    // The monitors this window's glass is drawn on, with its sampled box there in framebuffer pixels.
    void forEachDrawnMonitor(const std::function<void(const PHLMONITOR&, const CBox&)>& callback) const;

    // Frees the caches of monitors the window no longer lives on.
    void pruneMonitorGlass(const PHLWINDOW& window);
    // Glass off: only the own monitor's sample stays, as a window on one monitor keeps it.
    void releaseForGlassOff(const PHLWINDOW& window);

    // Last geometry seen in updateWindow(), to detect real moves/resizes
    Vector2D m_lastPosition;
    Vector2D m_lastSize;

    std::chrono::steady_clock::time_point m_lastDirtyMark{};
    // A mark the rate limit held back: the last change of a burst must still land.
    std::optional<std::chrono::steady_clock::time_point> m_deferredResampleAt;
    // Since when a change has waited on that limit, and the last real sample.
    std::optional<std::chrono::steady_clock::time_point> m_heldBackSince;
    PartialBlur::CStale                                  m_heldBack;
    std::chrono::steady_clock::time_point                m_lastSampleAt{};

    // Whether we currently hold the noblur window property on our window.
    // Glass replaces Hyprland's blur, and Hyprland's cached-blur optimization
    // (blur:new_optimizations) composites translucent windows against a
    // snapshot taken before plugin decorations render — without noblur the
    // glass is invisible on static windows (#46).
    bool m_noBlurApplied = false;

    // Glass can start without a config reload (tags, hyprctl eval), and
    // each start rechecks that Hyprland shadows are on.
    bool m_glassWasEnabled = false;

    float m_lastSelfSample = 0.0f;
    bool  m_lastXray       = false; // x-ray as of the last draw that queued glass

    // Focus light: whether this is the active window, and the fade the last
    // change started (from its level then, at that time).
    bool                                  m_focusLightTarget = false;
    float                                 m_focusLightFrom   = 0.0f;
    std::chrono::steady_clock::time_point m_focusLightChangedAt{};
    // focus_light as of the last rendered frame, 0 when it, or the glass, is off.
    float m_lastFocusLightStrength = 0.0f;
    // What draw() folded into the render-order fingerprint this frame said the
    // fade was still running: renderPass() keeps frames coming until draw()
    // sees it settled, so the settled light bumps the scene once and glass
    // stacked above resamples it.
    bool m_focusLightFadingAtDraw = false;

    [[nodiscard]] bool  focusLightFading(std::chrono::steady_clock::time_point now) const;
    [[nodiscard]] float focusLightLevel(std::chrono::steady_clock::time_point now) const;
    void                damageFocusLight();

    // Damages the glass box only: frost changes how the cached sample is drawn, not the sample.
    void damageFrost();

    // Frame serial the last glass element was queued for, and its index in that
    // frame. Hyprland renders a floating window over fullscreen more than once
    // per frame, and only the last glass may sample and blur.
    uint64_t m_glassFrameSerial = 0;
    uint32_t m_glassQueueIndex  = 0;

    // Frame serial this window last folded into the monitor's render-order
    // fingerprint. draw() itself can run more than once per monitor frame for
    // the same window (floating over fullscreen), and only the first copy may
    // fold — a second fold in the same frame would make the hash depend on how
    // many duplicate copies happened to render, not on the scene.
    uint64_t m_lastFoldedFrameSerial = 0;
    float    m_foldedDim             = 0.0f; // dimPercent at the last fold

    void               queueGlassPass(Render::CRenderContext& ctx, float alpha, bool xray);
    [[nodiscard]] bool isCurrentGlassPass(uint64_t serial, uint32_t index) const {
        return serial == 0 || (serial == m_glassFrameSerial && index == m_glassQueueIndex);
    }

    void updateNoBlurProp(bool glassEnabled);
    void withdrawNoBlur();

    // The reason resolveEnabled() reached its answer, so callers can
    // attribute a Diagnostics counter to the actual cause instead of
    // re-deriving "is it opaque" independently — a window can be opaque and
    // still disabled for another reason (tag, global config) that took
    // precedence, and re-deriving would mis-attribute those to opaque-skip.
    enum class EEnabledResolution {
        Enabled,
        Disabled,              // hyprglass_disabled tag, or enabled = false
        DisabledBecauseOpaque, // skip_opaque_windows and the window is opaque
    };

    [[nodiscard]] EEnabledResolution resolveEnabled() const;
    [[nodiscard]] bool               resolveXray() const;
    [[nodiscard]] bool               resolveThemeIsDark() const;
    [[nodiscard]] std::string        resolvePresetName() const;

    friend class CGlassPassElement;
};
