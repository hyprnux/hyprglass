#include "BackgroundDamageObserver.hpp"
#include "Diagnostics.hpp"
#include "GeometryEvents.hpp"
#include "GlassDecoration.hpp"
#include "GlassLayerCompositeElement.hpp"
#include "GlassLayerPassElement.hpp"
#include "GlassLayerSurface.hpp"
#include "GlassRenderer.hpp"
#include "GlassSnapshotElement.hpp"
#include "GlassSubsurfaceCompositeElement.hpp"
#include "GlassSubsurfacePassElement.hpp"
#include "GlassSubsurfaceState.hpp"
#include "Globals.hpp"
#include "Hash.hpp"
#include "ItemHints.hpp"
#include "LayerGeometry.hpp"
#include "LoadGuard.hpp"
#include "PluginConfig.hpp"
#include "RenderGuards.hpp"
#include "SubsurfaceGeometry.hpp"
#include "WorkspaceAnimation.hpp"

#include <hyprland/src/Compositor.hpp>
#include <hyprland/src/desktop/state/FadingOutState.hpp>
#include <hyprland/src/desktop/view/window/WindowPresentation.hpp>
#include <hyprland/src/workspace/HLWorkspace.hpp>
#include <hyprland/src/desktop/view/LayerSurface.hpp>
#include <hyprland/src/state/MonitorState.hpp>
#include <hyprland/src/state/WorkspaceState.hpp>
#include <hyprland/src/desktop/view/Popup.hpp>
#include <hyprland/src/desktop/view/WLSurface.hpp>
#include <hyprland/src/helpers/time/Time.hpp>
#include <hyprland/src/managers/SessionLockManager.hpp>
#include <hyprland/src/managers/fullscreen/FullscreenController.hpp>
#include <hyprland/src/plugins/PluginAPI.hpp>
#include <hyprland/src/render/Renderer.hpp>
#include <hyprland/src/render/pass/Pass.hpp>
#include <hyprland/src/render/pass/SurfacePassElement.hpp>
#include <hyprland/src/helpers/Color.hpp>
#include <hyprland/src/config/ConfigManager.hpp>
#include <hyprland/src/config/supplementary/propRefresher/PropRefresher.hpp>
#include <hyprland/src/debug/log/Logger.hpp>
#include <hyprland/src/event/EventBus.hpp>
#include <hyprutils/utils/ScopeGuard.hpp>

#include <algorithm>
#include <cstdlib>
#include <dlfcn.h>
#include <format>
#include <optional>
#include <string_view>
#include <vector>

static void clearLayerGlassOnClose(PHLLS layerSurface) {
    if (!g_pGlobalState || !layerSurface)
        return;

    // Drop cached layer glass immediately. Otherwise the previous glass output
    // can remain in the damage history while Hyprland switches to its close
    // snapshot path, showing stale/black pixels for a frame.
    std::erase_if(g_pGlobalState->layerSurfaces, [&](const auto& pair) {
        return pair.first.layer == layerSurface.get() || pair.second->getLayerSurface() == layerSurface;
    });

    if (auto monitor = layerSurface->m_monitor.lock())
        g_pHyprRenderer->damageMonitor(monitor);
}

static void onMonitorGone(PHLMONITOR monitor) {
    if (!g_pGlobalState || !monitor)
        return;

    // The monitor is gone, so its framebuffers can never be reused: drop them
    // instead of keeping dead entries around indefinitely.
    g_pGlobalState->sharedTempFramebuffers.erase(monitor->m_id);
    g_pGlobalState->backgroundSnapshots.erase(monitor->m_id);
    for (const auto& decoration : g_pGlobalState->decorations) {
        if (auto* deco = decoration.get())
            deco->forgetMonitor(monitor->m_id);
    }
}

// A transform, scale or mode change on a live monitor leaves boxes that read as unchanged
// while the pixels behind them are not: no per-window event reports it, so every cached
// sample (windows, layers, items) is stale and the x-ray snapshot no longer matches.
static void onMonitorLayoutChanged() {
    if (!g_pGlobalState)
        return;

    for (const auto& monitor : State::monitorState()->monitors()) {
        if (!monitor)
            continue;

        g_pGlobalState->bumpSceneGeneration(monitor);
        if (const auto snapshot = g_pGlobalState->backgroundSnapshots.find(monitor->m_id); snapshot != g_pGlobalState->backgroundSnapshots.end())
            snapshot->second.valid = CRegion{};
    }
}

// A closing window is drawn from a snapshot with no decoration draw(), so it drops out of the
// fingerprint once and nothing else changes while it fades or when it is gone. Folding the
// fade-outs makes every fade step and their removal a change; with none, nothing is folded.
static void foldFadeouts(const PHLMONITOR& monitor, size_t& hash) {
    for (const auto& fadeout : Desktop::fadingOutState()->fadeouts()) {
        if (!fadeout || fadeout->monitor() != monitor)
            continue;

        const auto box = fadeout->renderBox();
        Hash::hashCombine(hash, fadeout.get(), fadeout->alpha(), box.x, box.y, box.w, box.h);
    }
}

// Layers under the windows are in every sample. Hyprland also moves, fades and restacks them
// itself, with no commit: folding them into the fingerprint makes each such step a change.
static void foldLayersBelowWindows(const PHLMONITOR& monitor, size_t& hash) {
    for (const size_t level : {0, 1}) { // zwlr_layer_shell_v1 background and bottom
        for (const auto& ref : monitor->m_layerSurfaceLayers[level]) {
            const auto layer = ref.lock();
            if (!layer || !layer->mapped())
                continue;

            Hash::hashCombine(hash, layer.get(), level, layer->positionAnimation()->value(), layer->sizeAnimation()->value(),
                              layer->alpha().getTotal());
        }
    }
}

static void onNewWindow(PHLWINDOW window) {
    if (std::ranges::any_of(window->presentation().decorations(),
                            [](const auto& decoration) { return decoration->getDisplayName() == "HyprGlass"; }))
        return;

    auto decoration = makeShared<CGlassDecoration>(window);
    g_pGlobalState->decorations.emplace_back(decoration);
    decoration->m_self = decoration;
    HyprlandAPI::addWindowDecoration(PHANDLE, window, std::move(decoration));
}

static void onCloseWindow(PHLWINDOW window) {
    std::erase_if(g_pGlobalState->decorations, [&window](const auto& decoration) {
        auto* deco = decoration.get();
        return !deco || deco->getOwner() == window;
    });
}

CGlassDecoration* glassDecorationFor(const PHLWINDOW& window) {
    for (const auto& decoration : g_pGlobalState->decorations) {
        auto* deco = decoration.get();
        if (deco && deco->ownsWindow(window))
            return deco;
    }
    return nullptr;
}

// Hyprland skips window decorations when internal fullscreen mode is
// FSMODE_FULLSCREEN, queue the glass pass from RENDER_PRE_WINDOW to avoid double-queue.
// The caller has already gated on the real monitor pass and locked both handles.
static void drawGlassForFullscreenWindow(Render::CRenderContext& ctx, const PHLWINDOW& window, const PHLMONITOR& monitor) {
    // decorations render normally, draw() already ran
    if (Fullscreen::controller()->getFullscreenModes(window).internal != Fullscreen::FSMODE_FULLSCREEN)
        return;

    // solitary frames render no background to sample
    if (monitor->m_solitaryClient.lock() == window)
        return;

    if (auto* deco = glassDecorationFor(window))
        deco->draw(ctx, monitor, 1.f, window->presentation().renderPresentation(dynamicPointerCast<Workspace::CWorkspacePresentable>(window->m_workspace))); // alpha unused, recomputed in renderPass
}

