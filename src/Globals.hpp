#pragma once

#include "Contour.hpp"
#include "GlassLayerSurface.hpp"
#include "Hash.hpp"
#include "PluginConfig.hpp"
#include "ShaderManager.hpp"

#include <hyprland/src/managers/eventLoop/EventLoopManager.hpp>
#include <hyprland/src/plugins/PluginAPI.hpp>
#include <hyprland/src/protocols/core/Compositor.hpp>
#include <hyprland/src/render/Framebuffer.hpp>
#include <hyprland/src/render/OpenGL.hpp>
#include <hyprland/src/render/Renderer.hpp>
#include <hyprland/src/SharedDefs.hpp>
#include <hyprutils/signal/Listener.hpp>
#include <array>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

class CGlassDecoration;
class CGlassSubsurfaceState;

struct SGlobalState {
    // Event listeners are owned here so PLUGIN_EXIT unregisters them. Static
    // listeners outlived the plugin and fired after unload -> SEGV on reload.
    std::vector<Hyprutils::Signal::CHyprSignalListener> listeners;

    // These WPs wrap the UP<IHyprWindowDecoration> Hyprland owns: dereference with
    // .get() only, lock() asserts on a unique-owned pointer and terminates.
    std::vector<WP<CGlassDecoration>> decorations;
    CShaderManager                    shaderManager;
    SPluginConfig                     config;

    // User-defined presets (populated by hyprglass.preset() calls, swapped in on config.reloaded)
    std::unordered_map<std::string, SCustomPreset> customPresets;

    // Shared blur temp framebuffer (reused across all decorations since they render sequentially)
    // A few sizes, latest first: glasses of different sizes refresh in the same frame, and allocating
    // one anew for each stalls it (measured: up to 12 ms).
    using TRecentFramebuffers = std::array<SP<Render::IFramebuffer>, 4>;
    TRecentFramebuffers blurTempFramebuffers;
    // The unblurred backdrop of a partial blur, whose sample still holds the blurred rest.
    TRecentFramebuffers blurInputFramebuffers;

    // Per-monitor temp FBO for subsurface item glass and layer popup glass, shared
    // serially by every glassed item and popup on that monitor in a frame — a copy
    // each would be one full-monitor-sized allocation each. Safe because they are
    // visited one at a time: the pre-surface element (redirect) and the composite
    // element (composite+restore) of one item or popup always fully bracket each
    // other before the next pair starts (see main.cpp's hkRenderPassAdd), and item
    // brackets and popup brackets never nest. Keyed by MONITORID rather than
    // CMonitor* (same reasoning as sceneGeneration below); entries are dropped on
    // monitor removal (see main.cpp).
    std::unordered_map<MONITORID, SP<Render::IFramebuffer>> sharedTempFramebuffers;

    // Layer surface glass state: one per tracked layer, plus one per popup of it while
    // popup glass draws that popup (keyed by raw pointers, popup nullptr = the layer).
    // Every walk over the map sees both, so invalidation never forgets the popups.
    // shared_ptr so CGlassLayerPassElement can hold a copy that survives map erasure mid-frame.
    struct SLayerGlassKey {
        Desktop::View::CLayerSurface* layer = nullptr;
        Desktop::View::CPopup*        popup = nullptr;
        bool                          operator==(const SLayerGlassKey&) const = default;
    };
    struct SLayerGlassKeyHash {
        size_t operator()(const SLayerGlassKey& key) const noexcept {
            size_t seed = 0;
            Hash::hashCombine(seed, static_cast<const void*>(key.layer), static_cast<const void*>(key.popup));
            return seed;
        }
    };
    std::unordered_map<SLayerGlassKey, std::shared_ptr<CGlassLayerSurface>, SLayerGlassKeyHash> layerSurfaces;

    // Open while hkRenderLayer runs a glassed layer's popups call: hkRenderPassAdd brackets
    // each popup element of that layer and records the popups it drew.
    struct SPopupGlassScope {
        PHLLS                               layer;
        bool                                manageBlur = false;
        std::vector<Desktop::View::CPopup*> drawn; // identity only, never dereferenced
    };
    std::optional<SPopupGlassScope> popupScope;

