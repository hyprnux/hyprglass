#include "BackgroundDamageObserver.hpp"

#include "GlassDecoration.hpp"
#include "GlassLayerSurface.hpp"
#include "GlassRenderer.hpp"
#include "Globals.hpp"
#include "MonitorReach.hpp"
#include "WindowGeometry.hpp"

#include <hyprland/src/desktop/view/LayerSurface.hpp>
#include <hyprland/src/desktop/view/WLSurface.hpp>
#include <hyprland/src/desktop/view/window/Window.hpp>
#include <hyprland/src/event/EventBus.hpp>
#include <hyprland/src/protocols/XDGShell.hpp>
#include <hyprland/src/protocols/core/Compositor.hpp>
#include <hyprland/src/protocols/core/Subcompositor.hpp>
#include <hyprland/src/protocols/types/SurfaceRole.hpp>
#include <hyprland/src/state/MonitorState.hpp>

#include <algorithm>
#include <exception>
#include <format>

using namespace Desktop::View;

namespace {
    // Hyprland's own T1-parent walk guards against a cycle in the parent chain.
    constexpr int MAX_TREE_DEPTH = 64;

    bool isEnabled() {
        return g_pGlobalState && !g_pGlobalState->observerListeners.empty();
    }

    // Root of the tree this surface belongs to: the window/layer/lock-screen root
    // surface, or the topmost popup of a layer-owned popup chain. Mirrors how
    // Hyprland propagates the T1 owner down subsurface and popup chains.
    SP<CWLSurfaceResource> ownerRootSurface(SP<CWLSurfaceResource> resource) {
        for (int depth = 0; resource && depth < MAX_TREE_DEPTH; ++depth) {
            const auto role = resource->m_role;
            if (role->role() == SURFACE_ROLE_SUBSURFACE) {
                const auto subsurface = static_cast<CSubsurfaceRole*>(role.get())->m_subsurface.lock();
                if (!subsurface)
                    return nullptr;
                resource = subsurface->m_parent.lock();
                continue;
            }

            if (role->role() == SURFACE_ROLE_XDG_SHELL) {
                const auto xdgSurface = static_cast<CXDGSurfaceRole*>(role.get())->m_xdgSurface.lock();
                const auto popup      = xdgSurface ? xdgSurface->m_popup.lock() : nullptr;
                if (!popup)
                    return resource;

                const auto parent = popup->m_parent.lock();
                if (!parent) // layer-shell popup: no toplevel above it
                    return resource;

                resource = parent->m_surface.lock();
                continue;
            }

            return resource;
        }

        return nullptr;
    }

    // Window owning this surface's tree; null for layers and layer-owned popups.
    PHLWINDOW ownerWindow(const PHLWINDOW& viewWindow, const SP<CWLSurfaceResource>& resource) {
        if (viewWindow)
            return viewWindow;

        const auto ownerWl = CWLSurface::fromResource(ownerRootSurface(resource));
        return ownerWl ? CWindow::fromView(ownerWl->view()) : nullptr;
    }

    // Mirrors Hyprland's own commit-time damage gates (Window.cpp, Subsurface.cpp,
    // Popup.cpp): a window that is unmapped, hidden or on an invisible workspace
    // draws nothing, so its commits cannot change what a layer samples. Surfaces
    // with no owning window (layers, layer-owned popups) are never gated.
    bool passesVisibilityGate(const PHLVIEW& view, const PHLWINDOW& window) {
        if (!window)
            return true;

        if (!window->mapped())
            return false;

        if (view->type() == VIEW_TYPE_WINDOW && window->isHidden())
            return false;

        return !window->m_workspace || window->m_workspace->visible();
    }

    // A self-sampling window draws its own content into its glass, so a commit that
    // changes that content changes the whole pane. Hyprland only copies the damaged
    // region out of the offload framebuffer (OpenGL.cpp end()), so without widening
    // here the pane keeps its previous blurred self image outside the damaged rect.
    void damageSelfSamplingWindow(const SP<CWLSurfaceResource>& resource) {
        if (!g_pGlobalState || !g_pGlobalState->selfSampleConfigured || g_pGlobalState->decorations.empty())
            return;

        if (!resource->m_current.updated.bits.damage)
            return;

        const auto wlSurface = CWLSurface::fromResource(resource);
        if (!wlSurface)
            return;

        const auto view = wlSurface->view();
        if (!view || view->type() == VIEW_TYPE_LOCK_SCREEN)
            return;

        const auto window = ownerWindow(CWindow::fromView(view), resource);
        if (!window || !passesVisibilityGate(view, window))
            return;

        // Match the committing window to its decoration first: only that one can
        // want the widened damage, and only it is worth reading a value off.
        // markBackgroundDirty() (not damageEntire()): a plain damageEntire() only
        // widens screen damage and leaves m_hasCachedSample valid, so the B1 cache
        // would keep compositing the window's now-stale self-sampled content.
        if (auto* decoration = glassDecorationFor(window); decoration && decoration->lastSelfSample() > 0.0f)
            decoration->markBackgroundDirty();
    }