// Hyprland draws X11 override-redirect and no-border windows (menus, tooltips, splash) without
// decorations, yet they still fade in and out over glass, so draw() never folds them into the
// render-order fingerprint. Fullscreen ones are folded by drawGlassForFullscreenWindow().
static void foldUndecoratedWindow(Render::CRenderContext& ctx, const PHLWINDOW& window, const PHLMONITOR& monitor) {
    if (!window->backend().traits().suggestsNoBorder ||
        Fullscreen::controller()->getFullscreenModes(window).internal == Fullscreen::FSMODE_FULLSCREEN)
        return;

    if (auto* deco = glassDecorationFor(window)) {
        const auto presentation = window->presentation().renderPresentation(dynamicPointerCast<Workspace::CWorkspacePresentable>(window->m_workspace));
        deco->foldRenderFingerprint(ctx, monitor, presentation.alpha * presentation.fadeAlpha);
    }
}

// ── Duplicate window copies ──────────────────────────────────────────────────

// Mirrors renderWorkspaceWindowsFullscreen(): a floating window allowed over
// fullscreen is rendered once below the fullscreen window and once above it.
// True only for the first of those two copies, false whenever anything is
// unclear — a wrong true drops a window for a frame.
// Caller established: real monitor pass, not a snapshot, and !isFullscreen(window).
// The fullscreen-window lookup gates the clauses that walk state
// (isFadingOutUnderFullscreen, shouldRenderOverFullscreen, shouldRenderWindow),
// so an ordinary window render pays member loads and that one lookup.
static bool isRedundantCopy(const PHLWINDOW& window, const PHLMONITOR& monitor) {
    const auto& dedupe = g_pGlobalState->dedupe;

    // the "and floating ones too" loop, below the fullscreen window
    if (!window->isFloating())
        return false;

    // pinned windows get a third render after the workspace passes, and nothing
    // in the render stages tells it apart from these two
    if ((window->m_state & Desktop::View::WINDOW_STATE_PINNED))
        return false;

    // the "then render windows over fullscreen" loop must redraw it
    if (!window->mapped())
        return false;

    // this must be the copy below the fullscreen window, which is rendered
    // between the two loops
    if (dedupe.sawFullscreen)
        return false;
    if (std::ranges::find(dedupe.dropped, window.get()) != dedupe.dropped.end())
        return false;

    const auto workspace = window->m_workspace;

    // the fullscreen render path runs for this workspace
    if (!workspace || workspace->m_monitor != monitor)
        return false;
    if (workspace != monitor->m_activeWorkspace && workspace != monitor->m_activeSpecialWorkspace)
        return false;

    // the loop between the two must find its fullscreen window, or it bails out
    // before the second one and this copy is the only one of the frame
    const auto fullscreenWindow = Fullscreen::controller()->getFullscreenWindow(workspace);
    if (!fullscreenWindow || fullscreenWindow->m_workspace != workspace || !Fullscreen::controller()->isFullscreen(fullscreenWindow))
        return false;

    if (window->m_monitor == workspace->m_monitor && (workspace->type() == Workspace::eWorkspaceType::SPECIAL) != window->onSpecialWorkspace())
        return false;
    if (workspace->type() == Workspace::eWorkspaceType::SPECIAL && (window->m_monitor != workspace->m_monitor || WorkspaceAnimation::visibleSpecialWorkspaces(workspace) > 0))
        return false;

    if (window->isFadingOutUnderFullscreen() || !window->shouldRenderOverFullscreen())
        return false;

    // the pre-filter both loops share
    if (window->presentation().alphaValue(Desktop::View::WINDOW_ALPHA_FADE) * window->presentation().alphaValue(Desktop::View::WINDOW_ALPHA_FULLSCREEN) == 0.f)
        return false;

    return g_pHyprRenderer->shouldRenderWindow(window, monitor);
}

static void beginWindowRender(Render::CRenderContext& ctx) {
    // Before any early return: snapshots and foreign renders queue their glass
    // into the pass they render, and before the dedupe redirect below.
    g_pGlobalState->dedupe.windowPass = &g_pHyprRenderer->currentPass(ctx);

    // the real monitor pass only: overview/screencopy framebuffers and snapshots
    // render the window once and have no scene behind to sample
    if (ctx.m_data.projectionType != Render::RPT_MONITOR || ctx.m_renderingSnapshot)
        return;

    const auto window  = ctx.m_data.currentWindow.lock();
    const auto monitor = ctx.m_data.pMonitor.lock();
    if (!window || !monitor)
        return;

    // overview/thumbnail plugins render this window standalone into their own
    // framebuffer — a foreign replay must not touch dedupe bookkeeping either,
    // not just skip glass.
    if (RenderGuards::isForeignRender(ctx))
        return;

    auto& dedupe = g_pGlobalState->dedupe;

    // the flag only goes up and nothing after it is a candidate, so the
    // fullscreen lookup stops once the fullscreen window has been rendered
    if (!dedupe.sawFullscreen) {
        if (Fullscreen::controller()->isFullscreen(window))
            dedupe.sawFullscreen = true;
        // renderWindow queues its surfaces, shadow and border through
        // addPassElement, so redirecting the pass for its duration drops that
        // whole copy, popups included. Our own glass is skipped in queueGlassPass.
        else if (!dedupe.guard && isRedundantCopy(window, monitor)) {
            dedupe.sink.clear();
            dedupe.guard = g_pHyprRenderer->redirectPass(ctx, &dedupe.sink);
            dedupe.dropped.push_back(window.get());
        }
    }

    foldUndecoratedWindow(ctx, window, monitor);
    drawGlassForFullscreenWindow(ctx, window, monitor);
}

static void endWindowRender() {
    auto& dedupe = g_pGlobalState->dedupe;
    dedupe.windowPass = nullptr;
    if (!dedupe.guard)
        return;

    dedupe.guard.reset();
    dedupe.sink.clear();
}

