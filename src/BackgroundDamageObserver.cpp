#include "BackgroundDamageObserver.hpp"

#include "DrawOrder.hpp"
#include "GlassDecoration.hpp"
#include "GlassLayerSurface.hpp"
#include "GlassRenderer.hpp"
#include "Globals.hpp"
#include "MonitorReach.hpp"
#include "PartialBlur.hpp"
#include "WindowGeometry.hpp"
#include "WorkspaceAnimation.hpp"

#include <hyprland/src/desktop/state/FocusState.hpp>
#include <hyprland/src/desktop/state/WindowState.hpp>
#include <hyprland/src/desktop/view/LayerSurface.hpp>
#include <hyprland/src/desktop/view/Popup.hpp>
#include <hyprland/src/desktop/view/WLSurface.hpp>
#include <hyprland/src/desktop/view/window/Window.hpp>
#include <hyprland/src/event/EventBus.hpp>
#include <hyprland/src/managers/fullscreen/FullscreenController.hpp>
#include <hyprland/src/protocols/XDGShell.hpp>
#include <hyprland/src/protocols/core/Compositor.hpp>
#include <hyprland/src/protocols/core/Subcompositor.hpp>
#include <hyprland/src/protocols/types/SurfaceRole.hpp>
#include <hyprland/src/state/MonitorState.hpp>

#include <algorithm>
#include <exception>
#include <format>
#include <vector>

using namespace Desktop::View;

namespace {
    // Hyprland's own T1-parent walk guards against a cycle in the parent chain.
    constexpr int MAX_TREE_DEPTH = 64;

    bool isEnabled() {
        return g_pGlobalState && !g_pGlobalState->observerListeners.empty();
    }