    // Signal callbacks run inside Hyprland's emit, so an escaping exception would
    // unwind through the compositor. Covers exceptions only, not asserts.
    bool listenerExceptionReported = false;

    void reportListenerException(std::string_view what) {
        if (listenerExceptionReported)
            return;

        listenerExceptionReported = true;
        HyprlandAPI::addNotificationV2(PHANDLE, {
            {"text", std::format("[{}] exception in surface listener: {}", PLUGIN_NAME, what)},
            {"time", (uint64_t)8000},
            {"color", CHyprColor{1.0, 0.8, 0.2, 1.0}},
        });
    }

    // A contour layer's outline was traced from its own content: a commit that changes that
    // content makes it stale. Unconditional like damageSelfSamplingWindow(): it has nothing to
    // do with live resample, only with what the layer itself draws.
    void invalidateContourOnOwnCommit(const SP<CWLSurfaceResource>& resource) {
        if (!g_pGlobalState || g_pGlobalState->contourScratch.users <= 0)
            return;

        // same bit Hyprland tests: a commit without damage changes no pixel
        if (!resource->m_current.updated.bits.damage)
            return;

        for (const auto& [_, state] : g_pGlobalState->layerSurfaces) {
            if (!state || !state->holdsContour())
                continue;

            const auto layer = state->getLayerSurface();
            if (!layer || !layer->mapped())
                continue;

            // only the surfaces the field was traced from: the layer's tree, or its popup's
            if (state->ownsContentSurface(resource))
                state->markContourContentChanged();
        }
    }

    // Whether the commit reaches what a monitor drawing the window's glass samples. A sample
    // stops at its monitor's edge, so the margin spilling over a gap does not count.
    bool canBeInSample(const PHLWINDOW& window, const CBox& damaged) {
        const auto box = WindowGeometry::computePaddedGlobalBox(window, 0.0f);
        if (!box)
            return false;

        return std::ranges::any_of(State::monitorState()->monitors(), [&](const auto& monitor) {
            if (!monitor || (window->m_monitor != monitor && !WindowGeometry::glassReaches(window, monitor)))
                return false;

            const auto area = MonitorReach::sampledArea(*box, monitor->logicalBox(), GlassRenderer::SAMPLE_PADDING_PX / monitor->m_scale);
            return area && area->overlaps(damaged);
        });
    }