static void onRenderStage(const Event::SRenderStageEvent event) {
    if (!g_pGlobalState)
        return;

    switch (event.stage) {
        case RENDER_BEGIN:
            // one serial per monitor frame, including the solitary fast path
            // which emits no RENDER_PRE_WINDOWS
            ++g_pGlobalState->frameSerial;
            g_pGlobalState->dedupe.reset();
            if (const auto monitor = event.monitor)
                Diagnostics::recordFrame(monitor->m_id);
            // Subsurface item glass has no per-surface destroy signal to hang
            // an eager erase off (unlike layers/windows), so dead entries are
            // swept here instead — once per monitor frame, far cheaper than
            // the CRenderPass::add hook this state is populated from.
            std::erase_if(g_pGlobalState->subsurfaceGlass, [](const auto& pair) { return pair.first.expired(); });
            // same for a closed popup's glass: layer.closed covers only the layer
            std::erase_if(g_pGlobalState->layerSurfaces, [](const auto& pair) { return pair.first.popup && !pair.second->popup(); });
            if (event.context)
                beginXraySnapshotFrame(event.context->get());
            break;
        case RENDER_PRE_WINDOWS:
            g_pGlobalState->dedupe.resetEpoch();
            if (event.context)
                queueXraySnapshot(event.context->get());
            break;
        case RENDER_PRE_WINDOW:
            if (event.context)
                beginWindowRender(event.context->get());
            break;
        case RENDER_POST_WINDOW: endWindowRender(); break;
        // defensive: both stages are past the last renderWindow of the frame, so
        // a leaked guard is released and the sink drops its buffer references
        case RENDER_POST_WINDOWS:
            g_pGlobalState->dedupe.resetEpoch();
            if (event.monitor && event.context && !RenderGuards::isForeignRender(event.context->get()))
                g_pGlobalState->renderFingerprints[event.monitor->m_id].sceneDrawn = true;
            break;
        case RENDER_POST: g_pGlobalState->dedupe.reset(); break;
        default: break;
    }
}

// ── Layer surface support ────────────────────────────────────────────────────

static bool shouldGlassLayer(PHLLS layerSurface) {
    if (!layerSurface)
        return false;

    const auto& ns = layerSurface->m_namespace;

    // Exclusion takes priority
    if (g_pGlobalState->layerNamespaceExclude.contains(ns))
        return false;

    const auto& include = g_pGlobalState->layerNamespaceFilter;
    if (include.empty() || include.contains(LAYER_NAMESPACE_WILDCARD))
        return true;

    return include.contains(ns);
}

// hg.layer(ns, { popups = { enabled } }), else layers.popups.enabled.
static bool popupGlassEnabled(const PHLLS& layerSurface) {
    if (!layerSurface)
        return false;

    const auto& settings = g_pGlobalState->layerNamespaceSettings;
    if (const auto it = settings.find(layerSurface->m_namespace); it != settings.end() && it->second.popups.enabled)
        return *it->second.popups.enabled;

    const auto& enabled = g_pGlobalState->config.layersPopups.enabled;
    return enabled && **enabled;
}

// Lazy state of a layer, or of one of its popups, replacing a stale entry whose weak
// ref died (a new object allocated at the same address).
static std::shared_ptr<CGlassLayerSurface> layerGlassState(const PHLLS& layerSurface, const SP<Desktop::View::CPopup>& popup = nullptr) {
    auto&                              layerStates = g_pGlobalState->layerSurfaces;
    const SGlobalState::SLayerGlassKey key{layerSurface.get(), popup.get()};

    auto it = layerStates.find(key);
    if (it == layerStates.end())
        it = layerStates.emplace(key, std::make_shared<CGlassLayerSurface>(layerSurface, popup)).first;
    else if (!it->second->getLayerSurface() || (popup && !it->second->popup()))
        it->second = std::make_shared<CGlassLayerSurface>(layerSurface, popup);
    return it->second;
}

// Makes shouldBlur(PHLLS) return false for one renderLayer() call by mutating the
// surface state it reads; restored before any deferred pass element runs.
struct SLayerBlurSuppression {
    SP<Desktop::View::CWLSurface> surface;
    bool                          mutatedRegion    = false;
    bool                          mutatedHasEffect = false;
    CRegion                       savedRegion;

    explicit SLayerBlurSuppression(SP<Desktop::View::CWLSurface> wlSurface) : surface(std::move(wlSurface)) {
        if (!surface)
            return;
        if (surface->m_hasBackgroundEffect) {
            savedRegion = surface->m_blurRegion;
            surface->m_blurRegion.clear();
            mutatedRegion = true;
        } else {
            surface->m_hasBackgroundEffect = true;
            mutatedHasEffect               = true;
        }
    }

    ~SLayerBlurSuppression() {
        if (!surface)
            return;
        if (mutatedRegion)
            surface->m_blurRegion = savedRegion;
        if (mutatedHasEffect)
            surface->m_hasBackgroundEffect = false;
    }
};

// Both consumers of the surface observer in one place: layers when they are
// enabled, windows when any tier configures self_sample. Walks every preset, so
// it belongs only where the config can actually have changed.
static void refreshSurfaceObserver() {
    if (!g_pGlobalState)
        return;

    g_pGlobalState->selfSampleConfigured = anySelfSampleConfigured(g_pGlobalState->config, g_pGlobalState->customPresets);
    BackgroundDamageObserver::refreshEnabled();
}

using renderLayerFn = void (*)(Render::IHyprRenderer*, Render::CRenderContext&, PHLLS, PHLMONITOR, const Time::steady_tp&, bool, bool, bool);

// Mirrors renderLayer()'s abovelock early-out: while locked, every layer is
// offered twice per frame (workspace pass, then the lockscreen pass) and
// Hyprland draws it in only one of them. Glass queued for the other has no
// surface over it: region-mode glass would then paint over the lock screen.
static bool layerSkippedForLock(const PHLLS& layerSurface, bool lockscreen) {
    if (!layerSurface)
        return true;

    const bool aboveLock = layerSurface->m_ruleApplicator->aboveLock().valueOrDefault();
    if (lockscreen)
        return !aboveLock;

    return aboveLock && g_pSessionLockManager && g_pSessionLockManager->isSessionLocked();
}

// Frees the contour fields of layers no longer drawn with contour, or every field with
// `everything`.
static void releaseContourFields(bool everything) {
    if (!g_pGlobalState)
        return;

    const auto& config = g_pGlobalState->config;
    const bool  layersOn = config.layersEnabled && **config.layersEnabled;
    for (const auto& [raw, state] : g_pGlobalState->layerSurfaces) {
        if (!state || !state->holdsContour())
            continue;

        const auto layerSurface = state->getLayerSurface();
        const bool popupsOff    = state->target() == CGlassLayerSurface::ETarget::POPUP && !popupGlassEnabled(layerSurface);
        const bool stale        = everything || !layersOn || !layerSurface || !shouldGlassLayer(layerSurface) || popupsOff ||
                                  state->resolveMaskSource() != CGlassLayerSurface::EMaskSource::CONTOUR;
        if (stale)
            state->releaseContour();
    }
}

