#include "GlassDecoration.hpp"
#include "BackgroundDamageObserver.hpp"
#include "BuiltInPresets.hpp"
#include "Diagnostics.hpp"
#include "GlassPassElement.hpp"
#include "GlassRenderer.hpp"
#include "GlassSnapshotElement.hpp"
#include "Globals.hpp"
#include "Hash.hpp"
#include "RenderGuards.hpp"
#include "WindowGeometry.hpp"
#include "WorkspaceAnimation.hpp"

#include <algorithm>
#include <utility>
#include <GLES3/gl32.h>
#include <hyprland/src/desktop/view/window/Window.hpp>
#include <hyprland/src/desktop/view/window/WindowPresentation.hpp>
#include <hyprland/src/desktop/rule/windowRule/WindowRuleApplicator.hpp>
#include <hyprland/src/desktop/state/FocusState.hpp>
#include <hyprland/src/managers/fullscreen/FullscreenController.hpp>
#include <hyprland/src/render/OpenGL.hpp>
#include <hyprland/src/render/Renderer.hpp>
#include <hyprland/src/state/MonitorState.hpp>

CGlassDecoration::CGlassDecoration(PHLWINDOW window)
    : IHyprWindowDecoration(window), m_window(window) {
}

CGlassDecoration::~CGlassDecoration() {
    withdrawNoBlur();
}

// Glass replaces Hyprland's blur for this window. Mark glassed windows with
// the noblur property so Hyprland composites their translucency against the
// live framebuffer (which contains the glass) instead of its pre-frame cached
// blur snapshot, which is captured before plugin decorations render (#46).
void CGlassDecoration::updateNoBlurProp(bool glassEnabled) {
    const auto& config = g_pGlobalState->config;
    const bool manage = config.manageWindowBlur && **config.manageWindowBlur;

    if (!manage || !glassEnabled) {
        withdrawNoBlur();
        return;
    }

    if (m_noBlurApplied)
        return;

    try {
        const auto window = m_window.lock();
        if (window && window->m_ruleApplicator) {
            window->m_ruleApplicator->noBlur().set(true, Desktop::Types::PRIORITY_SET_PROP);
            m_noBlurApplied = true;
            damageEntire();
        }
    } catch (...) {}
}

void CGlassDecoration::withdrawNoBlur() {
    if (!m_noBlurApplied)
        return;
    m_noBlurApplied = false;

    try {
        const auto window = m_window.lock();
        if (window && window->m_ruleApplicator) {
            window->m_ruleApplicator->noBlur().unset(Desktop::Types::PRIORITY_SET_PROP);
            damageEntire();
        }
    } catch (...) {}
}

// Fullscreen toggles re-apply window rules, which can drop the noblur prop
// while m_noBlurApplied still claims it's held.
void CGlassDecoration::onFullscreenStateChanged() {
    m_noBlurApplied = false;
    damageEntire();
}

static float selfSampleFor(const SResolveContext& ctx) {
    return std::clamp(resolvePresetFloat(ctx, &SPresetValues::selfSample, &SOverridableConfig::selfSample), 0.0f, 1.0f);
}

// Not std::clamp: a NaN must read as off, not reach the shader.
static float focusLightFor(const SResolveContext& ctx) {
    const float value = resolvePresetFloat(ctx, &SPresetValues::focusLight, &SOverridableConfig::focusLight);
    return value > 0.0f ? std::min(value, 1.0f) : 0.0f;
}

// Not std::clamp: a NaN must read as off, not reach the shader.
static float frostFor(const SResolveContext& ctx) {
    const float value = resolvePresetFloat(ctx, &SPresetValues::frost, &SOverridableConfig::frost, GlobalDefaults::FROST);
    return value > 0.0f ? std::min(value, 1.0f) : 0.0f;
}

static float frostBlurFor(const SResolveContext& ctx) {
    const float value = resolvePresetFloat(ctx, &SPresetValues::frostBlur, &SOverridableConfig::frostBlur, GlobalDefaults::FROST_BLUR);
    return value > 0.0f ? std::min(value, Frost::BLUR_MAX) : 0.0f;
}

static constexpr std::chrono::milliseconds FOCUS_LIGHT_FADE{200};

// Hyprland's animations:enabled; a key that cannot be read counts as on.
static bool hyprlandAnimationsEnabled() {
    const auto& pointer = g_pGlobalState->config.animationsEnabled;
    return !pointer.dataptr || readBoolConfig(pointer);
}

bool CGlassDecoration::focusLightFading(std::chrono::steady_clock::time_point now) const {
    return now - m_focusLightChangedAt < FOCUS_LIGHT_FADE && hyprlandAnimationsEnabled();
}

float CGlassDecoration::focusLightLevel(std::chrono::steady_clock::time_point now) const {
    const float target = m_focusLightTarget ? 1.0f : 0.0f;
    if (!focusLightFading(now))
        return target;

    const float progress = std::clamp(std::chrono::duration<float>(now - m_focusLightChangedAt) / FOCUS_LIGHT_FADE, 0.0f, 1.0f);
    const float eased    = progress * progress * (3.0f - 2.0f * progress);
    return m_focusLightFrom + (target - m_focusLightFrom) * eased;
}

// The light lies inside the glass box: damaging the window box is enough, and
// unlike damageEntire() leaves the sampling margin around it alone.
static void damageGlassBox(const PHLWINDOW& window) {
    if (!window)
        return;

    if (const auto box = WindowGeometry::computePaddedGlobalBox(window, 0.0f))
        g_pHyprRenderer->damageBox(*box);
}

