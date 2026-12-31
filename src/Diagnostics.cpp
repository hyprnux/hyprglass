#include "Diagnostics.hpp"
#include "Globals.hpp"
#include "GlassDecoration.hpp"
#include "GlassLayerSurface.hpp"
#include "GlassSubsurfaceState.hpp"
#include "ItemHints.hpp"
#include "LayerNamespace.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <format>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <EGL/egl.h>
#include <GLES3/gl32.h>
#include <GLES2/gl2ext.h>

#include <hyprland/src/desktop/view/window/Window.hpp>
#include <hyprland/src/helpers/MiscFunctions.hpp>
#include <hyprland/src/ipc/s1/S1.hpp>
#include <hyprland/src/render/Renderer.hpp>
#include <hyprland/src/state/MonitorState.hpp>

namespace Diagnostics {

namespace {

std::unordered_map<MONITORID, SMonitorCounters> s_counters;

SMonitorCounters& countersFor(MONITORID monitor) {
    return s_counters[monitor];
}

// A few frames of slack per stage so a query that isn't ready yet doesn't
// force us to either block or drop a frame's sample.
constexpr int QUERY_RING_SIZE = 3;

struct SStageQueryRing {
    std::array<GLuint, QUERY_RING_SIZE>    queries{};
    std::array<bool, QUERY_RING_SIZE>      pending{};
    // The monitor being rendered when each pending slot's query was opened
    // (captured in CScopedStageTimer's constructor). A query's result is only
    // ever readable well after glEndQuery, on a later call to drainStage(), by
    // which point the render context's m_data.pMonitor may have moved on to
    // another monitor entirely — the result must carry its own monitor id
    // rather than being attributed to whatever is current at drain time.
    std::array<MONITORID, QUERY_RING_SIZE> monitor{};
    int                                    nextSlot = 0;
};

constexpr size_t STAGE_COUNT = static_cast<size_t>(EStage::Count);

std::array<SStageQueryRing, STAGE_COUNT> s_queryRings;
// Stage nanoseconds, keyed by monitor like SMonitorCounters — a monitor's
// stage cost must not be blended into another monitor's average.
std::unordered_map<MONITORID, std::array<uint64_t, STAGE_COUNT>> s_stageNanoseconds;

constexpr std::array<std::string_view, STAGE_COUNT> STAGE_NAMES = {
    "sample_background",
    "blur_background",
    "apply_glass_effect",
    "layer_sample",
    "layer_composite",
    "subsurface_sample",
    "subsurface_composite",
};

// Only one GL_TIME_ELAPSED query may be open across the whole GL context at
// once. A bracket opened while this is true silently no-ops rather than
// nesting, which GL forbids outright.
bool s_queryActive = false;

bool                             s_extensionChecked   = false;
bool                             s_extensionAvailable = false;
PFNGLGETQUERYOBJECTUI64VEXTPROC  s_glGetQueryObjectui64vEXT = nullptr;

bool timerExtensionAvailable() {
    if (s_extensionChecked)
        return s_extensionAvailable;
    s_extensionChecked = true;

    const auto* extensions = reinterpret_cast<const char*>(glGetString(GL_EXTENSIONS));
    if (extensions && std::string_view(extensions).find("GL_EXT_disjoint_timer_query") != std::string_view::npos) {
        s_glGetQueryObjectui64vEXT =
            reinterpret_cast<PFNGLGETQUERYOBJECTUI64VEXTPROC>(eglGetProcAddress("glGetQueryObjectui64vEXT"));
        s_extensionAvailable = s_glGetQueryObjectui64vEXT != nullptr;
    }

    return s_extensionAvailable;
}

// Folds every finished query in a stage's ring into its running total.
// Never blocks: only reads results GL already reports as available.
void drainStage(EStage stage) {
    auto& ring = s_queryRings[static_cast<size_t>(stage)];
    for (int i = 0; i < QUERY_RING_SIZE; i++) {
        if (!ring.pending[i])
            continue;

        GLuint available = GL_FALSE;
        glGetQueryObjectuiv(ring.queries[i], GL_QUERY_RESULT_AVAILABLE, &available);
        if (!available)
            continue;

        GLuint64 elapsedNanoseconds = 0;
        s_glGetQueryObjectui64vEXT(ring.queries[i], GL_QUERY_RESULT, &elapsedNanoseconds);
        s_stageNanoseconds[ring.monitor[i]][static_cast<size_t>(stage)] += elapsedNanoseconds;
        ring.pending[i] = false;
    }
}

void drainAllStages() {
    if (!timerExtensionAvailable())
        return;
    for (size_t i = 0; i < STAGE_COUNT; i++)
        drainStage(static_cast<EStage>(i));
}

bool timersEnabledByConfig() {
    return g_pGlobalState && g_pGlobalState->config.debugTimers && **g_pGlobalState->config.debugTimers;
}

// A monitor with no recorded stage timings yet (no CScopedStageTimer bracket
// has closed for it since the last reset) has no entry in s_stageNanoseconds
// — treat that as all-zero rather than inserting one just to read it.
const std::array<uint64_t, STAGE_COUNT>& stageNanosecondsFor(MONITORID id) {
    static const std::array<uint64_t, STAGE_COUNT> ZERO{};
    const auto it = s_stageNanoseconds.find(id);
    return it != s_stageNanoseconds.end() ? it->second : ZERO;
}

std::string monitorLabel(MONITORID id) {
    for (const auto& monitor : State::monitorState()->monitors()) {
        if (monitor && monitor->m_id == id)
            return monitor->m_name;
    }
    return std::format("monitor {}", id);
}

std::string shapeModeLabel(eItemShapeMode mode) {
    switch (mode) {
        case eItemShapeMode::EXPLICIT: return "explicit";
        case eItemShapeMode::INHERIT_WINDOW: return "inherit";
        default: return "none";
    }
}

// Hint and resolution must come from the same draw, or a hint committed since
// would be labelled with the previous hint's verdict.
std::string presetField(const CGlassSubsurfaceState& state, const std::optional<SItemHints>& liveHints) {
    if (!state.hasDrawnOnce())
        return std::format("{} -> -", liveHints && !liveHints->preset.empty() ? liveHints->preset : "-");

    const auto& hint = state.lastPresetHint();
    if (hint.requested.empty())
        return std::format("- -> {}", state.lastResolvedPreset());
    if (hint.rejected)
        return std::format("{} (unknown) -> {}", hint.requested, state.lastResolvedPreset());
    return hint.requested;
}

std::string jsonBox(double x, double y, double width, double height) {
    return std::format("\"x\": {:.1f}, \"y\": {:.1f}, \"width\": {:.1f}, \"height\": {:.1f}", x, y, width, height);
}

template <typename T>
std::string jsonRadii(const T& radii) {
    return std::format("[{:.1f}, {:.1f}, {:.1f}, {:.1f}]", radii[0], radii[1], radii[2], radii[3]);
}

std::string windowField(const PHLWINDOWREF& windowRef) {
    const auto window = windowRef.lock();
    if (!window)
        return "-";
    return std::format("0x{:x} ({})", reinterpret_cast<uintptr_t>(window.get()), window->metadata().appID().empty() ? "-" : window->metadata().appID());
}

std::string formatItems(IPC::Socket1::eOutputFormat format) {
    struct SLiveItem {
        WP<CWLSurfaceResource>                surface;
        std::shared_ptr<CGlassSubsurfaceState> state;
    };

    std::vector<SLiveItem> live;
    if (g_pGlobalState) {
        for (const auto& [surface, state] : g_pGlobalState->subsurfaceGlass) {
            if (surface.expired() || !state)
                continue;
            live.push_back({surface, state});
        }
    }

    const bool subsurfacesEnabled = g_pGlobalState && g_pGlobalState->config.subsurfacesEnabled && **g_pGlobalState->config.subsurfacesEnabled;
    const bool protocolActive     = ItemHints::active();

    if (format == IPC::Socket1::eOutputFormat::FORMAT_JSON) {
        std::string json = std::format("{{\n  \"subsurfacesEnabled\": {}, \"protocolActive\": {}, \"items\": [\n",
                                        subsurfacesEnabled ? "true" : "false", protocolActive ? "true" : "false");

        bool first = true;
        for (const auto& entry : live) {
            const auto  surface = entry.surface.lock();
            const auto  hints   = surface ? ItemHints::forSurface(surface.get()) : std::nullopt;
            const auto  window  = entry.state->window().lock();
            const auto& state   = *entry.state;
            const bool  drawn   = state.hasDrawnOnce();

            if (!first)
                json += ",\n";
            first = false;

            // Hint preset and verdict are the last draw's (see presetField); before any draw, the live hint.
            const std::string hintPreset = drawn ? state.lastPresetHint().requested : (hints ? hints->preset : "");

            std::string hintShape = "null";
            if (hints && hints->shapeMode == eItemShapeMode::EXPLICIT)
                hintShape = std::format("{{{}, \"radii\": {}}}", jsonBox(hints->x, hints->y, hints->width, hints->height), jsonRadii(hints->radii));

            std::string lastDrawn = "null";
            if (drawn) {
                const auto& box = state.lastGlassBox();
                lastDrawn       = std::format("{{\"monitor\": \"{}\", {}, \"radii\": {}, \"roundingPower\": {:.2f}}}", escapeJSONStrings(state.lastMonitorName()),
                                              jsonBox(box.x, box.y, box.w, box.h), jsonRadii(state.lastRadii()), state.lastRoundingPower());
            }

            json += std::format("    {{\"window\": \"{}\", \"windowClass\": \"{}\", \"shapeMode\": \"{}\", \"hintPreset\": \"{}\", "
                                "\"hintPresetRejected\": {}, \"resolvedPreset\": \"{}\", \"hintShape\": {}, \"lastDrawn\": {}}}",
                                window ? std::format("0x{:x}", reinterpret_cast<uintptr_t>(window.get())) : "", escapeJSONStrings(window ? window->metadata().appID() : ""),
                                shapeModeLabel(hints ? hints->shapeMode : eItemShapeMode::NONE), escapeJSONStrings(hintPreset),
                                drawn && state.lastPresetHint().rejected ? "true" : "false", escapeJSONStrings(drawn ? state.lastResolvedPreset() : ""), hintShape,
                                lastDrawn);
        }

        json += "\n  ]\n}\n";
        return json;
    }

    if (live.empty())
        return std::format("hyprglass items: no active subsurface glass items (subsurfaces.enabled={}, hyprglass_item_v1 protocol={})\n",
                            subsurfacesEnabled ? "on" : "off", protocolActive ? "active" : "inactive");

    std::string out = "hyprglass items\n";
    out += std::format("  subsurfaces.enabled: {}   hyprglass_item_v1 protocol: {}\n\n", subsurfacesEnabled ? "on" : "off",
                        protocolActive ? "active" : "inactive");
    out += std::format("  {:<30} {:<10} {:<9} {}\n", "window", "monitor", "shape", "preset (requested -> resolved)");

    for (const auto& entry : live) {
        const auto surface   = entry.surface.lock();
        const auto hints     = surface ? ItemHints::forSurface(surface.get()) : std::nullopt;
        const auto shapeMode = hints ? hints->shapeMode : eItemShapeMode::NONE;

        const std::string monitorLabel = entry.state->hasDrawnOnce() ? entry.state->lastMonitorName() : "-";

        out += std::format("  {:<30} {:<10} {:<9} {}\n", windowField(entry.state->window()), monitorLabel, shapeModeLabel(shapeMode),
                            presetField(*entry.state, hints));

        if (hints && shapeMode == eItemShapeMode::EXPLICIT) {
            out += std::format("      hint rect: {:.1f},{:.1f} {:.1f}x{:.1f}px  radii {:.1f},{:.1f},{:.1f},{:.1f} (logical px)\n", hints->x,
                                hints->y, hints->width, hints->height, hints->radii[0], hints->radii[1], hints->radii[2], hints->radii[3]);
        }

        if (entry.state->hasDrawnOnce()) {
            const auto& box   = entry.state->lastGlassBox();
            const auto& radii = entry.state->lastRadii();
            out += std::format(
                "      last drawn: box {:.1f},{:.1f} {:.1f}x{:.1f}px  radii {:.1f},{:.1f},{:.1f},{:.1f}  roundingPower {:.2f} (physical px)\n",
                box.x, box.y, box.w, box.h, radii[0], radii[1], radii[2], radii[3], entry.state->lastRoundingPower());
        } else {
            out += "      last drawn: -\n";
        }
    }

    return out;
}

std::string formatStats(IPC::Socket1::eOutputFormat format) {
    drainAllStages();

    const bool timersOn    = timersEnabledByConfig();
    const bool timersReady = timerExtensionAvailable();

    if (format == IPC::Socket1::eOutputFormat::FORMAT_JSON) {
        std::string json = "{\n  \"monitors\": [\n";
        bool        first = true;
        for (const auto& [id, counters] : s_counters) {
            if (!first)
                json += ",\n";
            first = false;
            json += std::format(
                "    {{\"name\": \"{}\", \"frames\": {}, \"windowGlassDraws\": {}, \"windowOpaqueSkipped\": {}, "
                "\"windowCacheHits\": {}, \"windowCacheMisses\": {}, \"windowDeferredResamples\": {}, \"windowPassDiscarded\": {}, "
                "\"layerGlassDraws\": {}, \"layerCacheHits\": {}, \"layerCacheMisses\": {}, \"layerDeferredResamples\": {}, "
                "\"subsurfaceGlassDraws\": {}, \"subsurfaceCacheHits\": {}, \"subsurfaceCacheMisses\": {}, \"subsurfaceDeferredResamples\": {}, "
                "\"xrayCopies\": {}, \"xrayDeferredResamples\": {}, \"xrayEvictions\": {}, "
                "\"frostRebuilds\": {}, \"contourRebuilds\": {}, \"contrastPasses\": {}, \"contrastReadbacks\": {}, \"contrastGainMin\": {:.3f}, \"contrastGainMax\": {:.3f}, \"blurPasses\": {}, "
                "\"sampledMegapixels\": {:.3f}, \"glassMegapixels\": {:.3f}, \"stageTimersAvgMicroseconds\": {{",
                escapeJSONStrings(monitorLabel(id)), counters.frames, counters.windowGlassDraws, counters.windowOpaqueSkipped,
                counters.windowCacheHits, counters.windowCacheMisses, counters.windowDeferredResamples, counters.windowPassDiscarded,
                counters.layerGlassDraws, counters.layerCacheHits, counters.layerCacheMisses, counters.layerDeferredResamples,
                counters.subsurfaceGlassDraws, counters.subsurfaceCacheHits, counters.subsurfaceCacheMisses, counters.subsurfaceDeferredResamples,
                counters.xrayCopies, counters.xrayDeferredResamples, counters.xrayEvictions,
                counters.frostRebuilds, counters.contourRebuilds, counters.contrastPasses, counters.contrastReadbacks, counters.contrastGainMin,
                counters.contrastGainMax, counters.blurPasses,
                counters.sampledMegapixels, counters.glassMegapixels);

            const auto& stageNanoseconds = stageNanosecondsFor(id);
            for (size_t i = 0; i < STAGE_COUNT; i++) {
                if (i > 0)
                    json += ", ";
                const double avgMicroseconds = (timersOn && timersReady && counters.frames > 0) ?
                    static_cast<double>(stageNanoseconds[i]) / static_cast<double>(counters.frames) / 1000.0 :
                    0.0;
                json += std::format("\"{}\": {:.3f}", STAGE_NAMES[i], avgMicroseconds);
            }
            json += "}}";
        }
        json += "\n  ],\n";
        json += std::format("  \"timersEnabled\": {}, \"timersAvailable\": {}\n}}\n", timersOn ? "true" : "false",
                             timersReady ? "true" : "false");
        return json;
    }

    std::string out = "hyprglass stats\n";

    if (!timersOn)
        out += "  stage timers: off (hg.config({ debug = { timers = true } }))\n";
    else if (!timersReady)
        out += "  stage timers: unavailable (GL_EXT_disjoint_timer_query not supported by this driver)\n";

    if (s_counters.empty())
        out += "  (no frames recorded yet)\n";

    out += std::format(
        "\n  {:<14} {:>8} {:>10} {:>12} {:>9} {:>9} {:>10} {:>9} {:>12} {:>10} {:>10} {:>11} {:>10} {:>12} {:>11} {:>11} {:>10} {:>11} {:>11} {:>10} {:>12} {:>11} {:>11} {:>13} {:>14} {:>14}\n",
        "monitor", "frames", "win_draws", "opaque_skip", "win_hit", "win_miss", "win_defer", "win_disc", "layer_draws", "layer_hit",
        "layer_miss", "layer_defer", "sub_draws", "sub_hit", "sub_miss", "sub_defer", "xray_copy", "xray_defer", "xray_evict", "blur_pass",
        "sampled_mpx", "glass_mpx", "frost_build", "contour_build", "contrast_pass", "contrast_read");

    for (const auto& [id, counters] : s_counters) {
        out += std::format(
            "  {:<14} {:>8} {:>10} {:>12} {:>9} {:>9} {:>10} {:>9} {:>12} {:>10} {:>10} {:>11} {:>10} {:>12} {:>11} {:>11} {:>10} {:>11} {:>11} {:>10} {:>12.2f} {:>11.2f} {:>11} {:>13} {:>14} {:>14}\n",
            monitorLabel(id), counters.frames, counters.windowGlassDraws, counters.windowOpaqueSkipped, counters.windowCacheHits,
            counters.windowCacheMisses, counters.windowDeferredResamples, counters.windowPassDiscarded, counters.layerGlassDraws,
            counters.layerCacheHits, counters.layerCacheMisses, counters.layerDeferredResamples,
            counters.subsurfaceGlassDraws, counters.subsurfaceCacheHits, counters.subsurfaceCacheMisses, counters.subsurfaceDeferredResamples,
            counters.xrayCopies, counters.xrayDeferredResamples, counters.xrayEvictions,
            counters.blurPasses, counters.sampledMegapixels, counters.glassMegapixels, counters.frostRebuilds, counters.contourRebuilds,
            counters.contrastPasses, counters.contrastReadbacks);

        if (counters.frames > 0) {
            const double frames = static_cast<double>(counters.frames);
            out += std::format(
                "  {:<14} per frame: {:.2f} win draws, {:.2f} layer draws, {:.2f} sub draws, {:.2f} blur passes, {:.3f} sampled mpx, {:.3f} glass mpx\n",
                "", static_cast<double>(counters.windowGlassDraws) / frames, static_cast<double>(counters.layerGlassDraws) / frames,
                static_cast<double>(counters.subsurfaceGlassDraws) / frames, static_cast<double>(counters.blurPasses) / frames,
                counters.sampledMegapixels / frames, counters.glassMegapixels / frames);

            if (counters.contrastPasses > 0 || counters.contrastGainMax >= 0.0f)
                out += std::format("  {:<14} gain alpha, last frame: min {:.3f} max {:.3f} (-1: none drawn)\n", "", counters.contrastGainMin,
                                   counters.contrastGainMax);

            if (timersOn && timersReady) {
                const auto& stageNanoseconds = stageNanosecondsFor(id);
                out += std::format("  {:<14} stage timers (avg microseconds/frame):", "");
                for (size_t i = 0; i < STAGE_COUNT; i++) {
                    const double avgMicroseconds = static_cast<double>(stageNanoseconds[i]) / frames / 1000.0;
                    out += std::format(" {}={:.2f}", STAGE_NAMES[i], avgMicroseconds);
                }
                out += "\n";
            }
        }
    }

    return out;
}

// `hyprctl -j hyprglass status` is a contract for shells and scripts: bump it
// when a field is removed, renamed or changes meaning; adding fields keeps it.
constexpr int STATUS_SCHEMA = 1;

struct SFeatureStatus {
    bool             enabled = false;
    std::string_view reason; // empty when the feature is active