static void hkRenderLayer(Render::IHyprRenderer* thisptr, Render::CRenderContext& ctx, PHLLS layerSurface,
                           PHLMONITOR monitor, const Time::steady_tp& now, bool popups, bool lockscreen, bool workspaceScene) {
    const auto& config = g_pGlobalState->config;

    // layers:enabled can flip without a config reload (hyprctl eval), so follow it
    // here too; this is a no-op once the observer is in the requested state.
    // self_sample is followed from the window path, which resolves it anyway.
    BackgroundDamageObserver::refreshEnabled();

    // Hyprland renders closing layers from snapshots. Do not inject the glass
    // pipeline while that snapshot is being captured: the snapshot framebuffer
    // starts transparent/black, so sampling it as a background can bake a black
    // rectangle into the fade-out snapshot.
    if (ctx.m_renderingSnapshot) {
        ((renderLayerFn)g_pGlobalState->renderLayerHook->m_original)(thisptr, ctx, layerSurface, monitor, now, popups, lockscreen, workspaceScene);
        return;
    }

    // Leave a foreign render entirely alone: no cache creation, no generation bump,
    // no layer registration. Its framebuffer holds content the real frame must not
    // inherit, and its geometry is not the one our caches are keyed on.
    if (RenderGuards::isForeignRender(ctx)) {
        ((renderLayerFn)g_pGlobalState->renderLayerHook->m_original)(thisptr, ctx, layerSurface, monitor, now, popups, lockscreen, workspaceScene);
        return;
    }

    if (layerSkippedForLock(layerSurface, lockscreen)) {
        ((renderLayerFn)g_pGlobalState->renderLayerHook->m_original)(thisptr, ctx, layerSurface, monitor, now, popups, lockscreen, workspaceScene);
        return;
    }

    // Prune dead layer surfaces whose weak_ptr has expired (layer was destroyed
    // but never got a replacement at the same raw pointer address)
    std::erase_if(g_pGlobalState->layerSurfaces, [](const auto& pair) {
        return !pair.second->getLayerSurface();
    });

    // layers:enabled can be turned off by hyprctl eval without a config reload: the fields go with it
    if (g_pGlobalState->contourScratch.users > 0 && !(config.layersEnabled && **config.layersEnabled))
        releaseContourFields(true);

    const bool layerGlassed = config.layersEnabled && **config.layersEnabled && shouldGlassLayer(layerSurface);

    // Popups pass: while the scope is open, hkRenderPassAdd glasses each popup Hyprland
    // queues for this layer. A workspace scene picks its popups differently (shouldRenderPopup()).
    if (popups) {
        const bool wanted = layerGlassed && !workspaceScene && g_pGlobalState->renderPassAddHook && layerSurface->mapped() &&
                            popupGlassEnabled(layerSurface);
        std::vector<Desktop::View::CPopup*> drawn;
        if (wanted) {
            g_pGlobalState->popupScope = SGlobalState::SPopupGlassScope{
                .layer = layerSurface, .manageBlur = config.layersManageBlur && **config.layersManageBlur, .drawn = {}};
            Hyprutils::Utils::CScopeGuard closeScope([&drawn] {
                if (g_pGlobalState->popupScope)
                    drawn = std::move(g_pGlobalState->popupScope->drawn);
                g_pGlobalState->popupScope.reset();
            });
            ((renderLayerFn)g_pGlobalState->renderLayerHook->m_original)(thisptr, ctx, layerSurface, monitor, now, popups, lockscreen, workspaceScene);
        } else {
            ((renderLayerFn)g_pGlobalState->renderLayerHook->m_original)(thisptr, ctx, layerSurface, monitor, now, popups, lockscreen, workspaceScene);
        }

        // frees the sample framebuffers of popups no longer glassed; the destructor damages where their glass was
        std::erase_if(g_pGlobalState->layerSurfaces, [&](const auto& pair) {
            return pair.first.layer == layerSurface.get() && pair.first.popup && std::ranges::find(drawn, pair.first.popup) == drawn.end();
        });
        return;
    }

    if (layerGlassed) {
        const auto state = layerGlassState(layerSurface);

        if (!layerSurface->mapped()) {
            state->releaseContour();
            ((renderLayerFn)g_pGlobalState->renderLayerHook->m_original)(thisptr, ctx, layerSurface, monitor, now, popups, lockscreen, workspaceScene);
            return;
        }

        float alpha = layerSurface->alpha().getTotal();
        if (alpha < 0.001f) {
            ((renderLayerFn)g_pGlobalState->renderLayerHook->m_original)(thisptr, ctx, layerSurface, monitor, now, popups, lockscreen, workspaceScene);
            return;
        }

        // nothing to glass this frame (region mode without a bound region, or an
        // explicit empty region): render as Hyprland normally would
        const auto maskSource = state->resolveMaskSource();
        // a layer that was drawn with contour and no longer is gives its field back
        if (maskSource != CGlassLayerSurface::EMaskSource::CONTOUR)
            state->releaseContour();
        if (maskSource == CGlassLayerSurface::EMaskSource::NONE) {
            ((renderLayerFn)g_pGlobalState->renderLayerHook->m_original)(thisptr, ctx, layerSurface, monitor, now, popups, lockscreen, workspaceScene);
            return;
        }

        // Requested here, while the pass is built: a pre-surface element that
        // simplify() discards still keeps the snapshot alive.
        const bool xray = state->resolveXray();
        if (xray)
            requestXraySnapshot(monitor);

        // Pre-surface: sample+blur background, redirect currentFB → temp FBO
        CGlassLayerPassElement::SGlassLayerPassData preData{state, alpha, xray};
        g_pHyprRenderer->currentPass(ctx).add(makeUnique<CGlassLayerPassElement>(preData));

        const bool manageBlur = config.layersManageBlur && **config.layersManageBlur;
        std::optional<SLayerBlurSuppression> blurSuppression;
        if (manageBlur) {
            if (auto wlSurface = layerSurface->wlSurface())
                blurSuppression.emplace(wlSurface);
        }

        // Original renderLayer: surface renders into the redirected temp FBO.
        // The suppression must wrap only this call: shouldBlur() runs inside it,
        // and the composite element must later see the real protocol state.
        ((renderLayerFn)g_pGlobalState->renderLayerHook->m_original)(thisptr, ctx, layerSurface, monitor, now, popups, lockscreen, workspaceScene);
        blurSuppression.reset();

        // Post-surface: restore currentFB, apply glass masked by temp FBO alpha, blit surface
        CGlassLayerCompositeElement::SGlassLayerCompositeData postData{state, alpha, maskSource};
        g_pHyprRenderer->currentPass(ctx).add(makeUnique<CGlassLayerCompositeElement>(postData));

        state->damageIfMoved();
        return;
    }

    // Call the original renderLayer
    ((renderLayerFn)g_pGlobalState->renderLayerHook->m_original)(thisptr, ctx, layerSurface, monitor, now, popups, lockscreen, workspaceScene);
}

// ── Subsurface item glass support ────────────────────────────────────────────
//
// A glass "item" (toolbar capsule, round button, ...) is a wl_subsurface of an
// app window that declares ext-background-effect-v1 on itself. Unlike layer
// glass (hooked at CHyprRenderer::renderLayer, one call per whole layer
// surface) an item is just one more CSurfacePassElement in a window's own
// surface tree (Renderer.cpp's breadthfirst walk over
// pWindow->wlSurface()->resource()), so the natural interception point is one
// level lower: Render::CRenderPass::add(UP<IPassElement>&&), which every pass
// element — surfaces, borders, shadows, our own layer elements — funnels
// through on its way into the pass.

using renderPassAddFn = void (*)(Render::CRenderPass*, UP<IPassElement>&&);

static void callOriginalRenderPassAdd(Render::CRenderPass* pass, UP<IPassElement>&& el) {
    ((renderPassAddFn)g_pGlobalState->renderPassAddHook->m_original)(pass, std::move(el));
}

// Same enable/disable resolution as the window's own glass (tags, global
// enabled, opaque-skip, ...) plus the subsurfaces:enabled kill switch — see
// CGlassDecoration::isGlassEnabled().
static bool subsurfaceGlassEnabledForWindow(const PHLWINDOW& window) {
    const auto& config = g_pGlobalState->config;
    if (!(config.subsurfacesEnabled && **config.subsurfacesEnabled))
        return false;
    if (!window)
        return false;

    auto* deco = glassDecorationFor(window);
    return deco && deco->isGlassEnabled();
}

