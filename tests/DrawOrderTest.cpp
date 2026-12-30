// Checks of DrawOrder against a replay of Hyprland's window passes: no framework, no Hyprland, no GL.
// Runs every check and exits non-zero if any failed.
#include "DrawOrder.hpp"

#include <algorithm>
#include <cstdio>
#include <random>
#include <string>
#include <utility>
#include <vector>

using namespace DrawOrder;

namespace {

int s_failures = 0;

void check(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "ok    " : "FAILED", what);
    if (!ok)
        s_failures++;
}

// ── replay of Hyprland 11cbc6c5, src/render/Renderer.cpp ────────────────────
// renderWorkspaceWindows(), renderAllClientsForWorkspace() and shouldRenderWindow()
// in the steady state: no fullscreen, no animation. It uses nothing of DrawOrder.

constexpr int HERE = 0; // the monitor being rendered

struct SReplayWorkspace {
    int  monitor = HERE;
    bool special = false;
    bool visible = false; // active on its monitor
};

struct SReplayWindow {
    bool floating    = false;
    bool pinnedState = false;
    bool hasPopup    = false;
    int  workspace   = 0;
    int  monitor     = HERE;
};

struct SScene {
    std::vector<SReplayWorkspace> workspaces; // in Hyprland's workspace list order
    std::vector<SReplayWindow>    windows;    // in Hyprland's window list order
    int                           focused       = -1;
    int                           activeRegular = 0;
    int                           activeSpecial = -1; // the special workspace open on HERE
};

enum class EDraw { GLASS, MAIN, POPUP };

struct SDraw {
    EDraw kind;
    int   window;
};

bool shouldRender(const SScene& scene, const SReplayWindow& window) {
    const auto& workspace = scene.workspaces[window.workspace];
    if (window.pinnedState)
        return true;
    if (workspace.monitor == HERE && !workspace.visible)
        return false;
    if (window.monitor == HERE)
        return true;
    if (!workspace.visible)
        return false;
    if (window.floating)
        return true;
    return scene.activeSpecial == window.workspace;
}

// the glass is a DECORATION_LAYER_BOTTOM decoration: drawn by the main pass, under the surfaces
void drawMain(std::vector<SDraw>& draws, int window) {
    draws.push_back({EDraw::GLASS, window});
    draws.push_back({EDraw::MAIN, window});
}

void drawPopup(std::vector<SDraw>& draws, const SScene& scene, int window) {
    if (scene.windows[window].hasPopup)
        draws.push_back({EDraw::POPUP, window});
}

void renderWorkspaceWindows(std::vector<SDraw>& draws, const SScene& scene, int workspaceIndex) {
    const auto&       pass    = scene.workspaces[workspaceIndex];
    const int         count   = static_cast<int>(scene.windows.size());
    std::vector<bool> listed(count);
    for (int i = 0; i < count; i++)
        listed[i] = shouldRender(scene, scene.windows[i]);

    const auto ofThisPass = [&](int i) { return scene.workspaces[scene.windows[i].workspace].special == pass.special; };

    // tiled main surfaces, the focused window last
    int last = -1;
    for (int i = 0; i < count; i++) {
        if (!listed[i] || scene.windows[i].floating || !ofThisPass(i))
            continue;
        if (i == scene.focused) {
            last = i;
            continue;
        }
        drawMain(draws, i);
        listed[i] = false; // w.reset() in MONITOR mode
    }
    if (last >= 0)
        drawMain(draws, last);

    // tiled popups: only of the windows the loop above did not reset
    for (int i = 0; i < count; i++) {
        if (!listed[i] || scene.windows[i].floating || !ofThisPass(i))
            continue;
        drawPopup(draws, scene, i);
        listed[i] = false;
    }

    // floating, main and popups together
    for (int i = 0; i < count; i++) {
        const auto& window = scene.windows[i];
        if (!listed[i] || !window.floating || window.pinnedState || !ofThisPass(i))
            continue;
        if (pass.special && window.monitor != pass.monitor)
            continue;
        drawMain(draws, i);
        drawPopup(draws, scene, i);
    }
}