    // Subsurface item glass state, one per glassed wl_subsurface, keyed by a
    // weak ref so a destroyed surface's entry is simply unreachable rather
    // than needing an explicit teardown signal (unlike layers/windows,
    // hyprglass has no destroy event for an arbitrary subsurface). hyprutils
    // provides std::hash<CWeakPointer<T>> (see WeakPtr.hpp), same as
    // watchedSurfaces below. Pruned lazily wherever it's walked (see main.cpp).
    std::unordered_map<WP<CWLSurfaceResource>, std::shared_ptr<CGlassSubsurfaceState>> subsurfaceGlass;

    // hg.layer() whitelist (empty or containing LAYER_NAMESPACE_WILDCARD = match all when layers enabled)
    std::unordered_set<std::string> layerNamespaceFilter;
    // hg.layer(..., { exclude = true }) blacklist (always excluded, takes priority over whitelist)
    std::unordered_set<std::string> layerNamespaceExclude;
    // hg.layer() settings per namespace, for the layer and for its popups
    std::unordered_map<std::string, SLayerNamespaceSettings> layerNamespaceSettings;

    // Contour (layers.mask_mode = "contour"): the render targets every layer's field build
    // shares, and whether the GPU can do it at all. Once the GPU or the shaders turn out not
    // to be up to it, every layer draws as with mask_mode = "alpha" until the plugin is reloaded.
    Contour::SScratch   contourScratch;
    std::optional<bool> contourGpuSupported;
    bool                contourUnavailable = false;

    // Per-monitor generation counter, incremented when the scene behind layers
    // changes on that monitor. Layer surfaces compare to their cached value to
    // skip redundant blur work. Per-monitor avoids cross-monitor feedback loops
    // where re-sampling on an idle monitor captures its own stale glass output.
    // Keyed by MONITORID rather than CMonitor* so a stale entry can never alias a
    // reallocated monitor object.
    std::unordered_map<MONITORID, uint64_t> sceneGeneration;

    uint64_t getSceneGeneration(const PHLMONITOR& mon) const {
        if (!mon)
            return 0;
        auto it = sceneGeneration.find(mon->m_id);
        return it != sceneGeneration.end() ? it->second : 0;
    }
    void bumpSceneGeneration(const PHLMONITOR& mon) {
        if (mon)
            sceneGeneration[mon->m_id]++;
    }

    // Window dim eases with no commit. Layer and item glass follow it through this; window
    // glass is marked one by one, only where it holds the dimming window.
    std::unordered_map<MONITORID, uint64_t> dimGeneration;

    void bumpDimGeneration(const PHLMONITOR& mon) {
        if (mon)
            dimGeneration[mon->m_id]++;
    }
    uint64_t getLayerSceneGeneration(const PHLMONITOR& mon) const {
        const auto it = mon ? dimGeneration.find(mon->m_id) : dimGeneration.end();
        return getSceneGeneration(mon) + (it != dimGeneration.end() ? it->second : 0);
    }

    // Render-order fingerprint: a per-monitor running hash folded from the
    // monitor's fade-outs and every glass-eligible window's identity/geometry/alpha
    // in z-order, compared frame to frame to catch stacking/membership changes
    // (e.g. a window closing behind a cached glass surface) that no other event
    // bumps scene generation for.
    struct SRenderFingerprint {
        size_t runningHash = 0;
        size_t lastHash    = 0;
        bool   sceneDrawn  = false; // the frame ran its window pass, so the hash is whole
    };
    std::unordered_map<MONITORID, SRenderFingerprint> renderFingerprints;

    // Surface-commit observation driving the layer live resample: the
    // subscriptions that discover surfaces, and one commit/destroy pair per
    // watched surface. Owned here for the same reason as `listeners`: PLUGIN_EXIT
    // must drop them before render teardown.
    struct SWatchedSurface {
        Hyprutils::Signal::CHyprSignalListener commit;
        Hyprutils::Signal::CHyprSignalListener destroy;
        CBox                                   drawnAt; // layout box as of its last commit, empty when not drawn

        // The damage of the states on their way to that commit: of a dmabuf's, nothing is left by then,
        // Hyprland's own listener has taken it.
        struct SCommitted {
            WP<SSurfaceState> state; // expires once applied, or merged into the one before
            CRegion           damage, bufferDamage;
        };
        Hyprutils::Signal::CHyprSignalListener stateCommit;
        std::vector<SCommitted>                committed;
        bool                                   committedKnown = false; // no state is missing from it
    };
    std::vector<Hyprutils::Signal::CHyprSignalListener>         observerListeners;
    std::unordered_map<WP<CWLSurfaceResource>, SWatchedSurface> watchedSurfaces;