void CGlassDecoration::damageFocusLight() {
    damageGlassBox(m_window.lock());
}

void CGlassDecoration::damageFrost() {
    damageGlassBox(m_window.lock());
}

void CGlassDecoration::onActiveWindowChanged(const PHLWINDOW& activeWindow) {
    // A closing last window is announced as active with focus already cleared.
    const auto focus  = Desktop::focusState();
    const bool active = activeWindow && ownsWindow(activeWindow) && focus && focus->window() == activeWindow;
    if (active == m_focusLightTarget)
        return;

    const auto now        = std::chrono::steady_clock::now();
    m_focusLightFrom      = focusLightLevel(now);
    m_focusLightTarget    = active;
    m_focusLightChangedAt = now;

    // a hidden workspace keeps its last strength; renderPass() damages it once shown
    const auto window = m_window.lock();
    if (m_lastFocusLightStrength > 0.0f && window && window->m_workspace && window->m_workspace->visible())
        damageFocusLight();
}

CGlassDecoration::EEnabledResolution CGlassDecoration::resolveEnabled() const {
    const auto& config = g_pGlobalState->config;
    const bool globalEnabled = config.enabled && **config.enabled;
    const bool skipOpaque    = config.skipOpaqueWindows && **config.skipOpaqueWindows;

    try {
        const auto window = m_window.lock();
        if (window && window->m_ruleApplicator) {
            const auto& tags = window->m_ruleApplicator->m_tagKeeper;
            // isTagged() already matches dynamic tags ("tag*") — no stripping needed here.
            // Disabled tag wins over enabled tag if both are present.
            if (tags.isTagged(std::string(TAG_DISABLED)))
                return EEnabledResolution::Disabled;
            if (tags.isTagged(std::string(TAG_ENABLED)))
                return EEnabledResolution::Enabled;
        }

        // A global disable must pre-empt the opaque-skip check below: otherwise
        // an opaque window with the plugin off entirely would still resolve to
        // DisabledBecauseOpaque and inflate the opaque-skip counter in draw().
        if (!globalEnabled)
            return EEnabledResolution::Disabled;

        // Nothing behind an opaque window is visible, unless the window
        // self-samples: then the glass shows the window's own content, which
        // does change, so the opaque-skip must yield to it.
        if (skipOpaque && window && window->presentation().opaque()) {
            const bool         isDark = resolveThemeIsDark();
            const std::string  preset = resolvePresetName();
            const SResolveContext ctx = {preset, isDark, config, g_pGlobalState->customPresets};
            if (selfSampleFor(ctx) <= 0.0f)
                return EEnabledResolution::DisabledBecauseOpaque;
        }
    } catch (...) {}

    return globalEnabled ? EEnabledResolution::Enabled : EEnabledResolution::Disabled;
}

bool CGlassDecoration::resolveThemeIsDark() const {
    try {
        const auto window = m_window.lock();
        if (window && window->m_ruleApplicator) {
            const std::string lightTag = std::string(TAG_THEME_PREFIX) + "light";
            const std::string darkTag  = std::string(TAG_THEME_PREFIX) + "dark";
            if (window->m_ruleApplicator->m_tagKeeper.isTagged(lightTag))
                return false;
            if (window->m_ruleApplicator->m_tagKeeper.isTagged(darkTag))
                return true;
        }

        const auto& config = g_pGlobalState->config;
        const auto theme = readStringConfig(config.defaultTheme);
        if (!theme.empty())
            return theme != "light";
    } catch (...) {}

    return true;
}

bool CGlassDecoration::resolveXray() const {
    if (!xrayHasBackground())
        return false;

    const bool            isDark = resolveThemeIsDark();
    const std::string     preset = resolvePresetName();
    const SResolveContext ctx    = {preset, isDark, g_pGlobalState->config, g_pGlobalState->customPresets};
    return resolvePresetInt(ctx, &SPresetValues::xray, &SOverridableConfig::xray, GlobalDefaults::XRAY) > 0;
}

std::string CGlassDecoration::resolvePresetName() const {
    try {
        const auto window = m_window.lock();
        if (window && window->m_ruleApplicator) {
            for (const auto& tag : window->m_ruleApplicator->m_tagKeeper.getTags()) {
                if (tag.starts_with(TAG_PRESET_PREFIX))
                    return stripDynamicTagMarker(tag.substr(TAG_PRESET_PREFIX.size()));
            }
        }

        const auto& config = g_pGlobalState->config;
        const auto preset = readStringConfig(config.defaultPreset);
        if (!preset.empty())
            return std::string(preset);
    } catch (...) {}

    return "default";
}

SDecorationPositioningInfo CGlassDecoration::getPositioningInfo() {
    SDecorationPositioningInfo info;
    info.priority       = 10000;
    info.policy         = DECORATION_POSITION_ABSOLUTE;
    info.desiredExtents = {{0, 0}, {0, 0}};
    return info;
}

void CGlassDecoration::onPositioningReply(const SDecorationPositioningReply& reply) {}