    [[nodiscard]] bool active() const noexcept { return reason.empty(); }
};

std::string formatLayerStatus(const std::string& name, const SFeatureStatus& layers, IPC::Socket1::eOutputFormat format) {
    const auto& state    = *g_pGlobalState;
    const bool  included = includesLayerNamespace(name, state.layerNamespaceFilter, state.layerNamespaceExclude);
    const auto  reason   = included ? layers.reason : "not_included";
    const auto  preset   = included ? CGlassLayerSurface::resolvePresetName(&name) : std::string{};

    if (format == IPC::Socket1::eOutputFormat::FORMAT_JSON)
        return std::format(",\n  \"layer\": {{\"namespace\": \"{}\", \"included\": {}, \"preset\": {}, \"active\": {}, \"reason\": {}}}",
                           escapeJSONStrings(name), included ? "true" : "false",
                           included ? std::format("\"{}\"", escapeJSONStrings(preset)) : "null", reason.empty() ? "true" : "false",
                           reason.empty() ? "null" : std::format("\"{}\"", reason));

    return std::format("  layer \"{}\": {}   preset: {}\n", escapeJSONStrings(name), reason.empty() ? "active" : reason,
                       included ? escapeJSONStrings(preset) : "-");
}

std::string formatStatus(IPC::Socket1::eOutputFormat format, std::string_view layerNamespace = {}) {
    // Registered after g_pGlobalState is created and unregistered before it is reset.
    const auto& config = g_pGlobalState->config;

    const bool        shadersFailed  = g_pGlobalState->shaderManager.compileFailed();
    const std::string_view shaders   = shadersFailed ? "failed" : g_pGlobalState->shaderManager.isInitialized() ? "ready" : "pending";
    const bool        protocolActive = ItemHints::active();

    // Same order as the render path: the setting, then the hook, then the shaders.
    auto featureStatus = [&](Config::BOOL* const* enabledValue, bool hooked) {
        SFeatureStatus status;
        status.enabled = enabledValue && **enabledValue;
        if (!status.enabled)
            status.reason = "disabled";
        else if (!hooked)
            status.reason = "hook_missing";
        else if (shadersFailed)
            status.reason = "shaders_failed";
        return status;
    };

    auto windows = featureStatus(config.enabled, true);
    // With enabled = 0, windows tagged hyprglass_enabled still get glass.
    if (!windows.enabled &&
        std::ranges::any_of(g_pGlobalState->decorations, [](const auto& decoration) {
            auto* glassDecoration = decoration.get();
            return glassDecoration && glassDecoration->isGlassEnabled();
        }))
        windows.reason = shadersFailed ? "shaders_failed" : "";

    const auto layers      = featureStatus(config.layersEnabled, g_pGlobalState->renderLayerHook != nullptr);
    auto       subsurfaces = featureStatus(config.subsurfacesEnabled, g_pGlobalState->renderPassAddHook != nullptr);
    // Item glass draws only on windows that have glass themselves.
    if (subsurfaces.active() && !windows.active())
        subsurfaces.reason = "window_glass_off";

    // Popup glass rides on layer glass and on the CRenderPass::add hook.
    SFeatureStatus popups;
    popups.enabled = anyPopupGlassConfigured(config, g_pGlobalState->layerNamespaceSettings);
    if (!popups.enabled)
        popups.reason = "disabled";
    else if (!layers.active())
        popups.reason = layers.reason == "disabled" ? "layers_off" : layers.reason;
    else if (!g_pGlobalState->renderPassAddHook)
        popups.reason = "hook_missing";

    const bool active = windows.active() || layers.active() || subsurfaces.active();
    const auto layer = layerNamespace.empty() ? std::string{} : formatLayerStatus(std::string(layerNamespace), layers, format);

    if (format == IPC::Socket1::eOutputFormat::FORMAT_JSON) {
        auto featureJson = [](const SFeatureStatus& status) {
            return std::format("{{\"enabled\": {}, \"active\": {}, \"reason\": {}}}", status.enabled ? "true" : "false", status.active() ? "true" : "false",
                               status.active() ? std::string("null") : std::format("\"{}\"", status.reason));
        };
        return std::format("{{\n  \"schema\": {}, \"version\": \"{}\", \"versionCheck\": \"{}\", \"active\": {}, \"shaders\": \"{}\", \"itemProtocol\": {},\n"
                           "  \"features\": {{\n    \"windows\": {},\n    \"layers\": {},\n    \"popups\": {},\n    \"subsurfaces\": {}\n  }}{}\n}}\n",
                           STATUS_SCHEMA, escapeJSONStrings(std::string(PLUGIN_VERSION)), g_pGlobalState->versionCheck, active ? "true" : "false", shaders,
                           protocolActive ? "true" : "false", featureJson(windows), featureJson(layers), featureJson(popups), featureJson(subsurfaces), layer);
    }

    auto featureText = [](const SFeatureStatus& status) {
        if (status.active())
            return std::string("on");
        if (status.reason == "disabled")
            return std::string("off");
        std::string text{status.reason};
        std::ranges::replace(text, '_', ' ');
        return text;
    };

    std::string out = std::format("hyprglass {}: {}\n", PLUGIN_VERSION, active ? "active" : "inactive");
    out += std::format("  version check: {}\n", g_pGlobalState->versionCheck);
    out += std::format("  shaders: {}\n", shaders);
    out += std::format("  windows: {}   layers: {}   popups: {}   subsurfaces: {}\n", featureText(windows), featureText(layers), featureText(popups), featureText(subsurfaces));
    out += std::format("  hyprglass_item_v1 protocol: {}\n", protocolActive ? "active" : "inactive");
    out += layer;
    return out;
}

SP<IPC::Socket1::SCommand> s_command;

} // namespace

void recordFrame(MONITORID monitor) {
    auto& counters = countersFor(monitor);
    counters.contrastGainMin = counters.frameGainMax >= 0.0f ? counters.frameGainMin : -1.0f;
    counters.contrastGainMax = counters.frameGainMax;
    counters.frameGainMin    = 2.0f;
    counters.frameGainMax    = -1.0f;
    counters.frames++;
}

void recordWindowGlassDraw(MONITORID monitor) {
    countersFor(monitor).windowGlassDraws++;
}

void recordWindowOpaqueSkipped(MONITORID monitor) {
    countersFor(monitor).windowOpaqueSkipped++;
}

void recordWindowCacheHit(MONITORID monitor) {
    countersFor(monitor).windowCacheHits++;
}

void recordWindowCacheMiss(MONITORID monitor) {
    countersFor(monitor).windowCacheMisses++;
}

void recordWindowDeferredResample(MONITORID monitor) {
    countersFor(monitor).windowDeferredResamples++;
}

void recordWindowPassDiscarded(MONITORID monitor) {
    countersFor(monitor).windowPassDiscarded++;
}

void recordLayerGlassDraw(MONITORID monitor) {
    countersFor(monitor).layerGlassDraws++;
}

void recordLayerCacheHit(MONITORID monitor) {
    countersFor(monitor).layerCacheHits++;
}

void recordLayerCacheMiss(MONITORID monitor) {
    countersFor(monitor).layerCacheMisses++;
}

void recordLayerDeferredResample(MONITORID monitor) {
    countersFor(monitor).layerDeferredResamples++;
}

void recordSubsurfaceGlassDraw(MONITORID monitor) {
    countersFor(monitor).subsurfaceGlassDraws++;
}

void recordSubsurfaceCacheHit(MONITORID monitor) {
    countersFor(monitor).subsurfaceCacheHits++;
}

void recordSubsurfaceCacheMiss(MONITORID monitor) {
    countersFor(monitor).subsurfaceCacheMisses++;
}

void recordSubsurfaceDeferredResample(MONITORID monitor) {
    countersFor(monitor).subsurfaceDeferredResamples++;
}

void recordXrayCopy(MONITORID monitor) {
    countersFor(monitor).xrayCopies++;
}

void recordXrayDeferredResample(MONITORID monitor) {
    countersFor(monitor).xrayDeferredResamples++;
}

void recordXrayEvict(MONITORID monitor) {
    countersFor(monitor).xrayEvictions++;
}

void recordFrostRebuild(MONITORID monitor) {
    countersFor(monitor).frostRebuilds++;
}

void recordContourRebuild(MONITORID monitor) {
    countersFor(monitor).contourRebuilds++;
}

void recordContrastPass(MONITORID monitor) {
    countersFor(monitor).contrastPasses++;
}

void recordContrastReadback(MONITORID monitor) {
    countersFor(monitor).contrastReadbacks++;
}

void recordContrastGain(MONITORID monitor, float lowest, float highest) {
    auto& counters = countersFor(monitor);
    counters.frameGainMin = std::min(counters.frameGainMin, lowest);
    counters.frameGainMax = std::max(counters.frameGainMax, highest);
}

void recordBlurPasses(MONITORID monitor, uint64_t passes) {
    countersFor(monitor).blurPasses += passes;
}

void recordStateDesync(const char* what) {
    static std::chrono::steady_clock::time_point lastNotification{};
    const auto now = std::chrono::steady_clock::now();
    if (now - lastNotification < std::chrono::seconds(2))
        return;
    lastNotification = now;
    HyprlandAPI::addNotification(PHANDLE, std::format("hyprglass: GL state drift, {}", what), CHyprColor{1.0, 0.4, 0.2, 1.0}, 3000);
}

void recordSampledPixels(MONITORID monitor, double pixels) {
    countersFor(monitor).sampledMegapixels += pixels / 1'000'000.0;
}

void recordGlassPixels(MONITORID monitor, double pixels) {
    countersFor(monitor).glassMegapixels += pixels / 1'000'000.0;
}

void resetCounters() {
    s_counters.clear();
    s_stageNanoseconds.clear();
}

void registerHyprCtlCommand(HANDLE handle) {
    s_command = HyprlandAPI::registerHyprCtlCommand(handle, IPC::Socket1::SCommand{
        .name    = "hyprglass",
        .match   = IPC::Socket1::COMMAND_MATCH_PREFIX,
        .handler = [](const IPC::Socket1::SRequest& hyprCtlRequest) -> IPC::Socket1::SResponse {
            const auto format = hyprCtlRequest.format;
            const auto& request = hyprCtlRequest.command;
            std::string_view rest{request};
            constexpr std::string_view PREFIX = "hyprglass";
            if (rest.starts_with(PREFIX))
                rest.remove_prefix(PREFIX.size());
            while (!rest.empty() && rest.front() == ' ')
                rest.remove_prefix(1);

            if (rest == "stats")
                return formatStats(format);

            if (rest == "stats reset") {
                resetCounters();
                return format == IPC::Socket1::eOutputFormat::FORMAT_JSON ? "{\"ok\": true}\n" : "hyprglass: counters reset\n";
            }

            if (rest == "items")
                return formatItems(format);

            if (rest == "status")
                return formatStatus(format);

            constexpr std::string_view STATUS_LAYER = "status ";
            if (rest.starts_with(STATUS_LAYER) && rest.size() > STATUS_LAYER.size())
                return formatStatus(format, rest.substr(STATUS_LAYER.size()));

            return "hyprglass: usage: hyprctl hyprglass <status [namespace]|stats [reset]|items>  (add -j for JSON, e.g. hyprctl -j hyprglass status)\n";
        },
    });
}

void unregisterHyprCtlCommand(HANDLE handle) {
    if (!s_command)
        return;
    HyprlandAPI::unregisterHyprCtlCommand(handle, s_command);
    s_command.reset();
}

void shutdown() {
    // No bracket should still be open here; end one defensively rather than deleting an active query.
    if (s_queryActive) {
        glEndQuery(GL_TIME_ELAPSED_EXT);
        s_queryActive = false;
    }

    for (auto& ring : s_queryRings) {
        for (auto& query : ring.queries) {
            if (query != 0)
                glDeleteQueries(1, &query);
        }
        ring.queries.fill(0);
        ring.pending.fill(false);
    }
}

CScopedStageTimer::CScopedStageTimer(Render::CRenderContext& ctx, EStage stage) : m_stage(stage) {
    if (!timersEnabledByConfig() || !timerExtensionAvailable() || s_queryActive)
        return;

    auto& ring = s_queryRings[static_cast<size_t>(stage)];
    drainStage(stage); // opportunistically free up any slots that just finished

    int slot = -1;
    for (int i = 0; i < QUERY_RING_SIZE; i++) {
        const int candidate = (ring.nextSlot + i) % QUERY_RING_SIZE;
        if (!ring.pending[candidate]) {
            slot = candidate;
            break;
        }
    }
    // Ring still full of unread results: skip this frame's sample for this
    // stage rather than stalling on the GPU to free one up.
    if (slot < 0)
        return;

    if (ring.queries[slot] == 0)
        glGenQueries(1, &ring.queries[slot]);

    // Captured now, not at drain time (see SStageQueryRing::monitor) — this
    // bracket always wraps GL work for whichever monitor is currently being
    // rendered.
    MONITORID monitorId = -1; // -1 mirrors Hyprland's own MONITOR_INVALID
    if (const auto monitor = ctx.m_data.pMonitor.lock())
        monitorId = monitor->m_id;
    ring.monitor[slot] = monitorId;

    glBeginQuery(GL_TIME_ELAPSED_EXT, ring.queries[slot]);
    ring.nextSlot = (slot + 1) % QUERY_RING_SIZE;

    m_slot        = slot;
    m_active      = true;
    s_queryActive = true;
}

CScopedStageTimer::~CScopedStageTimer() {
    if (!m_active)
        return;

    glEndQuery(GL_TIME_ELAPSED_EXT);
    s_queryRings[static_cast<size_t>(m_stage)].pending[m_slot] = true;
    s_queryActive                                              = false;
}

} // namespace Diagnostics