    void onSurfaceCommit(const SP<CWLSurfaceResource>& resource) {
        if (!g_pGlobalState || !resource)
            return;

        const auto& config = g_pGlobalState->config;

        // Two independent sides can want this observer armed: layers (tracked
        // surfaces + layers:enabled) and windows (any decoration + windows:live_resample).
        // Early-out only when *neither* side has anything to gain from this commit.
        const bool layersTracked  = config.layersEnabled && **config.layersEnabled && !g_pGlobalState->layerSurfaces.empty();
        const bool windowsTracked = config.windowsLiveResample && **config.windowsLiveResample && !g_pGlobalState->decorations.empty();
        if (!layersTracked && !windowsTracked)
            return;

        // cheap skip when nothing can want a live resample
        const bool layersWantLive  = (config.layersLiveResample && **config.layersLiveResample) ||
            std::ranges::any_of(g_pGlobalState->layerNamespaceSettings, [](const auto& entry) { return entry.second.surface.liveResample.value_or(false); });
        const bool windowsWantLive = config.windowsLiveResample && **config.windowsLiveResample;
        if (!layersWantLive && !windowsWantLive)
            return;

        // same bit Hyprland tests: commits without damage change nothing behind us
        if (!resource->m_current.updated.bits.damage)
            return;

        const auto wlSurface = CWLSurface::fromResource(resource);
        if (!wlSurface)
            return;

        const auto view = wlSurface->view();
        // lock surfaces never reached the old damage path, and a glassed layer is
        // not sampled from under the lock
        if (!view || view->type() == VIEW_TYPE_LOCK_SCREEN)
            return;

        const auto viewWindow = CWindow::fromView(view); // non-null only for a window root
        // Resolved once, shared with the window loop's self-exclusion below.
        const auto committingWindow = ownerWindow(viewWindow, resource);
        if (!passesVisibilityGate(view, committingWindow))
            return;

        // nullopt for anything Hyprland would not render (and for IME popups, which
        // cannot be placed globally at all) — skipping is the only correct answer
        const auto box = wlSurface->getSurfaceBoxGlobal();
        if (!box.has_value())
            return;

        CRegion damage = wlSurface->computeDamage(box);

        // X11 clients draw at their own scale; only a window root carries it
        if (viewWindow && viewWindow->backend().isX11() && viewWindow->backend().surfaceScale() != 1.f)
            damage.scale(1.0 / viewWindow->backend().surfaceScale());

        // Hyprland's damageSurface ran first and consumed a dmabuf commit's damage
        // (accumulateBufferDamage clears it): the bit is set, so the whole surface may have changed
        if (damage.empty())
            damage = CRegion(CBox{0.0, 0.0, box->w, box->h});

        // the animated origin, not Hyprland's animation goal: it is where the
        // content is actually drawn this frame
        damage.translate(box->pos());
        const CBox damagedBox = damage.getExtents();

        for (const auto& [_, state] : g_pGlobalState->layerSurfaces) {
            const auto layer = state->getLayerSurface();
            if (!layer || !layer->mapped())
                continue;

            if (!state->liveResampleEnabled())
                continue;

            // PROTOCOL_REGION: a commit overlapping only the non-region part of the
            // layer can't affect the glass sample, so test against the region's own
            // bounding box instead of the whole layer. ALPHA_THRESHOLD/NONE unchanged.
            const auto  monitor  = layer->m_monitor.lock();
            const float monScale = monitor ? monitor->m_scale : 1.0f;
            CBox sampleBox;
            if (state->resolveMaskSource() == CGlassLayerSurface::EMaskSource::PROTOCOL_REGION) {
                const auto regionBox = state->regionBoundingBoxGlobal();
                if (!regionBox)
                    continue; // no region to invalidate against
                sampleBox = *regionBox;
                // sampleBackground() pads whatever box it's given by
                // SAMPLE_PADDING_PX before blitting, so the real sampled/blurred
                // area reaches this far beyond the region box itself — without
                // this, a commit strictly inside that margin (but outside the
                // region) would never overlap and the stale sample would never
                // be marked dirty.
                sampleBox.expand(GlassRenderer::SAMPLE_PADDING_PX / monScale);
            } else {
                const auto glassBox = state->globalBox();
                if (!glassBox)
                    continue; // popup not drawn: nothing sampled
                sampleBox = *glassBox;
                sampleBox.expand(GlassRenderer::SAMPLE_PADDING_PX / monScale);
            }

            // a sample never reaches past the layer's own monitor
            if (monitor)
                sampleBox = sampleBox.intersection(monitor->logicalBox());
            if (!sampleBox.overlaps(damagedBox))
                continue;

            // what the glass draws on top is not its background
            if (state->ownsContentSurface(resource))
                continue;

            state->markBackgroundDirty();
        }

        // Single global switch: unlike layers, windows have no per-namespace
        // live-resample override to fall back on.
        if (windowsWantLive) {
            for (const auto& decorationRef : g_pGlobalState->decorations) {
                auto* decoration = decorationRef.get();
                if (!decoration)
                    continue;

                const auto window = decoration->getOwner();
                // Null (destroyed) or the committing surface's own tree: a
                // window's popups/subsurfaces are its own content, not its
                // background, regardless of tree depth.
                if (!window || window == committingWindow)
                    continue;

                if (canBeInSample(window, damagedBox))
                    decoration->markBackgroundDirty();
            }
        }
    }

    void watchSurface(const SP<CWLSurfaceResource>& resource) {
        if (!g_pGlobalState || !resource)
            return;

        const WP<CWLSurfaceResource> key = resource;

        auto&                        watched = g_pGlobalState->watchedSurfaces;
        if (watched.contains(key))
            return;

        const auto wlSurface = CWLSurface::fromResource(resource);
        if (!wlSurface)
            return;

        auto& entry  = watched[key];
        entry.commit = resource->m_events.commit.listen([key] {
            try {
                if (const auto surface = key.lock()) {
                    damageSelfSamplingWindow(surface);
                    invalidateContourOnOwnCommit(surface);
                    onSurfaceCommit(surface);
                }
            } catch (const std::exception& e) {
                reportListenerException(e.what());
            } catch (...) {
                reportListenerException("unknown exception");
            }
        });
        // erasing from inside the callback is safe: the emitting signal holds a
        // strong ref for the whole emit and the capture is by value
        entry.destroy = wlSurface->m_events.destroy.listen([key] {
            try {
                if (g_pGlobalState)
                    g_pGlobalState->watchedSurfaces.erase(key);
            } catch (const std::exception& e) {
                reportListenerException(e.what());
            } catch (...) {
                reportListenerException("unknown exception");
            }
        });
    }