void CGlassDecoration::queueGlassPass(Render::CRenderContext& ctx, float alpha, bool xray) {
    // A duplicate copy is redirected into the dedupe sink and dropped whole: it
    // needs no glass, and stamping it would leave the surviving element stale.
    if (g_pGlobalState->dedupe.guard)
        return;

    CGlassPassElement::SGlassPassData data{m_self, alpha};
    data.xray = xray;

    // Only the real monitor pass is de-duplicated: snapshots, screencopy and
    // overview framebuffers render the window once, out of frame order.
    const bool managed = g_pGlobalState->frameSerial != 0 && !ctx.m_renderingSnapshot &&
        ctx.m_data.projectionType == Render::RPT_MONITOR;

    if (managed) {
        if (m_glassFrameSerial != g_pGlobalState->frameSerial) {
            m_glassFrameSerial = g_pGlobalState->frameSerial;
            m_glassQueueIndex  = 0;
        } else
            ++m_glassQueueIndex;

        data.frameSerial = m_glassFrameSerial;
        data.queueIndex  = m_glassQueueIndex;
    }

    // The pass current at RENDER_PRE_WINDOW, not the one current now: draw() runs inside
    // Hyprland's redirect for transformed windows (wobble, motion blur), whose nested
    // pass renders into a work buffer cleared to transparent, so there is nothing to
    // sample. A plugin's own redirect around renderWindow still receives it.
    const auto windowPass = g_pGlobalState->dedupe.windowPass;
    (windowPass ? *windowPass : g_pHyprRenderer->currentPass(ctx)).add(makeUnique<CGlassPassElement>(data));
}

// Render-order fingerprint: fold this window's identity/geometry/alpha into
// the monitor's running hash in z-order, before resolveEnabled() so background
// windows still count. Guarded by isForeignRender(), not a bare mainFB check,
// since a foreign replay's z-order isn't this frame's real one. Folded at most
// once per frameSerial: draw() itself runs 2-3x per monitor frame for a floating
// window over fullscreen, and folding every copy would make the hash depend on
// how many of those copies happened to render this frame rather than on the scene.
void CGlassDecoration::foldRenderFingerprint(Render::CRenderContext& ctx, const PHLMONITOR& monitor, float alpha) {
    if (!g_pGlobalState || !monitor || RenderGuards::isForeignRender(ctx))
        return;

    if (g_pGlobalState->frameSerial != 0 && m_lastFoldedFrameSerial == g_pGlobalState->frameSerial)
        return;

    const auto window = m_window.lock();
    if (!window)
        return;

    const auto workspace = window->m_workspace;
    const Vector2D workspaceRenderOffset =
        (workspace && !(window->m_state & Desktop::View::WINDOW_STATE_PINNED)) ? workspace->m_renderOffset->value() : Vector2D();
    const auto fullscreenMode = Fullscreen::controller()->getFullscreenModes(window).internal;

    auto& fingerprint = g_pGlobalState->renderFingerprints[monitor->m_id];
    Hash::hashCombine(fingerprint.runningHash, window.get(), window->positionAnimation()->value(),
                       window->sizeAnimation()->value(), alpha, fullscreenMode, workspaceRenderOffset);

    // dim eases with no commit, and glass stacked above holds it in its sample
    if (const float dim = window->presentation().dimPercent(); dim != std::exchange(m_foldedDim, dim)) {
        for (const auto& reached : State::monitorState()->monitors()) {
            if (WindowGeometry::glassReaches(window, reached))
                g_pGlobalState->bumpDimGeneration(reached);
        }
        BackgroundDamageObserver::markGlassAbove(window, {});
    }

    // The fade itself is not folded, only its start and its end: glass
    // stacked above resamples the settled light, not every fade step.
    m_focusLightFadingAtDraw = m_lastFocusLightStrength > 0.0f && focusLightFading(std::chrono::steady_clock::now());
    if (m_lastFocusLightStrength > 0.0f)
        Hash::hashCombine(fingerprint.runningHash, m_focusLightFadingAtDraw ? 2 : static_cast<int>(m_focusLightTarget));

    // Same for frost: glass stacked above resamples where the ease starts and where it ends.
    if (const auto glass = m_monitorGlass.find(monitor->m_id); glass != m_monitorGlass.end()) {
        const auto& frost = glass->second.frost;
        if (frost.moving() || frost.amount() > 0.0f)
            Hash::hashCombine(fingerprint.runningHash, frost.moving() ? 2 : 1);
    }

    m_lastFoldedFrameSerial = g_pGlobalState->frameSerial;
}

void CGlassDecoration::draw(Render::CRenderContext& ctx, PHLMONITOR monitor, float const& alpha, const Render::SWindowRenderPresentation&) {
    if (!g_pGlobalState)
        return;

    foldRenderFingerprint(ctx, monitor, alpha);

    const auto enabledResolution = resolveEnabled();
    const bool enabled = enabledResolution == EEnabledResolution::Enabled;
    updateNoBlurProp(enabled);
    if (enabled && !m_glassWasEnabled)
        scheduleShadowsForWindowGlass();
    m_glassWasEnabled = enabled;
    if (!enabled) {
        m_lastSelfSample         = 0.0f;
        m_lastFocusLightStrength = 0.0f;
        releaseForGlassOff(m_window.lock());

        // Only count a skip that resolveEnabled() itself attributes to
        // skip_opaque_windows — a tag or global-disable skip doesn't have a
        // counter of its own (see EEnabledResolution) and isn't counted here.
        if (monitor && enabledResolution == EEnabledResolution::DisabledBecauseOpaque)
            Diagnostics::recordWindowOpaqueSkipped(monitor->m_id);
        return;
    }

    // A foreign render must not queue a pass element at all: it would sample its own
    // framebuffer into this window's real, persistent background cache.
    if (RenderGuards::isForeignRender(ctx))
        return;

    const auto window = m_window.lock();
    pruneMonitorGlass(window);

    // only the shadow reaches this monitor: its glass would be drawn entirely off screen
    if (window && monitor && WindowGeometry::glassReaches(window, monitor)) {
        const bool xray = resolveXray();
        m_lastXray      = xray;
        if (xray)
            requestXraySnapshot(monitor);

        queueGlassPass(ctx, alpha, xray);
    }

    // A slide translates the scene under us without any geometry change, and
    // Hyprland's per-tick window damage carries none of our sampling padding.
    // Damage only: no sample state may be touched from a render.
    if (window && !(window->m_state & Desktop::View::WINDOW_STATE_PINNED)) {
        const auto workspace = window->m_workspace;
        if (workspace && workspace->m_renderOffset->isBeingAnimated())
            damageEntire();
    }
}