// One popup element of the layer whose popups call hkRenderLayer has open: glass
// before it and the composite after it, as an item gets. Hyprland's own blur is
// dropped from this element only (manage_blur): it would paint an opaque
// backdrop into the temp FBO and hide the glass.
static void bracketLayerPopup(Render::CRenderPass* pass, UP<IPassElement>&& el) {
    auto& scope = *g_pGlobalState->popupScope;
    auto& data  = static_cast<CSurfacePassElement*>(el.get())->m_data;
    // manage_blur off keeps Hyprland's blur, which covers the glass anyway. A
    // popup's blur is always live and reads currentFB, so inside the redirect
    // it would blur the empty temp FBO: the popup is left to Hyprland.
    if (!scope.manageBlur && data.blur) {
        callOriginalRenderPassAdd(pass, std::move(el));
        return;
    }

    const auto  monitor   = data.pMonitor.lock();
    const auto  wlSurface = data.surface ? Desktop::View::CWLSurface::fromResource(data.surface) : nullptr;
    const auto  view      = wlSurface ? wlSurface->view() : nullptr;
    const auto  popup     = view ? Desktop::View::CPopup::fromView(view) : nullptr;
    const float alpha     = std::clamp(data.alpha * data.fadeAlpha, 0.0f, 1.0f);
    if (!monitor || !popup || alpha < 0.001f) {
        callOriginalRenderPassAdd(pass, std::move(el));
        return;
    }

    const auto state = layerGlassState(scope.layer, popup);
    scope.drawn.push_back(popup.get());

    const auto maskSource = state->resolveMaskSource();
    if (maskSource != CGlassLayerSurface::EMaskSource::CONTOUR)
        state->releaseContour();
    if (maskSource == CGlassLayerSurface::EMaskSource::NONE) {
        callOriginalRenderPassAdd(pass, std::move(el));
        return;
    }

    // Requested here, while the pass is built, as for a layer.
    const bool xray = state->resolveXray();
    if (xray)
        requestXraySnapshot(monitor);

    callOriginalRenderPassAdd(pass, makeUnique<CGlassLayerPassElement>(CGlassLayerPassElement::SGlassLayerPassData{state, alpha, xray}));

    if (scope.manageBlur) {
        data.blur           = false;
        data.discardMode    = static_cast<uint8_t>(data.discardMode & ~DISCARD_ALPHA);
        data.discardOpacity = 0.0f;
    }
    callOriginalRenderPassAdd(pass, std::move(el));

    callOriginalRenderPassAdd(pass, makeUnique<CGlassLayerCompositeElement>(CGlassLayerCompositeElement::SGlassLayerCompositeData{state, alpha, maskSource}));

    state->damageIfMoved();
}

static void hkRenderPassAdd(Render::CRenderPass* pass, UP<IPassElement>&& el) {
    // Hot path: every pass element of every kind (windows, layers, popups,
    // rects, cursors, snapshots...), on every monitor, every frame, funnels
    // through here — whether or not item glass is used anywhere. The
    // non-matching fast path must stay a couple of cheap branches, not a
    // cast chain or a fromResource/map lookup. Cheapest first: a plain enum
    // compare, before anything that calls into other systems.
    if (!el || el->type() != EK_SURFACE) {
        callOriginalRenderPassAdd(pass, std::move(el));
        return;
    }

    // Open only inside hkRenderLayer's popups call for a glassed layer, which did the
    // snapshot, foreign-render and lock checks. Same cast as below.
    if (const auto& scope = g_pGlobalState->popupScope) {
        const auto& data = static_cast<CSurfacePassElement*>(el.get())->m_data;
        if (data.popup && data.pLS == scope->layer) {
            bracketLayerPopup(pass, std::move(el));
            return;
        }
    }

    // Feature off (never enabled, or turned off this session): skip every
    // further check below, including the per-window glassDecorationFor()
    // lookup and any per-surface state map access — no item was ever
    // registered, so there is nothing further to look up.
    const auto& config = g_pGlobalState->config;
    if (!(config.subsurfacesEnabled && **config.subsurfacesEnabled)) {
        callOriginalRenderPassAdd(pass, std::move(el));
        return;
    }

    // Snapshots (closing-window/layer fade captures) start transparent/black —
    // sampling one as a background would bake that into the snapshot, same
    // reasoning as hkRenderLayer. A foreign render (overview/screencopy replay,
    // or one with its own render modifier already set) must not create or
    // touch any of our per-surface state either. The hook gets no ctx, but the
    // renderer's context is the only one, snapshots included.
    if (RenderGuards::shouldSkipGlass(g_pHyprRenderer->context())) {
        callOriginalRenderPassAdd(pass, std::move(el));
        return;
    }

    // CSurfacePassElement is the only IPassElement whose type() returns
    // EK_SURFACE (checked above), so this cast can't fail.
    auto*       surfaceEl = static_cast<CSurfacePassElement*>(el.get());
    const auto& data      = surfaceEl->m_data;
    const auto  monitor   = data.pMonitor.lock();

    // Only a window's own non-main, non-popup child surfaces are candidates —
    // the window's main surface is the window itself (glassed by
    // CGlassDecoration already), and popups (menus, tooltips) are not items.
    if (data.mainSurface || data.popup || !data.pWindow || !data.surface || !monitor ||
        !subsurfaceGlassEnabledForWindow(data.pWindow)) {
        callOriginalRenderPassAdd(pass, std::move(el));
        return;
    }

    const auto wlSurface = Desktop::View::CWLSurface::fromResource(data.surface);
    if (!wlSurface || !wlSurface->m_hasBackgroundEffect || wlSurface->m_blurRegion.empty()) {
        // No longer eligible (effect object gone, or region cleared): drop any
        // existing state instead of leaving it to outlive the surface itself.
        g_pGlobalState->subsurfaceGlass.erase(WP<CWLSurfaceResource>(data.surface));
        callOriginalRenderPassAdd(pass, std::move(el));
        return;
    }

    // getTexBox() is exactly the box IPassElement::boundingBox() expects
    // (monitor-local logical, see SurfacePassElement.cpp) — capture it now,
    // before el's ownership moves into the pass below, and derive every other
    // coordinate family from it (see SubsurfaceGeometry.hpp).
    const CBox itemLogicalBox = surfaceEl->getTexBox();
    const auto pixelBox       = SubsurfaceGeometry::toPixelBox(itemLogicalBox, monitor);
    if (!pixelBox) {
        callOriginalRenderPassAdd(pass, std::move(el));
        return;
    }

    CRegion region = SubsurfaceGeometry::transformedItemBlurRegion(data.surface, *pixelBox, monitor);
    if (region.empty()) {
        // A background effect was declared but nothing is left to glass this
        // frame (e.g. an explicit empty region, or clipped fully outside the
        // subsurface's own committed size) — render the item exactly as
        // Hyprland would, and drop any existing state rather than let it
        // outlive the region that produced it.
        g_pGlobalState->subsurfaceGlass.erase(WP<CWLSurfaceResource>(data.surface));
        callOriginalRenderPassAdd(pass, std::move(el));
        return;
    }

    // Lazy per-surface state, keyed by a weak ref (see Globals.hpp) — pruned
    // once per monitor frame in onRenderStage(RENDER_BEGIN), not here: this
    // hook fires for every pass element in the frame and can't afford a map
    // sweep on each call.
    auto&                   states = g_pGlobalState->subsurfaceGlass;
    WP<CWLSurfaceResource>  key    = data.surface;
    auto                    it     = states.find(key);
    if (it == states.end())
        it = states.emplace(key, std::make_shared<CGlassSubsurfaceState>(key, data.pWindow)).first;

    const float alpha = std::clamp(data.alpha * data.fadeAlpha, 0.0f, 1.0f);

    // Pre-surface: sample+blur background, redirect currentFB → temp FBO.
    CGlassSubsurfacePassElement::SData preData{it->second, itemLogicalBox, *pixelBox, data.pMonitor, alpha};
    callOriginalRenderPassAdd(pass, makeUnique<CGlassSubsurfacePassElement>(preData));

    // The surface element itself: Hyprland's own draw() call renders it into
    // the temp FBO the pre-surface element just redirected currentFB to.
    callOriginalRenderPassAdd(pass, std::move(el));

    // Post-surface: restore currentFB, composite glass masked by the protocol
    // region with the item's own foreground (from the temp FBO) on top.
    CGlassSubsurfaceCompositeElement::SData postData{it->second, itemLogicalBox, *pixelBox, std::move(region), data.pMonitor, alpha};
    callOriginalRenderPassAdd(pass, makeUnique<CGlassSubsurfaceCompositeElement>(postData));
}

