#pragma once

#include <cstddef>
#include <cstdint>

// What Hyprland draws after what in one monitor's frame (renderAllClientsForWorkspace()):
// a surface drawn after a glass can never be in that glass's sample. Pure, so tests reach it.
namespace DrawOrder {

// Back to front. WINDOWS holds every window pass, ordered by drawnAfter().
enum class EPlane { BACKGROUND, BOTTOM, WINDOWS, TOP, OVERLAY, LAYER_POPUP };

// zwlr_layer_shell_v1 levels: background 0, bottom 1, top 2, overlay 3.
[[nodiscard]] constexpr EPlane layerPlane(uint32_t level) noexcept {
    switch (level) {
        case 0: return EPlane::BACKGROUND;
        case 1: return EPlane::BOTTOM;
        case 2: return EPlane::TOP;
        default: return EPlane::OVERLAY;
    }
}

struct SWindow {
    bool        pinned    = false; // pinned and floating: a pass of its own, after every other window
    bool        floating  = false;
    bool        special   = false; // on a special workspace: drawn after the regular one
    bool        focused   = false; // the focused tiled window is drawn after the other tiled ones
    bool        popup     = false; // the surface is one of the window's popups
    const void* workspace = nullptr; // identity only
    size_t      index     = 0;       // position in Hyprland's window list, later is drawn later
};

// True only when `surface`, a surface of one window, is certainly drawn after the glass of
// another window. Does not hold under a fullscreen window, which has a pass order of its own.
[[nodiscard]] constexpr bool drawnAfter(const SWindow& surface, const SWindow& glass) noexcept {
    if (surface.pinned != glass.pinned)
        return surface.pinned;
    if (surface.pinned)
        return surface.index > glass.index;
    if (surface.special != glass.special)
        return surface.special;
    if (surface.special && surface.workspace != glass.workspace)
        return false; // two special workspaces: their order is not tracked here
    if (surface.floating != glass.floating)
        return surface.floating;
    if (surface.floating)
        return surface.index > glass.index;
    // tiled: every popup follows every main surface, and the focused window comes last
    if (surface.popup || surface.focused)
        return true;
    return !glass.focused && surface.index > glass.index;
}

} // namespace DrawOrder