    // Root of the tree this surface belongs to: the window/layer/lock-screen root
    // surface, or the topmost popup of a layer-owned popup chain. Mirrors how
    // Hyprland propagates the T1 owner down subsurface and popup chains. `viaPopup`
    // reports a popup anywhere on the way up.
    SP<CWLSurfaceResource> ownerRootSurface(SP<CWLSurfaceResource> resource, bool* viaPopup = nullptr) {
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
                if (viaPopup)
                    *viaPopup = true;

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

    // Where Hyprland draws the committing surface; nullopt when that is not known.
    std::optional<DrawOrder::EPlane> planeOf(const PHLWINDOW& window, const SP<CWLSurfaceResource>& resource, bool& popup) {
        const auto root = ownerRootSurface(resource, &popup);
        if (window)
            return DrawOrder::EPlane::WINDOWS;

        const auto wlSurface = root ? CWLSurface::fromResource(root) : nullptr;
        const auto view      = wlSurface ? wlSurface->view() : nullptr;
        if (!view)
            return std::nullopt;

        if (view->type() == VIEW_TYPE_POPUP) {
            const auto layerPopup = CPopup::fromView(view);
            return layerPopup && layerPopup->layerOwner() ? std::optional(DrawOrder::EPlane::LAYER_POPUP) : std::nullopt;
        }

        const auto layer = CLayerSurface::fromView(view);
        return layer ? std::optional(DrawOrder::layerPlane(layer->m_layer)) : std::nullopt;
    }

    // The window's place in Hyprland's draw order; nullopt while it moves between workspaces.
    std::optional<DrawOrder::SWindow> drawPosition(const PHLWINDOW& window, bool popup) {
        if (!window || !window->mapped() || !window->m_workspace || window->presentation().movingFromMonitor())
            return std::nullopt;

        const auto& windows = Desktop::windowState()->windows();
        const auto  entry   = std::ranges::find(windows, window);
        if (entry == windows.end())
            return std::nullopt;

        const auto focus = Desktop::focusState();
        return DrawOrder::SWindow{
            .pinned    = (window->m_state & WINDOW_STATE_PINNED) && window->isFloating(),
            .floating  = window->isFloating(),
            .special   = window->onSpecialWorkspace(),
            .focused   = focus && focus->window() == window,
            .popup     = popup,
            .workspace = window->m_workspace.get(),
            .index     = static_cast<size_t>(entry - windows.begin()),
        };
    }

    // Not relied on: a fullscreen window has a pass order of its own, a moving workspace mixes
    // two, and a second visible special workspace draws the special tiled windows again, over floats.
    bool plainDrawOrder(const PHLMONITOR& monitor) {
        return !Fullscreen::controller()->hasFullscreen(monitor->m_activeWorkspace) &&
            !Fullscreen::controller()->hasFullscreen(monitor->m_activeSpecialWorkspace) && !WorkspaceAnimation::anyWorkspaceAnimating(monitor) &&
            WorkspaceAnimation::visibleSpecialWorkspaces() < 2;
    }

    // With a second special workspace visible a tiled special window is drawn twice, and the
    // glass of the second copy has the first one in its sample.
    bool drawnTwice(const PHLWINDOW& window) {
        return window->onSpecialWorkspace() && !window->isFloating() && WorkspaceAnimation::visibleSpecialWorkspaces() > 1;
    }

    // What a commit is, for deciding which glass can have it in its sample.
    struct SCommit {
        PHLWINDOW                        window; // null for layers and their popups
        std::optional<DrawOrder::EPlane> plane;
        bool                             popup = false;
        CBox                             damaged; // global logical
    };

    // Whether the commit can be in the window glass's sample: it reaches what a monitor
    // drawing that glass samples, and is not certainly drawn after it. Unsure means yes.
    bool canBeInSample(const SCommit& commit, const CGlassDecoration& decoration, const PHLWINDOW& window) {
        const auto box = WindowGeometry::computePaddedGlobalBox(window, 0.0f);
        if (!box)
            return false;

        bool reached = false;
        bool plain   = true;
        for (const auto& monitor : State::monitorState()->monitors()) {
            if (!monitor || (window->m_monitor != monitor && !WindowGeometry::glassReaches(window, monitor)))
                continue;

            const auto area = MonitorReach::sampledArea(*box, monitor->logicalBox(), GlassRenderer::SAMPLE_PADDING_PX / monitor->m_scale);
            reached         = reached || (area && area->overlaps(commit.damaged));
            plain           = plain && plainDrawOrder(monitor);
        }

        if (!reached || !commit.plane)
            return reached;
        if (*commit.plane != DrawOrder::EPlane::WINDOWS)
            return *commit.plane < DrawOrder::EPlane::WINDOWS;

        // the x-ray snapshot holds no window
        if (!decoration.samplesWindows())
            return false;

        const auto surface = plain ? drawPosition(commit.window, commit.popup) : std::nullopt;
        const auto glass   = plain ? drawPosition(window, false) : std::nullopt;
        return !surface || !glass || !DrawOrder::drawnAfter(*surface, *glass);
    }

    // Where the committing surface, or a subsurface its commit carried along, is no longer drawn or
    // newly is, and records where they are now. A surface moves and unmaps without damaging its old place.
    CRegion movedArea(const SP<CWLSurfaceResource>& resource) {
        CRegion    moved;
        const auto follow = [&moved](const SP<CWLSurfaceResource>& surface) {
            const auto entry = g_pGlobalState->watchedSurfaces.find(surface);
            const auto drawn = CWLSurface::fromResource(surface);
            if (entry == g_pGlobalState->watchedSurfaces.end() || !drawn)
                return;

            const auto box = surface->m_current.texture ? drawn->getSurfaceBoxGlobal().value_or(CBox{}) : CBox{};
            if (box != entry->second.drawnAt)
                moved.add(entry->second.drawnAt).add(box);
            entry->second.drawnAt = box;
        };

        if (resource->m_subsurfaces.empty())
            follow(resource);
        else
            resource->breadthfirst([&follow](SP<CWLSurfaceResource> surface, const Vector2D&, void*) { follow(surface); }, nullptr);
        return moved;
    }

    bool glassDrawn(const CGlassDecoration& decoration, const PHLWINDOW& window) {
        const auto workspace = window->m_workspace;
        return !window->isHidden() && (!workspace || workspace->visible() || (window->m_state & WINDOW_STATE_PINNED)) && decoration.isGlassEnabled();
    }

    bool isSyncedSubsurface(const SP<CWLSurfaceResource>& resource) {
        if (!resource->m_role || resource->m_role->role() != SURFACE_ROLE_SUBSURFACE)
            return false;
        const auto subsurface = static_cast<CSubsurfaceRole*>(resource->m_role.get())->m_subsurface.lock();
        return subsurface && subsurface->m_sync;
    }

    // What the states behind this commit brought. Not Hyprland's own record of it: a dmabuf's is consumed by
    // now, and a subsurface synced to its parent has lost all but the last. nullopt: not known.
    std::optional<SGlobalState::SWatchedSurface::SCommitted> committedStates(const SP<CWLSurfaceResource>& resource) {
        const auto entry = g_pGlobalState->watchedSurfaces.find(resource);
        if (entry == g_pGlobalState->watchedSurfaces.end() || !entry->second.committedKnown)
            return std::nullopt;
        // a parent's commit announces a synced subsurface with nothing new; any other commit is a state of its own
        if (entry->second.committed.empty() && !isSyncedSubsurface(resource))
            return std::nullopt;

        SGlobalState::SWatchedSurface::SCommitted all;
        for (const auto& state : entry->second.committed) {
            all.damage.add(state.damage);
            all.bufferDamage.add(state.bufferDamage);
        }
        return all;
    }

    // That damage on the surface as drawn in `box`. Empty when it cannot be told where.
    CRegion damageOnSurface(const SP<CWLSurfaceResource>& resource, const SP<CWLSurface>& surface, const std::optional<CBox>& box,
                            const std::optional<SGlobalState::SWatchedSurface::SCommitted>& states) {
        auto& current = resource->m_current;
        // computeDamage() misplaces the damage of a rotated or cropped buffer
        const bool cropped = current.viewport.hasSource && (current.scale != 1 || current.viewport.source != CBox{{}, current.bufferSize});
        if (current.transform != WL_OUTPUT_TRANSFORM_NORMAL || cropped)
            return {};
        if (!states)
            return surface->computeDamage(box);

        // lent for Hyprland's own maths, then put back
        auto damage       = std::exchange(current.damage, states->damage);
        auto bufferDamage = std::exchange(current.bufferDamage, states->bufferDamage);
        auto result       = surface->computeDamage(box);
        current.damage       = std::move(damage);
        current.bufferDamage = std::move(bufferDamage);
        return result;
    }

    // PROTOCOL_REGION: a change overlapping only the non-region part of the layer can't affect the
    // glass sample, so test against the region's own bounding box instead of the whole layer.
    bool layerSamples(const CGlassLayerSurface& state, const PHLLS& layer, const CBox& changed) {
        const bool region = state.resolveMaskSource() == CGlassLayerSurface::EMaskSource::PROTOCOL_REGION;
        const auto box    = region ? state.regionBoundingBoxGlobal() : state.globalBox();
        if (!box)
            return false; // no region, or a popup not drawn: nothing sampled

        // sampleBackground() pads whatever box it is given before blitting: a change in that margin counts too
        const auto monitor   = layer->m_monitor.lock();
        CBox       sampleBox = *box;
        sampleBox.expand(GlassRenderer::SAMPLE_PADDING_PX / (monitor ? monitor->m_scale : 1.0f));

        // a sample never reaches past the layer's own monitor
        return (monitor ? sampleBox.intersection(monitor->logicalBox()) : sampleBox).overlaps(changed);
    }

    // A window glass shown in `changed` looks different: marks the layer glass drawn over it.
    void markLayersOver(const CBox& changed) {
        for (const auto& [_, state] : g_pGlobalState->layerSurfaces) {
            const auto layer = state->getLayerSurface();
            if (layer && layer->mapped() && state->liveResampleEnabled() && state->canSample(DrawOrder::EPlane::WINDOWS) && layerSamples(*state, layer, changed))
                state->markBackgroundDirty();
        }
    }

    // Marks every window glass that can have `changed` in its sample, each with the area it sees. A glass
    // that changes looks different farther out than the change itself, so the glass above it, of windows and
    // layers, is told of that too. whole: `changed` is not all that changed.
    void markWindowGlass(const SCommit& commit, const CRegion& changed, bool whole) {
        struct SMark {
            CGlassDecoration* decoration;
            PHLWINDOW         window;
            bool              drawn;    // its glass is on screen
            CRegion           seen;     // of the change, in this glass's sample
            CRegion           passedOn; // what of it was already handed to the others
        };
        std::vector<SMark> marks;
        for (const auto& decorationRef : g_pGlobalState->decorations) {
            auto*      decoration = decorationRef.get();
            const auto window     = decoration ? decoration->getOwner() : PHLWINDOW{};
            if (!window)
                continue;
            // The committing surface's own tree: a window's popups/subsurfaces are its
            // own content, not its background, regardless of tree depth.
            const bool own = window == commit.window && !drawnTwice(window);
            if (own || !canBeInSample(commit, *decoration, window))
                marks.push_back({decoration, window, false, {}, {}});
            else
                marks.push_back({decoration, window, glassDrawn(*decoration, window), changed, {}});
        }

        // Each round hands a change one glass further up, so there are no more rounds than glasses.
        for (size_t round = 0; round < marks.size(); ++round) {
            bool grew = false;
            for (auto& below : marks) {
                // glass that is not drawn shows nothing to the ones above
                if (!below.drawn || below.seen.empty() || below.seen.copy().subtract(below.passedOn).empty())
                    continue;
                below.passedOn = below.seen;

                const auto shown = below.decoration->glassChangedBy(whole ? std::nullopt : std::optional(below.seen));
                if (shown.empty())
                    continue;
                const SCommit glass{.window = below.window, .plane = DrawOrder::EPlane::WINDOWS, .popup = false, .damaged = CRegion(shown).getExtents()};
                markLayersOver(glass.damaged);
                for (auto& above : marks) {
                    if (above.window == below.window || shown.copy().subtract(above.seen).empty() || !canBeInSample(glass, *above.decoration, above.window))
                        continue;
                    if (above.seen.empty())
                        above.drawn = glassDrawn(*above.decoration, above.window);
                    above.seen.add(shown);
                    grew = true;
                }
            }
            if (!grew)
                break;
        }

        for (const auto& mark : marks) {
            if (mark.seen.empty())
                continue;
            // a glass not drawn now would only collect areas: one whole sample is owed when it is
            mark.decoration->markBackgroundDirty(whole || !mark.drawn ? std::nullopt : std::optional(mark.seen));
        }
    }

    // Marks every layer glass `commit` can be in the sample of. True when one of them is drawn under the windows.
    bool markLayerGlass(const SCommit& commit, const SP<CWLSurfaceResource>& resource) {
        bool glassUnderWindows = false;
        for (const auto& [_, state] : g_pGlobalState->layerSurfaces) {
            const auto layer = state->getLayerSurface();
            if (!layer || !layer->mapped())
                continue;

            if (!state->liveResampleEnabled())
                continue;

            // drawn after this glass: never in its sample
            if (commit.plane && !state->canSample(*commit.plane))
                continue;

            if (!layerSamples(*state, layer, commit.damaged))
                continue;

            // what the glass draws on top is not its background
            if (resource && state->ownsContentSurface(resource))
                continue;

            state->markBackgroundDirty();
            glassUnderWindows = glassUnderWindows || DrawOrder::layerPlane(layer->m_layer) < DrawOrder::EPlane::WINDOWS;
        }
        return glassUnderWindows;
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

        // same bit Hyprland tests: commits without damage change nothing behind us, unless
        // they moved or unmapped something
        CRegion    moved   = movedArea(resource);
        const auto states  = committedStates(resource);
        const bool damaged = states ? !states->damage.empty() || !states->bufferDamage.empty() : resource->m_current.updated.bits.damage;
        if (!damaged && moved.empty())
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
        // cannot be placed globally at all): then only the place it left has changed
        const auto box = wlSurface->getSurfaceBoxGlobal();
        CRegion    damage;
        if (box && damaged) {
            damage = damageOnSurface(resource, wlSurface, box, states);

            // X11 clients draw at their own scale; only a window root carries it
            if (viewWindow && viewWindow->backend().isX11() && viewWindow->backend().surfaceScale() != 1.f)
                damage.scale(1.0 / viewWindow->backend().surfaceScale());

            // something has changed: anywhere, for all we know
            if (damage.empty())
                damage = CRegion(CBox{0.0, 0.0, box->w, box->h});

            // the animated origin, not Hyprland's animation goal: it is where the
            // content is actually drawn this frame
            damage.translate(box->pos());
        }
        damage.add(moved);
        if (damage.empty())
            return;
        // Which glass is reached: the change as it is, or it would count on the monitor next to its own.
        const CBox damagedBox = damage.getExtents();
        // How much of it: two logical pixels more, a region holds whole ones and scaled content is drawn filtered.
        damage = PartialBlur::mapped(damage, {1.0, 1.0}, {0.0, 0.0}, 2.0);
        // Hyprland's own blur, on something between the change and a glass, spreads it before the glass reads it
        static const auto HYPRLAND_BLUR = CConfigValue<Config::BOOL>("decoration:blur:enabled");
        if (*HYPRLAND_BLUR) {
            float scale = 0.0f; // it counts in framebuffer pixels, widest in the layout on the smallest scale
            for (const auto& monitor : State::monitorState()->monitors()) {
                if (monitor && monitor->m_scale > 0.0f && (scale == 0.0f || monitor->m_scale < scale))
                    scale = monitor->m_scale;
            }
            g_pHyprRenderer->expandBlurDamage(damage, scale > 0.0f ? 1.0f / scale : 1.0f);
        }

        SCommit commit{.window = committingWindow, .plane = std::nullopt, .popup = false, .damaged = damagedBox};
        commit.plane = planeOf(committingWindow, resource, commit.popup);

        const bool glassUnderWindows = markLayerGlass(commit, resource);

        // Single global switch: unlike layers, windows have no per-namespace
        // live-resample override to fall back on.
        // Layer and item glass is blurred whole, so its change reaches past the commit's.
        if (windowsWantLive)
            markWindowGlass(commit, damage, glassUnderWindows || !g_pGlobalState->subsurfaceGlass.empty());
    }

    void rememberState(const WP<CWLSurfaceResource>& key, const WP<SSurfaceState>& state) {
        const auto entry = g_pGlobalState ? g_pGlobalState->watchedSurfaces.find(key) : decltype(g_pGlobalState->watchedSurfaces.end()){};
        if (!g_pGlobalState || entry == g_pGlobalState->watchedSurfaces.end() || state.expired())
            return;

        // a synced subsurface piles them up until its parent commits
        constexpr size_t MAX_STATES = 16;
        auto&            watched    = entry->second;
        if (watched.committed.size() >= MAX_STATES) {
            watched.committed.clear();
            watched.committedKnown = false;
        }
        watched.committed.push_back({state, state->damage, state->bufferDamage});
    }

    void forgetAppliedStates(const WP<CWLSurfaceResource>& key) {
        const auto entry = g_pGlobalState ? g_pGlobalState->watchedSurfaces.find(key) : decltype(g_pGlobalState->watchedSurfaces.end()){};
        if (!g_pGlobalState || entry == g_pGlobalState->watchedSurfaces.end())
            return;
        auto& committed = entry->second.committed;
        std::erase_if(committed, [](const auto& state) { return state.state.expired(); });
        // its own commit is announced with the state just applied still first in the queue
        const auto surface = key.lock();
        if (surface && !committed.empty() && !isSyncedSubsurface(surface))
            committed.erase(committed.begin());
        entry->second.committedKnown = true;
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
                    forgetAppliedStates(key);
                }
            } catch (const std::exception& e) {
                reportListenerException(e.what());
            } catch (...) {
                reportListenerException("unknown exception");
            }
        });
        entry.stateCommit = resource->m_events.stateCommit.listen([key](const WP<SSurfaceState>& state) {
            try {
                rememberState(key, state);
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
                if (!g_pGlobalState)
                    return;
                const auto entry = g_pGlobalState->watchedSurfaces.find(key);
                if (entry == g_pGlobalState->watchedSurfaces.end())
                    return;
                const CBox left = entry->second.drawnAt;
                g_pGlobalState->watchedSurfaces.erase(entry);

                // destroyed while drawn: what was under it shows, and no commit says so
                if (left.empty())
                    return;
                const auto&   config = g_pGlobalState->config;
                const SCommit commit{.window = nullptr, .plane = std::nullopt, .popup = false, .damaged = left};
                markLayerGlass(commit, nullptr);
                if (config.windowsLiveResample && **config.windowsLiveResample)
                    markWindowGlass(commit, CRegion(left), true);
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

void BackgroundDamageObserver::markGlassAbove(const PHLWINDOW& below, std::chrono::steady_clock::time_point since, const CResampleLimit* limit) {
    if (!g_pGlobalState)
        return;
    const auto box = WindowGeometry::computePaddedGlobalBox(below, 0.0f);
    if (!box)
        return;

    // the change counts as a commit of its own
    const SCommit commit{.window = below, .plane = DrawOrder::EPlane::WINDOWS, .popup = false, .damaged = *box};
    for (const auto& decoration : g_pGlobalState->decorations) {
        auto*      above  = decoration.get();
        const auto window = above ? above->getOwner() : PHLWINDOW{};
        if (window && (window != below || drawnTwice(below)) && above->sampledSince(since) && canBeInSample(commit, *above, window))
            above->resampleAfterGlassBelow(limit);
    }
    for (const auto& [_, state] : g_pGlobalState->layerSurfaces) {
        const auto layer = state->getLayerSurface();
        if (layer && layer->mapped() && state->liveResampleEnabled() && state->sampledSince(since) &&
            state->canSample(DrawOrder::EPlane::WINDOWS) && layerSamples(*state, layer, *box))
            state->markBackgroundDirty();
    }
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