// Only warn about the missing CRenderPass::add hook once config is actually
// loaded and a feature that needs it is turned on — called after every config
// reload so a user who enables subsurfaces or popups later still gets told.
static void notifyRenderPassAddHookFailure() {
    if (!g_pGlobalState || g_pGlobalState->renderPassAddHook || g_pGlobalState->renderPassAddHookFailureNotified)
        return;

    const auto& config      = g_pGlobalState->config;
    const bool  subsurfaces = config.subsurfacesEnabled && **config.subsurfacesEnabled;
    const bool  popups      = anyPopupGlassConfigured(config, g_pGlobalState->layerNamespaceSettings);
    if (!subsurfaces && !popups)
        return;

    const std::string_view disabled = subsurfaces && popups ? "subsurface item glass and layer popup glass disabled" :
        subsurfaces                                         ? "subsurface item glass disabled" :
                                                              "layer popup glass disabled";
    const std::string_view reason   = g_pGlobalState->renderPassAddSymbolFound ? "symbol found, hook failed — possibly already hooked by another plugin" :
                                                                                 "symbol not found";

    g_pGlobalState->renderPassAddHookFailureNotified = true;
    HyprlandAPI::addNotificationV2(PHANDLE, {
        {"text", std::format("[hyprglass] Could not hook CRenderPass::add ({}) — {}", reason, disabled)},
        {"time", (uint64_t)5000},
        {"color", CHyprColor{1.0, 0.8, 0.2, 1.0}},
    });
}

// Window glass samples a background Hyprland only composites while the shadow
// decoration is in the render pipeline: without it, it reads stale or black content.
static void ensureShadowsForWindowGlass() {
    if (!g_pGlobalState)
        return;

    const auto& config = g_pGlobalState->config;
    // enabled = 0 with hyprglass_enabled tags is a whitelist: it still needs shadows
    const bool windowGlassInUse = (config.enabled && **config.enabled) ||
        std::ranges::any_of(g_pGlobalState->decorations, [](const auto& decoration) {
            auto* glassDecoration = decoration.get();
            return glassDecoration && glassDecoration->isGlassEnabled();
        });
    if (!windowGlassInUse)
        return;

    const auto shadowEnabled = Config::mgr()->getConfigValue("decoration:shadow:enabled");
    if (!shadowEnabled.dataptr || !shadowEnabled.type)
        return;

    if (*shadowEnabled.type != typeid(Config::BOOL))
        return;

    // Set the value the way hl.config() does at runtime. hyprctl eval would do
    // the same but also clears the list hyprctl configerrors shows.
    auto* const shadow = *reinterpret_cast<Config::BOOL* const*>(shadowEnabled.dataptr);
    if (!*shadow) {
        *shadow = true;
        Config::Supplementary::refresher()->scheduleRefresh(Config::Supplementary::REFRESH_WINDOW_STATES);
    }
}

// Deferred so the value is never written inside a config reload or a render pass
void scheduleShadowsForWindowGlass() {
    if (g_pGlobalState && g_pEventLoopManager)
        g_pGlobalState->shadowFixLock = g_pEventLoopManager->doLaterLock([] { ensureShadowsForWindowGlass(); });
}

// ── Hook target resolution ───────────────────────────────────────────────────

// Hyprland 0.57.0 symbols. Itanium mangling encodes the full signature, so a match is exactly the overload the hooks were written for.
namespace HookSymbols {
    inline constexpr auto RENDER_LAYER =
        "_ZN6Render13IHyprRenderer11renderLayerERNS_14CRenderContextEN9Hyprutils6Memory14CSharedPointerIN7Desktop4View13CLayerSurfaceEEENS5_IN7Monitor8CMonitorEEERKNSt6chrono10time_"
        "pointINSD_3_V212steady_clockENSD_8durationIlSt5ratioILl1ELl1000000000EEEEEEbbb";
    // The same overload as findFunctionsByName() reports it (nm --demangle=auto): the fallback accepts this exact signature only, so another arity is never hooked.
    inline constexpr auto RENDER_LAYER_DEMANGLED =
        "Render::IHyprRenderer::renderLayer(Render::CRenderContext&, Hyprutils::Memory::CSharedPointer<Desktop::View::CLayerSurface>, "
        "Hyprutils::Memory::CSharedPointer<Monitor::CMonitor>, std::chrono::time_point<std::chrono::_V2::steady_clock, "
        "std::chrono::duration<long, std::ratio<1l, 1000000000l> > > const&, bool, bool, bool)";
    inline constexpr auto RENDER_PASS_ADD = "_ZN6Render11CRenderPass3addEON9Hyprutils6Memory14CUniquePointerI12IPassElementEE";
}

// dlsym first: findFunctionsByName() runs nm on the Hyprland binary, a fork from
// the compositor that slows down its startup. The dladdr check, against a
// function the Hyprland executable defines, rejects a same-named symbol from
// any other loaded object.
static void* resolveHyprlandFunction(const char* mangledName, const std::string& fallbackSearch, bool (*accept)(const SFunctionMatch&)) {
    Dl_info hyprland{};
    Dl_info symbol{};
    void*   address = dlsym(RTLD_DEFAULT, mangledName);
    if (address && dladdr(reinterpret_cast<void*>(&HyprlandAPI::findFunctionsByName), &hyprland) && dladdr(address, &symbol) && symbol.dli_fbase == hyprland.dli_fbase)
        return address;

    for (const auto& match : HyprlandAPI::findFunctionsByName(PHANDLE, fallbackSearch)) {
        if (accept(match))
            return match.address;
    }
    return nullptr;
}

APICALL EXPORT std::string PLUGIN_API_VERSION() {
    return HYPRLAND_API_VERSION;
}

// Internal linkage on purpose: never shared with another loaded file.
static bool s_instanceActive = false;