    void watchView(const PHLVIEW& view) {
        if (!isEnabled() || !view)
            return;

        watchSurface(view->resource());
    }

    void flushDeferredResamples() {
        try {
            if (!g_pGlobalState)
                return;

            const auto now = std::chrono::steady_clock::now();
            for (const auto& decoration : g_pGlobalState->decorations) {
                if (auto* glassDecoration = decoration.get())
                    glassDecoration->flushDeferredResample(now);
            }
            for (const auto& [layer, state] : g_pGlobalState->layerSurfaces) {
                if (state)
                    state->flushDeferredResample(now);
            }
        } catch (const std::exception& e) {
            reportListenerException(e.what());
        } catch (...) {
            reportListenerException("unknown exception");
        }
    }

    // Removed from Hyprland's timer list, not just dropped: the list keeps its
    // own reference, and the callback must not outlive the plugin.
    void cancelDeferredResamples() {
        auto& timer = g_pGlobalState->deferredResampleTimer;
        if (!timer)
            return;

        timer->cancel();
        if (g_pEventLoopManager)
            g_pEventLoopManager->removeTimer(timer);
        timer.reset();
    }
}

void BackgroundDamageObserver::deferResample(std::chrono::steady_clock::time_point deadline) {
    // a disarmed observer has nobody owing a mark, and PLUGIN_EXIT disarms it first
    if (!g_pGlobalState || !g_pEventLoopManager || !isEnabled())
        return;

    const auto delay = std::max(deadline - std::chrono::steady_clock::now(), std::chrono::steady_clock::duration::zero());
    auto&      timer = g_pGlobalState->deferredResampleTimer;
    if (!timer) {
        timer = makeShared<CEventLoopTimer>(delay, [](SP<CEventLoopTimer>, void*) { flushDeferredResamples(); }, nullptr);
        g_pEventLoopManager->addTimer(timer);
        return;
    }

    // armed for an earlier deadline: that firing re-arms for this one
    if (timer->armed() && timer->leftUs() <= std::chrono::duration_cast<std::chrono::microseconds>(delay).count())
        return;

    timer->updateTimeout(delay);
}

void BackgroundDamageObserver::refreshEnabled() {
    if (!g_pGlobalState)
        return;

    // One predicate, computed here rather than duplicated per call site: any of
    // layers, windows live-resample or self-sample wanting invalidation is
    // reason enough to arm the observer, independent of the other two.
    const auto& config = g_pGlobalState->config;
    const bool layersWant  = config.layersEnabled && **config.layersEnabled;
    const bool windowsWant = config.windowsLiveResample && **config.windowsLiveResample;
    setEnabled(layersWant || windowsWant || g_pGlobalState->selfSampleConfigured);
}

void BackgroundDamageObserver::setEnabled(bool enabled) {
    if (!g_pGlobalState)
        return;

    if (!enabled) {
        g_pGlobalState->observerListeners.clear();
        g_pGlobalState->watchedSurfaces.clear();
        cancelDeferredResamples();
        return;
    }

    if (isEnabled())
        return;

    // before the compositor protocol exists there is nothing to watch; leave
    // isEnabled() false so the next arm attempt retries
    if (!PROTO::compositor)
        return;

    // view.create covers windows, layers, popups, subsurfaces and lock surfaces,
    // and runs after Hyprland's own role commit handler
    g_pGlobalState->observerListeners.push_back(Event::bus()->m_events.view.create.listen([](const PHLVIEW& view) { watchView(view); }));
    // an XWayland window associates its wl_surface only after view.create, so its
    // root is reachable no earlier than the map
    g_pGlobalState->observerListeners.push_back(Event::bus()->m_events.window.open.listen([](PHLWINDOW window) { watchView(window); }));

    // View state registries cannot enumerate popups/subsurfaces, so sweep every
    // live surface and keep the ones that belong to a view.
    PROTO::compositor->forEachSurface([](SP<CWLSurfaceResource> resource) {
        const auto wlSurface = CWLSurface::fromResource(resource);
        if (wlSurface && wlSurface->view())
            watchSurface(resource);
    });
}
