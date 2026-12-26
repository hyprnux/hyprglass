#pragma once

#include <hyprutils/math/Box.hpp>
#include <hyprutils/math/Vector2D.hpp>
#include <optional>

// Which monitors a glass box really lands on. Pure box maths, so tests reach it.
namespace MonitorReach {

// True when some of `box`, relative to a monitor's origin, lies on a monitor of this size.
[[nodiscard]] inline bool reaches(const Hyprutils::Math::CBox& box, const Hyprutils::Math::Vector2D& size) {
    return box.w > 0.0 && box.h > 0.0 && box.x < size.x && box.y < size.y && box.x + box.w > 0.0 && box.y + box.h > 0.0;
}

// The part of `monitor` a glass over `box` can sample: the box padded, cut to the monitor,
// all in layout coordinates. Nullopt when none of the glass is on that monitor.
[[nodiscard]] inline std::optional<Hyprutils::Math::CBox> sampledArea(const Hyprutils::Math::CBox& box, const Hyprutils::Math::CBox& monitor,
                                                                      double padding) {
    if (!reaches(Hyprutils::Math::CBox{box.x - monitor.x, box.y - monitor.y, box.w, box.h}, monitor.size()))
        return std::nullopt;

    return box.copy().expand(padding).intersection(monitor);
}

} // namespace MonitorReach