// Read by a later copy's LoadGuard::otherActiveCopyPath() through dlsym.
APICALL EXPORT bool hyprglass_instance_active() {
    return s_instanceActive;
}

// Returning normally keeps Hyprland from reporting a failed load: the copy
// stays listed, with the reason as its description. addNotification, not V2:
// V2 passes Hyprland types inside std::any.
static PLUGIN_DESCRIPTION_INFO pausedDescription(HANDLE handle, const LoadGuard::SVerdict& verdict) {
    HyprlandAPI::addNotification(handle, std::format("[{}] Paused: {}", PLUGIN_NAME, verdict.message), CHyprColor{1.0, 0.8, 0.2, 1.0}, 10000);
    return {std::string(PLUGIN_NAME), std::format("Paused ({}): {}", LoadGuard::reasonCode(verdict.reason), verdict.message), std::string(PLUGIN_AUTHOR),
            std::string(PLUGIN_VERSION)};
}

APICALL EXPORT PLUGIN_DESCRIPTION_INFO PLUGIN_INIT(HANDLE handle) {
    // Nothing that depends on Hyprland's internal layout may run before this.
    const auto verdict = LoadGuard::checkCompatibility(handle);
    if (verdict.reason != LoadGuard::EPauseReason::None) {
        if (!LoadGuard::skipRequested())
            return pausedDescription(handle, verdict);
        HyprlandAPI::addNotification(handle,
                                     std::format("[{}] {}: check skipped (HYPRGLASS_SKIP_VERSION_CHECK), Hyprland may crash", PLUGIN_NAME, verdict.message),
                                     CHyprColor{1.0, 0.8, 0.2, 1.0}, 10000);
    }

    if (const auto otherPath = LoadGuard::otherActiveCopyPath())
        return pausedDescription(handle, {.reason = LoadGuard::EPauseReason::Duplicate, .message = std::format("already loaded from {}", *otherPath)});

    PHANDLE          = handle;
    s_instanceActive = true;

    g_pGlobalState               = std::make_unique<SGlobalState>();
    g_pGlobalState->versionCheck = LoadGuard::checkResult(verdict);

    g_pGlobalState->listeners.push_back(Event::bus()->m_events.window.open.listen([&](PHLWINDOW w) { onNewWindow(w); }));

    g_pGlobalState->listeners.push_back(Event::bus()->m_events.window.close.listen([&](PHLWINDOW w) { onCloseWindow(w); }));

    g_pGlobalState->listeners.push_back(Event::bus()->m_events.layer.closed.listen([&](PHLLS layerSurface) { clearLayerGlassOnClose(layerSurface); }));

    g_pGlobalState->listeners.push_back(Event::bus()->m_events.monitor.removed.listen([](PHLMONITOR monitor) { onMonitorGone(monitor); }));
    g_pGlobalState->listeners.push_back(Event::bus()->m_events.monitor.destroyMon.listen([](PHLMONITOR monitor) { onMonitorGone(monitor); }));
    g_pGlobalState->listeners.push_back(Event::bus()->m_events.monitor.layoutChanged.listen([]() { onMonitorLayoutChanged(); }));

    // Z-order / visibility changes invalidate layer glass caches on the affected monitor only.
    // Per-monitor to avoid triggering re-samples on idle monitors (feedback loop).
    auto bumpWindowMonitor = [&](PHLWINDOW w) {
        if (w) if (auto mon = w->m_monitor.lock()) g_pGlobalState->bumpSceneGeneration(mon);
    };
    g_pGlobalState->listeners.push_back(Event::bus()->m_events.window.active.listen(
        [=](PHLWINDOW w, Desktop::eFocusReason) {
            bumpWindowMonitor(w);
            // the window losing focus is not named: every decoration checks
            for (const auto& decoration : g_pGlobalState->decorations) {
                if (auto* deco = decoration.get())
                    deco->onActiveWindowChanged(w);
            }
        }));
    g_pGlobalState->listeners.push_back(Event::bus()->m_events.window.fullscreen.listen(
        [=](PHLWINDOW w) {
            bumpWindowMonitor(w);
            if (auto* deco = glassDecorationFor(w))
                deco->onFullscreenStateChanged();
        }));

    g_pGlobalState->listeners.push_back(Event::bus()->m_events.render.stage.listen(
        [](Event::SRenderStageEvent event) { onRenderStage(event); }));

    // Every moved or resized window damages a frame, so the frame's first stage sees the change.
    g_pGlobalState->listeners.push_back(Event::bus()->m_events.render.stage.listen(
        [](Event::SRenderStageEvent event) {
            if (event.stage != RENDER_PRE)
                return;
            const auto& config = g_pGlobalState->config;
            if (config.eventsGeometry && **config.eventsGeometry)
                GeometryEvents::scan();
            else
                GeometryEvents::clear();
        }));

    // Render-order fingerprint: restart the running hash at RENDER_BEGIN with the
    // monitor's fade-outs and the layers under its windows, then at
    // RENDER_LAST_MOMENT compare it to last frame's and bump scene generation on a
    // change. Both fire inside renderMonitor() strictly before endRender() runs the
    // render pass, so a bump here reaches this same frame's resample checks.
    g_pGlobalState->listeners.push_back(Event::bus()->m_events.render.stage.listen(
        [](Event::SRenderStageEvent event) {
            if (event.stage != RENDER_BEGIN)
                return;
            if (const auto monitor = event.monitor) {
                auto& fingerprint       = g_pGlobalState->renderFingerprints[monitor->m_id];
                fingerprint.runningHash = 0;
                fingerprint.sceneDrawn  = false;
                foldFadeouts(monitor, fingerprint.runningHash);
                foldLayersBelowWindows(monitor, fingerprint.runningHash);
                // drawn under a special workspace's windows, and faded with no commit
                Hash::hashCombine(fingerprint.runningHash, monitor->m_specialDim->value(), monitor->m_specialBlur->value());
            }
        }));
    g_pGlobalState->listeners.push_back(Event::bus()->m_events.render.stage.listen(
        [](Event::SRenderStageEvent event) {
            if (event.stage != RENDER_LAST_MOMENT)
                return;
            const auto monitor = event.monitor;
            if (!monitor)
                return;
            auto& fingerprint = g_pGlobalState->renderFingerprints[monitor->m_id];
            // A frame asked for with no damage (a bare frame callback) draws no window: its
            // hash says nothing about the scene, and comparing it would re-blur the monitor.
            if (!fingerprint.sceneDrawn || fingerprint.runningHash == fingerprint.lastHash)
                return;
            g_pGlobalState->bumpSceneGeneration(monitor);
            fingerprint.lastHash = fingerprint.runningHash;
        }));
    g_pGlobalState->listeners.push_back(Event::bus()->m_events.window.moveToWorkspace.listen(
        [=](PHLWINDOW w, PHLWORKSPACE) { bumpWindowMonitor(w); }));
    g_pGlobalState->listeners.push_back(Event::bus()->m_events.workspace.active.listen(
        [&](PHLWORKSPACE ws) {
            if (ws) if (auto mon = ws->m_monitor.lock()) g_pGlobalState->bumpSceneGeneration(mon);
        }));

    // Clear pending presets/layers before config re-parse, commit after
    g_pGlobalState->listeners.push_back(Event::bus()->m_events.config.preReload.listen([&]() {
        beginConfigReload();
    }));

    g_pGlobalState->listeners.push_back(Event::bus()->m_events.config.reloaded.listen([&]() {
        if (!g_pGlobalState)
            return;
        initConfigPointers(PHANDLE, g_pGlobalState->config);
        commitPendingPresets();
        commitPendingLayers(); // apply hg.layer() entries
        validateConfig();
        // a layer namespace or mask mode that no longer asks for contour keeps no field
        releaseContourFields(false);
        // config values are only final here: Hyprland reloads the config after PLUGIN_INIT returns
        refreshSurfaceObserver();
        notifyRenderPassAddHookFailure();
        // every reload restores the user's value
        scheduleShadowsForWindowGlass();
    }));


    registerConfig(PHANDLE);
    initConfigPointers(PHANDLE, g_pGlobalState->config);
    Diagnostics::registerHyprCtlCommand(PHANDLE);

    for (auto& window : Desktop::viewState()->windows()) {
        if (window->isHidden() || !window->mapped())
            continue;
        onNewWindow(window);
    }

    // Hook renderLayer for layer surface glass support
    // Fallback match for the overload Render::IHyprRenderer::renderLayer(CRenderContext&, PHLLS, PHLMONITOR, steady_tp, bool, bool, bool)
    void* const renderLayerAddress = resolveHyprlandFunction(HookSymbols::RENDER_LAYER, "renderLayer", [](const SFunctionMatch& match) {
        return match.demangled == HookSymbols::RENDER_LAYER_DEMANGLED;
    });
    const bool renderLayerFound = renderLayerAddress != nullptr;
    if (renderLayerFound) {
        g_pGlobalState->renderLayerHook = HyprlandAPI::createFunctionHook(PHANDLE, renderLayerAddress, (void*)hkRenderLayer);
        // createFunctionHook succeeds even when another plugin already owns the
        // address; only hook() reports that, and m_original then stays null
        if (g_pGlobalState->renderLayerHook && !g_pGlobalState->renderLayerHook->hook()) {
            HyprlandAPI::removeFunctionHook(PHANDLE, g_pGlobalState->renderLayerHook);
            g_pGlobalState->renderLayerHook = nullptr;
        }
    }

    if (!g_pGlobalState->renderLayerHook) {
        HyprlandAPI::addNotificationV2(PHANDLE, {
            {"text", std::string(renderLayerFound ?
                "[hyprglass] Could not hook renderLayer (symbol found, hook failed — possibly already hooked by another plugin) — layer glass disabled" :
                "[hyprglass] Could not hook renderLayer (symbol not found) — layer glass disabled")},
            {"time", (uint64_t)5000},
            {"color", CHyprColor{1.0, 0.8, 0.2, 1.0}},
        });
    }

    // Hook CRenderPass::add for subsurface item glass support.
    // The fallback findFunctionsByName() greps the MANGLED symbol table (see
    // HyprlandAPI::findFunctionsByName, PluginAPI.cpp) — Itanium mangling has no
    // "::", so "CRenderPass::add" would never match there (only in the
    // demangled copy it separately keeps for the match's .demangled field).
    // "CRenderPass3add" is the mangled nested-name substring
    // (_ZN6Render11CRenderPass3addE...) and is confirmed unique in the running
    // binary; the demangled double-check below is what actually verifies it.
    void* const renderPassAddAddress = resolveHyprlandFunction(HookSymbols::RENDER_PASS_ADD, "CRenderPass3add", [](const SFunctionMatch& match) {
        return match.demangled.contains("CRenderPass::add") && match.demangled.contains("IPassElement");
    });
    if (renderPassAddAddress) {
        g_pGlobalState->renderPassAddHook = HyprlandAPI::createFunctionHook(PHANDLE, renderPassAddAddress, (void*)hkRenderPassAdd);
        if (g_pGlobalState->renderPassAddHook && !g_pGlobalState->renderPassAddHook->hook()) {
            HyprlandAPI::removeFunctionHook(PHANDLE, g_pGlobalState->renderPassAddHook);
            g_pGlobalState->renderPassAddHook = nullptr;
        }
    }

    // the failure notification waits for the config: see notifyRenderPassAddHookFailure()
    g_pGlobalState->renderPassAddSymbolFound = renderPassAddAddress != nullptr;

    // No reloadConfig(): Hyprland reloads the config after every plugin load.
    // Until then the values parsed so far are committed here.
    initConfigPointers(PHANDLE, g_pGlobalState->config);
    commitPendingPresets();
    commitPendingLayers();
    validateConfig();
    refreshSurfaceObserver();
    notifyRenderPassAddHookFailure();

    // Last: a PLUGIN_INIT that throws is unloaded without PLUGIN_EXIT, which
    // would leave the persistent helper calling back into this library.
    ItemHints::init();

    return {std::string(PLUGIN_NAME), std::string(PLUGIN_DESCRIPTION), std::string(PLUGIN_AUTHOR), std::string(PLUGIN_VERSION)};
}

