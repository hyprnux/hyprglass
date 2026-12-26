#pragma once

#include <hyprland/src/workspace/HLWorkspace.hpp>
#include <hyprland/src/state/WorkspaceState.hpp>

// Shared by CGlassLayerSurface::sampleAndRedirect and
// CGlassDecoration::wantsBackgroundResample: a workspace slide or fade moves
// the whole scene behind a still glass surface without changing the surface's
// own geometry, so neither path's own move/resize check would ever see it.
namespace WorkspaceAnimation {

// Scans every workspace of the monitor, not its active/special pointers: the
// special pointer is already cleared while the old workspace animates away.
[[nodiscard]] inline bool anyWorkspaceAnimating(PHLMONITOR monitor) {
    for (const auto& ws : State::workspaceState()->workspaces()) {
        if (ws->m_monitor != monitor)
            continue;
        if (ws->m_renderOffset->isBeingAnimated() || ws->m_alpha->isBeingAnimated())
            return true;
    }

    return false;
}

// Every special workspace with alpha left gets its own pass over the same window
// list on every monitor, and no render stage names the workspace a pass is drawing.
[[nodiscard]] inline int visibleSpecialWorkspaces(const PHLWORKSPACE& except = nullptr) {
    int visible = 0;
    for (const auto& ref : State::workspaceState()->workspaces()) {
        const auto ws = ref.lock();
        if (ws && ws != except && ws->type() == Workspace::eWorkspaceType::SPECIAL && ws->m_alpha->value() > 0.f)
            ++visible;
    }

    return visible;
}

} // namespace WorkspaceAnimation