PHLWINDOW CGlassDecoration::getOwner() {
    return m_window.lock();
}

static PHLMONITOR monitorById(MONITORID id) {
    for (const auto& monitor : State::monitorState()->monitors()) {
        if (monitor && monitor->m_id == id)
            return monitor;
    }
    return nullptr;
}

void CGlassDecoration::pruneMonitorGlass(const PHLWINDOW& window) {
    if (!window || m_monitorGlass.empty() || (m_monitorGlass.size() == 1 && m_monitorGlass.begin()->first == window->monitorID()))
        return;

    // Kept for the drawn box (where draw() queues glass) and the resting one: a slide leaves
    // either for a moment, and a sample freed then is only allocated again.
    auto resting = window->getWindowMainSurfaceBox();
    resting.translate(window->presentation().floatingOffset());

    std::erase_if(m_monitorGlass, [&](const auto& entry) {
        const auto monitor = monitorById(entry.first);
        if (!monitor)
            return true;
        if (window->m_monitor == monitor || WindowGeometry::glassReaches(window, monitor))
            return false;
        return !MonitorReach::reaches(resting.copy().translate(-monitor->m_position), monitor->m_size);
    });
}

void CGlassDecoration::releaseForGlassOff(const PHLWINDOW& window) {
    std::erase_if(m_monitorGlass, [&window](const auto& entry) { return !window || entry.first != window->monitorID(); });
    for (auto& [_, glass] : m_monitorGlass) {
        glass.frost.reset();
        glass.contrast.release();
    }
}

bool CGlassDecoration::samplesWindows() const {
    return !m_lastXray || std::ranges::any_of(m_monitorGlass, [](const auto& entry) { return !entry.second.fromSnapshot; });
}

// A partial blur keeps what changed with no commit (a border fading behind the glass) until the next whole
// one, which every blur used to be. A change that comes this long after the last whole sample takes a whole
// one itself, and one follows the last partial blur after as long, when such a fade is over.
static constexpr auto WHOLE_SAMPLE_EVERY = std::chrono::seconds(1);

bool CGlassDecoration::areaAllowed(const SResolveContext& resolveContext, const SMonitorGlass& glass, bool xray) const {
    return !xray && m_lastSelfSample <= 0.0f && frostFor(resolveContext) <= 0.0f && !glass.frost.active() &&
        resolveAdaptiveMode(resolveContext) == EAdaptiveMode::PIXEL;
}

std::optional<PartialBlur::SPlan> CGlassDecoration::planArea(const SMonitorGlass& glass, const PHLMONITOR& monitor,
                                                             const std::optional<CRegion>& changed) {
    if (!changed || !glass.hasSample || !glass.areaAllowed)
        return std::nullopt;

    const auto grid = GlassRenderer::gridOf(glass.map, monitor->m_transformedSize);
    auto       plan = PartialBlur::planFor(PartialBlur::toPixels(*changed, monitor->m_position, monitor->m_scale), grid, glass.reach);
    return PartialBlur::worthIt(plan, grid) ? std::optional(std::move(plan)) : std::nullopt;
}

CRegion CGlassDecoration::glassChangedBy(const std::optional<CRegion>& changed) const {
    CRegion    shown;
    const auto now = std::chrono::steady_clock::now();
    forEachDrawnMonitor([&](const PHLMONITOR& monitor, const CBox& sampled) {
        const auto entry = m_monitorGlass.find(monitor->m_id);
        const auto plan  = entry == m_monitorGlass.end() || entry->second.stale.whole() || now - entry->second.wholeSampleAt >= WHOLE_SAMPLE_EVERY ?
            std::nullopt :
            planArea(entry->second, monitor, changed);
        shown.add(PartialBlur::toLayout(plan ? plan->shown : CRegion(sampled), monitor->m_position, monitor->m_scale));
    });
    const auto box = WindowGeometry::computePaddedGlobalBox(m_window.lock(), 0.0f);
    return box ? shown.intersect(*box) : CRegion{};
}