APICALL EXPORT void PLUGIN_EXIT() {
    if (!s_instanceActive || !g_pGlobalState)
        return;
    s_instanceActive = false;

    // a pending callback would run after dlclose
    g_pGlobalState->shadowFixLock.reset();

    // Withdraws the global and clears every callback into this plugin before
    // anything else runs, since the helper library itself is never unloaded.
    ItemHints::exit();

    g_pGlobalState->listeners.clear();
    BackgroundDamageObserver::setEnabled(false);
    Diagnostics::unregisterHyprCtlCommand(PHANDLE);

    // drop the redirect and the sink's elements while the plugin is still mapped
    g_pGlobalState->dedupe.reset();

    // Outside a render the context pass is empty: defence in depth only.
    auto& pass = g_pHyprRenderer->context().m_pass;
    pass.removeAllOfType("CGlassPassElement");
    pass.removeAllOfType("CGlassLayerPassElement");
    pass.removeAllOfType("CGlassLayerCompositeElement");
    pass.removeAllOfType("CGlassSubsurfacePassElement");
    pass.removeAllOfType("CGlassSubsurfaceCompositeElement");
    pass.removeAllOfType("CGlassSnapshotElement");
    g_pGlobalState->backgroundSnapshots.clear();

    Diagnostics::shutdown();

    for (auto& decoration : g_pGlobalState->decorations) {
        if (auto* deco = decoration.get())
            HyprlandAPI::removeWindowDecoration(PHANDLE, deco);
    }
    g_pGlobalState->decorations.clear();

    if (g_pGlobalState->renderLayerHook) {
        HyprlandAPI::removeFunctionHook(PHANDLE, g_pGlobalState->renderLayerHook);
        g_pGlobalState->renderLayerHook = nullptr;
    }

    if (g_pGlobalState->renderPassAddHook) {
        HyprlandAPI::removeFunctionHook(PHANDLE, g_pGlobalState->renderPassAddHook);
        g_pGlobalState->renderPassAddHook = nullptr;
    }

    g_pGlobalState->popupScope.reset();
    g_pGlobalState->layerSurfaces.clear();
    g_pGlobalState->subsurfaceGlass.clear();
    g_pGlobalState->shaderManager.destroy();
    g_pGlobalState.reset();
}