std::vector<SDraw> renderAllClients(const SScene& scene) {
    std::vector<SDraw> draws;
    renderWorkspaceWindows(draws, scene, scene.activeRegular);
    for (int i = 0; i < static_cast<int>(scene.workspaces.size()); i++) {
        if (scene.workspaces[i].special && scene.workspaces[i].visible)
            renderWorkspaceWindows(draws, scene, i);
    }
    // pinned always above
    for (int i = 0; i < static_cast<int>(scene.windows.size()); i++) {
        const auto& window = scene.windows[i];
        if (!window.pinnedState || !window.floating || !shouldRender(scene, window))
            continue;
        drawMain(draws, i);
        drawPopup(draws, scene, i);
    }
    return draws;
}

// ── random scenes ───────────────────────────────────────────────────────────

SScene randomScene(std::mt19937& rng) {
    const auto chance = [&rng](int percent) { return static_cast<int>(rng() % 100) < percent; };

    // the regular workspace active here, one hidden here, the one active next door
    SScene scene;
    scene.workspaces = {{HERE, false, true}, {HERE, false, false}, {1, false, true}};
    // two special workspaces, one per monitor, in either list order
    SReplayWorkspace hereSpecial{HERE, true, chance(60)}, thereSpecial{1, true, chance(40)};
    const bool       swapped = chance(50);
    scene.workspaces.push_back(swapped ? thereSpecial : hereSpecial);
    scene.workspaces.push_back(swapped ? hereSpecial : thereSpecial);
    const int hereIndex = swapped ? 4 : 3;
    scene.activeSpecial = hereSpecial.visible ? hereIndex : -1;

    const int count = 2 + static_cast<int>(rng() % 6);
    for (int i = 0; i < count; i++) {
        SReplayWindow window;
        window.floating    = chance(45);
        window.workspace   = static_cast<int>(rng() % scene.workspaces.size());
        window.hasPopup    = chance(50);
        window.monitor     = scene.workspaces[window.workspace].monitor;
        window.pinnedState = !scene.workspaces[window.workspace].special && chance(window.floating ? 25 : 3);
        // only a floating window on a visible workspace can sit on the other monitor
        if (window.floating && scene.workspaces[window.workspace].visible && chance(20))
            window.monitor = 1 - window.monitor;
        scene.windows.push_back(window);
    }
    // only a window on screen can hold the focus
    const int candidate = static_cast<int>(rng() % count);
    const bool onScreen = scene.workspaces[scene.windows[candidate].workspace].visible || scene.windows[candidate].pinnedState;
    scene.focused       = onScreen && chance(90) ? candidate : -1;
    return scene;
}

SWindow asDrawOrderWindow(const SScene& scene, int index, bool popup) {
    const auto& window = scene.windows[index];
    return SWindow{
        .pinned    = window.pinnedState && window.floating,
        .floating  = window.floating,
        .special   = scene.workspaces[window.workspace].special,
        .focused   = scene.focused == index,
        .popup     = popup,
        .workspace = &scene.workspaces[window.workspace],
        .index     = static_cast<size_t>(index),
    };
}

std::string describe(const SScene& scene, int surface, bool popup, int glass) {
    std::string text = "surface " + std::to_string(surface) + (popup ? " popup" : " main") + ", glass " + std::to_string(glass) +
        ", focused " + std::to_string(scene.focused) + ", windows:";
    for (const auto& w : scene.windows) {
        const auto& ws = scene.workspaces[w.workspace];
        text += std::string(" [") + (w.floating ? "float" : "tiled") + (w.pinnedState ? " pinned" : "") + (ws.special ? " special" : "") +
            " ws" + std::to_string(w.workspace) + (ws.visible ? "" : " hidden") + " mon" + std::to_string(w.monitor) + "]";
    }
    return text;
}