void CGlassDecoration::markBackgroundDirty(const std::optional<CRegion>& changed) {
    // Every cache already waits for this sample, and the damage asked then is on its way. A
    // window never drawn has none, and samples on its first frame anyway.
    if (std::ranges::all_of(m_monitorGlass, [&](const auto& entry) { return entry.second.stale.covers(changed); }))
        return;

    // more of a sample already owed costs no extra one: the rate limit has let it through
    const bool owed = std::ranges::all_of(m_monitorGlass, [](const auto& entry) { return entry.second.stale.any(); });

    const auto& config = g_pGlobalState->config;
    const int64_t fps = config.windowsLiveResampleFps ? **config.windowsLiveResampleFps : 0;
    const auto now = std::chrono::steady_clock::now();
    if (fps > 0 && !owed) {
        const auto interval = std::chrono::nanoseconds(1'000'000'000 / fps);
        if (now - m_lastDirtyMark < interval) {
            if (!m_heldBackSince)
                m_heldBackSince = now;
            m_heldBack.add(changed);
            m_deferredResampleAt = m_lastDirtyMark + interval;
            BackgroundDamageObserver::deferResample(*m_deferredResampleAt);
            return;
        }
    }
    applyDirtyMark(owed ? m_lastDirtyMark : now, changed);
}

void CGlassDecoration::resampleAfterGlassBelow() {
    // a deadline already past has no timer coming (observer switched off): it covers nothing
    const auto now = std::chrono::steady_clock::now();
    if (m_deferredResampleAt && *m_deferredResampleAt > now) {
        m_heldBack.add(std::nullopt);
        return;
    }
    if (!std::ranges::all_of(m_monitorGlass, [](const auto& entry) { return entry.second.stale.whole(); }))
        applyDirtyMark(now, std::nullopt);
}

void CGlassDecoration::applyDirtyMark(std::chrono::steady_clock::time_point now, const std::optional<CRegion>& changed) {
    m_deferredResampleAt.reset();
    m_lastDirtyMark = now;
    m_heldBack.add(changed);

    const auto& config = g_pGlobalState->config;
    const bool  cached = config.windowsBackgroundCache && **config.windowsBackgroundCache;
    const auto  time   = std::chrono::steady_clock::now();
    for (auto& [_, glass] : m_monitorGlass)
        glass.stale.add(!cached || time - glass.wholeSampleAt >= WHOLE_SAMPLE_EVERY ? std::nullopt : m_heldBack.change());
    m_heldBack.clear();
    damageStale();

    // glass above that sampled while this change waited holds our old glass, and no commit says so
    if (const auto since = std::exchange(m_heldBackSince, std::nullopt))
        BackgroundDamageObserver::markGlassAbove(m_window.lock(), *since);
}

void CGlassDecoration::flushDeferredResample(std::chrono::steady_clock::time_point now) {
    std::optional<std::chrono::steady_clock::time_point> wholeDueAt, since;
    for (const auto& [_, glass] : m_monitorGlass) {
        if (!glass.wholeDueAt)
            continue;
        wholeDueAt = std::min(wholeDueAt.value_or(*glass.wholeDueAt), *glass.wholeDueAt);
        since      = std::min(since.value_or(glass.wholeSampleAt), glass.wholeSampleAt);
    }
    if (wholeDueAt && now < *wholeDueAt)
        BackgroundDamageObserver::deferResample(*wholeDueAt);
    else if (wholeDueAt) {
        // the glass above that sampled meanwhile holds this one without those changes
        m_heldBackSince = std::min(m_heldBackSince.value_or(*since), *since);
        for (auto& [_, glass] : m_monitorGlass)
            glass.wholeDueAt.reset();
        applyDirtyMark(now, std::nullopt);
        return;
    }

    if (!m_deferredResampleAt)
        return;

    if (now < *m_deferredResampleAt) {
        BackgroundDamageObserver::deferResample(*m_deferredResampleAt);
        return;
    }

    m_deferredResampleAt.reset();
    const auto changed = m_heldBack.change();
    m_heldBack.clear();
    markBackgroundDirty(changed);
}

CGlassDecoration::EResample CGlassDecoration::resampleNeeded(Render::CRenderContext& ctx, PHLMONITOR monitor, const CBox& windowBox, bool xray) const {
    const auto& config = g_pGlobalState->config;
    if (!config.windowsBackgroundCache || !**config.windowsBackgroundCache)
        return EResample::WHOLE; // kill switch off: exact pre-cache behavior, no other state consulted

    if (!monitor)
        return EResample::WHOLE;

    const auto entry = m_monitorGlass.find(monitor->m_id);
    if (entry == m_monitorGlass.end() || !entry->second.hasSample)
        return EResample::WHOLE; // first frame on this monitor: nothing to reuse yet

    const auto& glass = entry->second;

    // Per-monitor generation: covers commit/close-behind-cache invalidation as
    // well as event bumps.
    if (g_pGlobalState->getSceneGeneration(monitor) != glass.sceneGeneration)
        return EResample::WHOLE;

    if (glass.fromSnapshot != xray)
        return EResample::WHOLE; // x-ray switched on or off

    const auto window = m_window.lock();
    if (!window)
        return EResample::WHOLE;

    // Own move/resize animation, re-checked every call rather than latched
    // once: updateWindow() bumps scene generation only at the animation's
    // start (no per-tick decoration callback exists), so every later frame of
    // the same still-interpolating animation needs this live poll to keep
    // resampling.
    if (window->positionAnimation()->isBeingAnimated() || window->sizeAnimation()->isBeingAnimated())
        return EResample::WHOLE;

    // A workspace slide or fade moves the whole scene behind us without any
    // geometry change of our own.
    if (WorkspaceAnimation::anyWorkspaceAnimating(monitor))
        return EResample::WHOLE;

    const auto source = ctx.m_data.currentFB;
    if (!glass.sample || !source)
        return EResample::WHOLE;

    // Monitor/scale/DPI/HDR change: recompute the size sampleBackground()
    // would allocate this frame (never cached) and compare against the FBO's
    // actual size/format from the last real sample.
    const bool isDark                     = resolveThemeIsDark();
    const std::string preset              = resolvePresetName();
    const SResolveContext resolveContext  = {preset, isDark, config, g_pGlobalState->customPresets};
    const auto blur = GlassRenderer::blurFor(resolveContext);

    const auto required = GlassRenderer::sampleMapFor(windowBox, source->m_size, blur.downscale);

    if (glass.sample->m_size.x != required.width || glass.sample->m_size.y != required.height ||
        glass.sample->m_drmFormat != source->m_drmFormat)
        return EResample::WHOLE;

    if (!glass.stale.any())
        return EResample::NONE;

    // The rest of the sample stays: it must be what this frame's settings and place would sample.
    const bool sameSample = required == glass.map && source->m_size == monitor->m_transformedSize &&
        GlassRenderer::reachFor(resolveContext, blur, windowBox, monitor->m_scale) == glass.reach && blur.radius == glass.blurRadius;
    return !glass.stale.whole() && sameSample && areaAllowed(resolveContext, glass, xray) ? EResample::AREA : EResample::WHOLE;
}

void CGlassDecoration::renderPass(Render::CRenderContext& ctx, PHLMONITOR monitor, const float& alpha, bool xray) {
    // Belt and braces: draw() already refuses to queue a pass element for a foreign
    // render, but a caller that reaches renderPass() during one anyway must not sample
    // the foreign framebuffer into this decoration's persistent background cache.
    if (RenderGuards::isForeignRender(ctx))
        return;

    auto& shaderManager = g_pGlobalState->shaderManager;
    shaderManager.initializeIfNeeded();

    if (!shaderManager.isInitialized())
        return;

    const auto window = m_window.lock();
    if (!window)
        return;

    const auto source = ctx.m_data.currentFB;
    if (!source)
        return;

    auto optBox = WindowGeometry::computeWindowBox(window, monitor);
    if (!optBox)
        return;

    Diagnostics::recordWindowGlassDraw(monitor->m_id);

    const CBox windowBox = *optBox;

    // Every non-discarded frame needs this regardless of cache hit/miss: a
    // cache-hit frame has no sampleBackground()/blurBackground() call for it
    // to sit after, and reusing a stale value here (e.g. glassAlpha after a
    // fade, or cornerRadius after a fullscreen toggle) would silently
    // mis-render the composite even though the cached sample itself is fine.
    const bool isDark          = resolveThemeIsDark();
    const std::string preset   = resolvePresetName();
    const SResolveContext resolveContext  = {preset, isDark, g_pGlobalState->config, g_pGlobalState->customPresets};

    float monitorScale = monitor->m_scale;

    // Hyprland renders internal-fullscreen windows unrounded (dontRound), we need to
    // match, or the glass would show rounded gaps at the screen corners
    const bool fsUnrounded = Fullscreen::controller()->getFullscreenModes(window).internal == Fullscreen::FSMODE_FULLSCREEN;
    float cornerRadius  = fsUnrounded ? 0.0f : window->presentation().rounding() * monitorScale;
    float roundingPower = window->presentation().roundingPower();

    // Resolved here, not inside the cache branch below, so it stays fresh on a
    // cache-hit frame too, when neither sampleBackground() nor blendOwnContent() run.
    m_lastSelfSample = selfSampleFor(resolveContext);
    if (m_lastSelfSample > 0.0f && !g_pGlobalState->selfSampleConfigured) {
        // hyprctl eval emits no config.reloaded, and a setup without layer
        // surfaces has no other place that would notice self_sample turning on
        g_pGlobalState->selfSampleConfigured = true;
        BackgroundDamageObserver::refreshEnabled();
    }

    // The render alpha Hyprland hands decorations is activeInactive * fade.
    // Glass must follow fades (open/close, fullscreen, workspace moves) but
    // not the active/inactive dimming or opacity rules: those make the surface
    // more translucent — revealing more glass — and shouldn't wash out the
    // glass pane itself. Rebuild the fade-only alpha from its components.
    float glassAlpha = window->presentation().alpha().getTotalWithout(Desktop::View::WINDOW_ALPHA_ACTIVE);
    if (const auto workspace = window->m_workspace; workspace && !(window->m_state & Desktop::View::WINDOW_STATE_PINNED))
        glassAlpha *= workspace->m_alpha->value();

    // A fullscreen window shows no edge, like Hyprland draws it no border.
    m_lastFocusLightStrength = fsUnrounded ? 0.0f : focusLightFor(resolveContext);
    float focusLight         = 0.0f;
    if (m_lastFocusLightStrength > 0.0f) {
        const auto now = std::chrono::steady_clock::now();
        // window.active normally got here first; this catches the window's first
        // frame (and any missed change) without a fade
        const auto focus  = Desktop::focusState();
        const bool active = focus && focus->window() == window;
        if (active != m_focusLightTarget) {
            m_focusLightTarget    = active;
            m_focusLightFrom      = active ? 1.0f : 0.0f;
            m_focusLightChangedAt = {};
        }
        focusLight = m_lastFocusLightStrength * focusLightLevel(now);
        // damage, not a loop: it stops once draw() has seen the fade settle
        if (focusLightFading(now) || m_focusLightFadingAtDraw)
            damageFocusLight();
    }

    const MONITORID monitorId = monitor->m_id;
    auto&           glass     = m_monitorGlass[monitorId];

    const auto resample = resampleNeeded(ctx, monitor, windowBox, xray);
    // nullopt from here: the whole sample
    const auto plan     = resample == EResample::AREA ? planArea(glass, monitor, glass.stale.change()) : std::nullopt;

    if (resample == EResample::NONE || (plan && plan->output.empty())) {
        // what changed lies outside what this glass samples on this monitor
        glass.stale.clear();
        // Background unchanged since the last real sample — reuse it, skip
        // the most expensive GPU work (blit + blur passes) entirely.
        Diagnostics::recordWindowCacheHit(monitorId);
    } else if (plan) {
        if (plan->source.copy().subtract(ctx.m_data.damage).empty() &&
            GlassRenderer::refreshArea(ctx, glass.sample, source, windowBox, *plan, glass.reach, GlassRenderer::blurFor(resolveContext))) {
            glass.stale.clear();
            m_lastSampleAt = std::chrono::steady_clock::now();
            glass.wholeDueAt = m_lastSampleAt + WHOLE_SAMPLE_EVERY;
            BackgroundDamageObserver::deferResample(*glass.wholeDueAt);
            Diagnostics::recordWindowCacheMiss(monitorId);
            Diagnostics::recordWindowAreaResample(monitorId);
        } else {
            // not all of it is redrawn this frame: ask for it, draw the cached sample for now
            damageStale();
            Diagnostics::recordWindowDeferredResample(monitorId);
        }
    } else {
        // X-ray never samples the live frame: it holds the windows it hides.
        const auto snapshot = xray ? xraySnapshotCovering(monitor, source, windowBox) : nullptr;
        const bool covered  = xray ? static_cast<bool>(snapshot) :
                                     GlassRenderer::sampleRegionCovered(windowBox, source, ctx.m_data.damage);

        if (covered) {
            const auto blur = GlassRenderer::blurFor(resolveContext);

            GlassRenderer::sampleBackground(ctx, glass.sample, xray ? snapshot : source, windowBox, glass.map, blur.downscale);

            // Only here, on a real (non-cached) sample: blending onto a cache-hit
            // frame would double-composite our own content over an already-blurred FBO.
            if (m_lastSelfSample > 0.0f)
                GlassRenderer::blendOwnContent(ctx, glass.sample, window, monitor, windowBox,
                                               glass.map, m_lastSelfSample, cornerRadius, roundingPower);

            GlassRenderer::blurBackground(ctx, glass.sample, blur.radius, blur.iterations, source);

            glass.frost.sampleChanged();
            glass.contrast.sampleChanged();

            glass.hasSample       = true;
            glass.fromSnapshot    = xray;
            glass.sceneGeneration = g_pGlobalState->getSceneGeneration(monitor);
            glass.reach           = GlassRenderer::reachFor(resolveContext, blur, windowBox, monitorScale);
            glass.blurRadius      = blur.radius;
            glass.areaAllowed     = areaAllowed(resolveContext, glass, xray);
            glass.stale.clear();
            m_lastSampleAt        = std::chrono::steady_clock::now();
            glass.wholeSampleAt   = m_lastSampleAt;
            glass.wholeDueAt.reset();
            Diagnostics::recordWindowCacheMiss(monitorId);
        } else if (glass.hasSample && (!xray || glass.fromSnapshot)) {
            // Not enough of the padded box is damaged yet to safely re-sample
            // (would pick up stale pixels outside this frame's damage), or not
            // yet in the x-ray snapshot. Force it into next frame's damage and
            // draw the stale cache for now — a future pass scissors the draw
            // to what's actually damaged.
            if (glass.stale.any())
                glass.stale.add(std::nullopt);
            damageEntire();
            Diagnostics::recordWindowDeferredResample(monitorId);
            if (xray)
                Diagnostics::recordXrayDeferredResample(monitorId);
        } else {
            // No cache yet (or only a live one under x-ray) and not enough
            // damage to sample cleanly: nothing valid to draw this frame.
            damageEntire();
            if (xray)
                Diagnostics::recordXrayDeferredResample(monitorId);
            return;
        }
    }

    // the gain over the glass (adaptive_mode); in the default "pixel" mode nothing is measured
    const float            logicalScale = monitorScale > 0.0f ? monitorScale : 1.0f;
    const Vector2D         logicalSize(windowBox.w / logicalScale, windowBox.h / logicalScale);
    const auto             gain = glass.contrast.drive(resolveContext, monitorId, glass.sample, glass.map, source, logicalSize);
    // stops once the measure is in and the gain settled
    if (gain.needsFrame)
        damageGlassBox(window);

    // Frost: blurred further where windows lie behind, clear over the wallpaper. X-ray
    // shows no window behind the glass, and a fullscreen window has nothing behind it.
    GlassRenderer::SFrostInput frostInput;
    const float                frostSetting = (xray || fsUnrounded) ? 0.0f : frostFor(resolveContext);
    if (frostSetting > 0.0f || glass.frost.active()) {
        const float target =
            frostSetting > 0.0f ? frostSetting * Frost::amountForCoverage(Frost::coveredFraction(window, monitor, windowBox)) : 0.0f;

        // damage, not a loop: it stops once the amount settles. The sample is unchanged,
        // so no resample is owed and the cache stays valid.
        if (glass.frost.step(target, hyprlandAnimationsEnabled(), std::chrono::steady_clock::now()))
            damageFrost();

        if (glass.frost.amount() > Frost::MINIMUM_AMOUNT) {
            const float blurStrength = resolvePresetFloat(resolveContext, &SPresetValues::blurStrength, &SOverridableConfig::blurStrength);
            const int   downscale    = blurStrength >= GlassRenderer::BLUR_DOWNSCALE_THRESHOLD ? GlassRenderer::BLUR_DOWNSCALE_MAX : 1;
            // the copy is half the sample's size on top of the sample's own downscale
            const float radius = frostBlurFor(resolveContext) * 12.0f / (2.0f * downscale);

            if (glass.frost.needsBuild(glass.sample, radius)) {
                float frostRadius     = radius;
                int   frostIterations = Frost::BLUR_ITERATIONS;
                if (resolveContext.config.blurFold && **resolveContext.config.blurFold) {
                    const GlassRenderer::SFoldedBlur folded = GlassRenderer::foldBlurPasses(frostRadius, frostIterations);
                    frostRadius     = folded.radius;
                    frostIterations = folded.iterations;
                }

                if (GlassRenderer::buildFrostCopy(ctx, glass.sample, glass.frost.copy(), glass.frost.temporary(), frostRadius, frostIterations, source)) {
                    glass.frost.built(radius);
                    Diagnostics::recordFrostRebuild(monitorId);
                }
            }

            if (!glass.frost.needsBuild(glass.sample, radius))
                frostInput = {glass.frost.copy(), glass.frost.amount()};
        } else {
            glass.frost.releaseCopy();
        }
    }

    GlassRenderer::applyGlassEffect(ctx, glass.sample, source,
                                     windowBox, glassAlpha,
                                     std::array<float, 4>{cornerRadius, cornerRadius, cornerRadius, cornerRadius},
                                     roundingPower, glass.map, resolveContext, nullptr, focusLight,
                                     frostInput.copy ? &frostInput : nullptr, gain.alpha, &gain.map);
}

eDecorationType CGlassDecoration::getDecorationType() {
    return DECORATION_CUSTOM;
}

// Driven by the real position/size variables and by map/layout/rule changes,
// unlike draw(), which sees whatever geometry the caller substituted. The
// PHLWINDOW argument is ignored on purpose: a third-party replay passes its own
// handle, while our state is keyed on the owner we were constructed with.
void CGlassDecoration::updateWindow(PHLWINDOW) {
    // A plugin may replay this mid-render under substituted geometry. The render
    // context is active exactly between begin() and finishRender(). Above the
    // m_last* store, so the next real update bumps.
    if (g_pHyprRenderer->context().active())
        return;

    damageEntire();

    if (!g_pGlobalState)
        return;

    const auto ownWindow = m_window.lock();
    if (resolveEnabled() != EEnabledResolution::Enabled) {
        releaseForGlassOff(ownWindow);
        return;
    }
    if (!ownWindow)
        return;

    pruneMonitorGlass(ownWindow);

    const auto monitor = ownWindow->m_monitor.lock();
    if (!monitor)
        return;

    const auto currentPosition = ownWindow->position(Desktop::View::IGeometric::GEOMETRIC_CURRENT);
    const auto currentSize     = ownWindow->size(Desktop::View::IGeometric::GEOMETRIC_CURRENT);
    if (currentPosition == m_lastPosition && currentSize == m_lastSize)
        return;

    m_lastPosition = currentPosition;
    m_lastSize     = currentSize;

    // A workspace the monitor is not rendering changes nothing behind a glassed
    // layer; switching to it bumps on its own. Same predicate Hyprland renders
    // by: a slide or fade keeps drawing an already-invisible workspace.
    const auto workspace = ownWindow->m_workspace;
    if (workspace && !workspace->visible() && !workspace->m_forceRendering && !workspace->m_renderOffset->isBeingAnimated() &&
        !workspace->m_alpha->isBeingAnimated() && !(ownWindow->m_state & Desktop::View::WINDOW_STATE_PINNED))
        return;

    g_pGlobalState->bumpSceneGeneration(monitor);
}

void CGlassDecoration::forEachDrawnMonitor(const std::function<void(const PHLMONITOR&, const CBox&)>& callback) const {
    const auto window = m_window.lock();
    if (!window)
        return;

    const auto glassBox = WindowGeometry::computePaddedGlobalBox(window, 0.0f);
    if (!glassBox)
        return;

    for (const auto& monitor : State::monitorState()->monitors()) {
        if (!monitor || monitor->isMirror() || (window->m_monitor != monitor && !WindowGeometry::glassReaches(window, monitor)))
            continue;

        auto box = *glassBox;
        box.expand(GlassRenderer::SAMPLE_PADDING_PX / monitor->m_scale);
        callback(monitor, box.translate(-monitor->m_position).scale(monitor->m_scale).round());
    }
}

void CGlassDecoration::damageEntire() {
    // Padded so the render pass re-renders background content (wallpaper, other windows) in
    // the sampling margin too: otherwise the scissored pass leaves previous-frame content
    // there, causing noise. Only where glass is drawn: a margin spilling over the gap would
    // schedule frames on a neighbour monitor that has none.
    forEachDrawnMonitor([](const PHLMONITOR& monitor, const CBox& sampled) { monitor->addDamage(sampled); });
}

void CGlassDecoration::damageStale() {
    forEachDrawnMonitor([this](const PHLMONITOR& monitor, const CBox& sampled) {
        const auto entry = m_monitorGlass.find(monitor->m_id);
        if (entry != m_monitorGlass.end() && !entry->second.stale.any())
            return;

        // The sample reads this frame's framebuffer, which outside the damage still holds our previous
        // glass: what is damaged is never less than what it reads.
        if (entry != m_monitorGlass.end()) {
            if (const auto plan = planArea(entry->second, monitor, entry->second.stale.change())) {
                monitor->addDamage(plan->screen);
                return;
            }
            entry->second.stale.add(std::nullopt);
        }
        monitor->addDamage(sampled);
    });
}

eDecorationLayer CGlassDecoration::getDecorationLayer() {
    return DECORATION_LAYER_BOTTOM;
}

uint64_t CGlassDecoration::getDecorationFlags() {
    return DECORATION_NON_SOLID;
}

std::string CGlassDecoration::getDisplayName() {
    return "HyprGlass";
}