    // Mirrors anySelfSampleConfigured(), refreshed with the observer. Read on every
    // watched commit, so it must stay a plain bool and not a config walk.
    bool selfSampleConfigured = false;

    // Bumped on RENDER_BEGIN, so one value per monitor frame. 0 is reserved for
    // renders we do not manage (snapshots, screencopy, overview framebuffers).
    uint64_t frameSerial = 0;

    // Hyprland renders a floating window that is allowed over fullscreen more
    // than once per frame. The redundant copy is redirected into this pass,
    // which is dropped instead of rendered.
    // sink before guard: members destruct in reverse declaration order, and the
    // guard must point m_currentPass away from sink before sink dies.
    struct SDedupeState {
        Render::CRenderPass                  sink;
        UP<Hyprutils::Utils::CScopeGuard>    guard;
        std::vector<Desktop::View::CWindow*> dropped; // identity only, never dereferenced
        // currentPass() at RENDER_PRE_WINDOW, before Hyprland redirects a transformed
        // window into its own pass: window glass goes here (see queueGlassPass)
        Render::CRenderPass*                 windowPass    = nullptr;
        bool                                 sawFullscreen = false;

        // one workspace pass
        void resetEpoch() {
            guard.reset();
            sink.clear();
            sawFullscreen = false;
        }

        // one monitor frame: `dropped` outlives the epoch, a window is rendered
        // by the pass of another visible workspace too and may only lose one copy
        void reset() {
            resetEpoch();
            dropped.clear();
            windowPass = nullptr;
        }
    } dedupe;

    // Pending re-enable of Hyprland shadows after a config reload (see main.cpp)
    UP<SEventLoopDoLaterLock> shadowFixLock;
    // One timer for every resample the live_resample_fps limit deferred (see
    // BackgroundDamageObserver). Hyprland's timer list holds its own reference,
    // so it must be removed from it, not just dropped, before the plugin unloads.
    SP<CEventLoopTimer> deferredResampleTimer;
    // X-ray: per-monitor copy of the frame as it stood before any window was
    // drawn, kept by CGlassSnapshotElement (see GlassSnapshotElement.hpp).
    struct SBackgroundSnapshot {
        SP<Render::IFramebuffer> framebuffer;
        // Framebuffer pixels that still hold this monitor's current background:
        // cut by each frame's damage at RENDER_BEGIN, refilled by each copy.
        CRegion valid;
        // Counted per monitor, so frames rendered on another monitor never age
        // this one's snapshot.
        uint64_t monitorFrames    = 0;
        uint64_t lastRequestFrame = 0;
        uint64_t queuedFrame      = 0;
    };
    std::unordered_map<MONITORID, SBackgroundSnapshot> backgroundSnapshots;

    // renderLayer hook
    CFunctionHook* renderLayerHook = nullptr;

    // Render::CRenderPass::add hook (subsurface item glass, layer popup glass)
    CFunctionHook* renderPassAddHook                = nullptr;
    bool           renderPassAddSymbolFound         = false; // for the failure notification text
    bool           renderPassAddHookFailureNotified = false;

    // `versionCheck` in `hyprctl hyprglass status`: match, unknown or skipped
    std::string_view versionCheck = "unknown";
};

using Render::GL::g_pHyprOpenGL;

inline HANDLE                        PHANDLE = nullptr;
inline std::unique_ptr<SGlobalState> g_pGlobalState;

// Decoration registered for this window, or nullptr. Borrowed, never owned.
CGlassDecoration* glassDecorationFor(const PHLWINDOW& window);

// Turns Hyprland shadows back on if window glass is in use and they are off.
void scheduleShadowsForWindowGlass();

inline constexpr std::string_view PLUGIN_NAME        = "hyprglass";
inline constexpr std::string_view PLUGIN_DESCRIPTION = "Apple-style Liquid Glass effect";
inline constexpr std::string_view PLUGIN_AUTHOR      = "Hyprnux";
#ifndef HYPRGLASS_VERSION
#define HYPRGLASS_VERSION "dev"
#endif
inline constexpr std::string_view PLUGIN_VERSION     = HYPRGLASS_VERSION;