void replayAgainstHyprland() {
    std::mt19937 rng(20261225);
    int          unsound = 0, imprecise = 0;
    int          pairs = 0, saidAfter = 0, saidBefore = 0, withTwoSpecials = 0, popupPairs = 0;
    std::string  firstUnsound, firstImprecise;

    for (int round = 0; round < 200000; round++) {
        const SScene scene    = randomScene(rng);
        const auto   draws    = renderAllClients(scene);
        const int    count    = static_cast<int>(scene.windows.size());
        const auto   specials = std::ranges::count_if(scene.workspaces, [](const auto& ws) { return ws.special && ws.visible; });
        // the plugin does not ask DrawOrder otherwise (plainDrawOrder())
        const bool plain = specials < 2;

        for (int glass = 0; glass < count; glass++) {
            int lastGlass = -1;
            for (int d = 0; d < static_cast<int>(draws.size()); d++) {
                if (draws[d].window == glass && draws[d].kind == EDraw::GLASS)
                    lastGlass = d;
            }
            if (lastGlass < 0)
                continue; // never drawn, nothing to sample

            for (int surface = 0; surface < count; surface++) {
                if (surface == glass)
                    continue;
                for (const bool popup : {false, true}) {
                    if (popup && !scene.windows[surface].hasPopup)
                        continue;

                    int firstSurface = -1;
                    for (int d = 0; d < static_cast<int>(draws.size()) && firstSurface < 0; d++) {
                        if (draws[d].window == surface && draws[d].kind == (popup ? EDraw::POPUP : EDraw::MAIN))
                            firstSurface = d;
                    }
                    const bool bothSpecial = scene.workspaces[scene.windows[surface].workspace].special && scene.workspaces[scene.windows[glass].workspace].special;
                    const bool said        = drawnAfter(asDrawOrderWindow(scene, surface, popup), asDrawOrderWindow(scene, glass, false));
                    const bool allAfter    = firstSurface < 0 || firstSurface > lastGlass;

                    pairs++;
                    said ? saidAfter++ : saidBefore++;
                    popupPairs += popup;
                    withTwoSpecials += !plain;

                    // two special windows are drawn once per visible special workspace: not asked
                    if (said && !allAfter && (plain || !bothSpecial)) {
                        if (!unsound++)
                            firstUnsound = describe(scene, surface, popup, glass);
                    }
                    if (plain && !said && firstSurface >= 0 && allAfter) {
                        if (!imprecise++)
                            firstImprecise = describe(scene, surface, popup, glass);
                    }
                }
            }
        }
    }

    std::printf("       replay: %d pairs (%d popup, %d with two specials), after=%d, not after=%d\n", pairs, popupPairs, withTwoSpecials, saidAfter,
                saidBefore);
    if (unsound)
        std::printf("       %d unsound, first: %s\n", unsound, firstUnsound.c_str());
    if (imprecise)
        std::printf("       %d imprecise, first: %s\n", imprecise, firstImprecise.c_str());
    check(pairs > 100000 && saidAfter > 10000 && saidBefore > 10000 && popupPairs > 10000 && withTwoSpecials > 10000, "the replay covers both answers, popups and two specials");
    check(unsound == 0, "replay: what is said to come after is never drawn before the glass");
    check(imprecise == 0, "replay: with a plain draw order, what only comes after the glass is said so");
}

} // namespace

int main() {
    // zwlr_layer_shell_v1: background 0, bottom 1, top 2, overlay 3
    check(layerPlane(0) == EPlane::BACKGROUND && layerPlane(1) == EPlane::BOTTOM && layerPlane(2) == EPlane::TOP && layerPlane(3) == EPlane::OVERLAY,
          "each layer-shell level has its plane");
    // renderAllClientsForWorkspace(): background, bottom, the windows, top, overlay, then layer popups
    check(layerPlane(0) < layerPlane(1) && layerPlane(1) < EPlane::WINDOWS && EPlane::WINDOWS < layerPlane(2) && layerPlane(2) < layerPlane(3) &&
              layerPlane(3) < EPlane::LAYER_POPUP,
          "the planes order back to front as Hyprland draws them");

    const int wsA = 0, wsB = 0, wsC = 0;
    const auto tiled    = [&](size_t index) { return SWindow{.workspace = &wsA, .index = index}; };
    const auto floating = [&](size_t index) { return SWindow{.floating = true, .workspace = &wsA, .index = index}; };
    const auto pinned   = [&](size_t index) { return SWindow{.pinned = true, .floating = true, .workspace = &wsA, .index = index}; };
    const auto onSpecial = [](SWindow window, const void* workspace) {
        window.special   = true;
        window.workspace = workspace;
        return window;
    };
    const auto focused = [](SWindow window) {
        window.focused = true;
        return window;
    };
    const auto popupOf = [](SWindow window) {
        window.popup = true;
        return window;
    };

    // pinned: a pass of its own after every other window
    check(drawnAfter(pinned(0), floating(9)) && drawnAfter(pinned(0), tiled(9)) && drawnAfter(pinned(0), focused(tiled(9))) &&
              drawnAfter(pinned(0), onSpecial(floating(9), &wsB)),
          "a pinned window is drawn after every unpinned one");
    check(!drawnAfter(floating(9), pinned(0)) && !drawnAfter(focused(tiled(9)), pinned(0)) && !drawnAfter(popupOf(tiled(9)), pinned(0)) &&
              !drawnAfter(onSpecial(floating(9), &wsB), pinned(0)),
          "nothing unpinned is drawn after a pinned window");
    check(drawnAfter(pinned(2), pinned(1)) && !drawnAfter(pinned(1), pinned(2)), "pinned windows go by list order");

    // special workspaces
    check(drawnAfter(onSpecial(tiled(0), &wsB), tiled(9)) && drawnAfter(onSpecial(tiled(0), &wsB), floating(9)),
          "a special window is drawn after every regular one, floating ones too");
    check(!drawnAfter(floating(9), onSpecial(tiled(0), &wsB)) && !drawnAfter(popupOf(focused(tiled(9))), onSpecial(tiled(0), &wsB)),
          "a regular window is never drawn after a special one");
    check(!drawnAfter(onSpecial(floating(9), &wsB), onSpecial(tiled(0), &wsC)) && !drawnAfter(onSpecial(floating(9), &wsB), onSpecial(floating(0), &wsC)) &&
              !drawnAfter(popupOf(onSpecial(tiled(9), &wsB)), onSpecial(tiled(0), &wsC)) &&
              !drawnAfter(focused(onSpecial(tiled(9), &wsB)), onSpecial(tiled(0), &wsC)),
          "two different special workspaces: no order is claimed");
    check(drawnAfter(onSpecial(floating(0), &wsB), onSpecial(tiled(9), &wsB)) && !drawnAfter(onSpecial(tiled(9), &wsB), onSpecial(floating(0), &wsB)) &&
              drawnAfter(onSpecial(tiled(5), &wsB), onSpecial(tiled(4), &wsB)),
          "one special workspace orders as a regular one does");

    // floating over tiled, by list order among themselves
    check(drawnAfter(floating(0), tiled(9)) && drawnAfter(floating(0), focused(tiled(9))), "a floating window is drawn after every tiled one");
    check(!drawnAfter(tiled(9), floating(0)) && !drawnAfter(focused(tiled(9)), floating(0)) && !drawnAfter(popupOf(tiled(9)), floating(0)),
          "no tiled surface, popup or focused, is drawn after a floating window");
    check(drawnAfter(floating(3), floating(2)) && !drawnAfter(floating(2), floating(3)), "floating windows go by list order");
    check(!drawnAfter(focused(floating(1)), floating(2)) && drawnAfter(floating(2), focused(floating(1))), "focus does not reorder floating windows");
    check(!drawnAfter(popupOf(floating(1)), floating(2)), "a floating window's popup stays under a later floating window");

    // tiled: main surfaces by list order, the focused one last, then popups
    check(drawnAfter(tiled(3), tiled(2)) && !drawnAfter(tiled(2), tiled(3)), "tiled windows go by list order");
    check(drawnAfter(focused(tiled(0)), tiled(9)), "the focused tiled window is drawn after the other tiled ones");
    check(!drawnAfter(tiled(9), focused(tiled(0))), "no other tiled window is drawn after the focused one");
    check(drawnAfter(popupOf(tiled(0)), tiled(9)) && drawnAfter(popupOf(tiled(0)), focused(tiled(9))),
          "a tiled window's popup is drawn after every tiled main surface");

    replayAgainstHyprland();

    if (s_failures)
        std::printf("%d check(s) failed\n", s_failures);
    else
        std::printf("all checks passed\n");
    return s_failures ? 1 : 0;
}
