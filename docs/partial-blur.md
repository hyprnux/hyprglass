# Partial blur

Developer reference for how a window's glass follows a small change behind it. Back to the [README](../README.md).

A window's glass keeps its sample: the backdrop, read from the frame and blurred. When something small changes behind the window (a widget, a video in a corner), only the part of the sample that the change can reach is read and blurred again, and only the part of the screen that shows it is redrawn. The picture is the one a whole blur would give.

## The areas

The maths is in `src/PartialBlur.hpp`, with no Hyprland and no GL, so tests reach it. From the changed area:

| Area | What it is |
|---|---|
| `output` | Texels the blur can change: the changed area, grown by the blur's reach |
| `input` | Texels that need the unblurred backdrop to compute `output`: grown by the reach once more |
| `source` | Framebuffer pixels `input` is read from. All of them must be redrawn in the same frame: elsewhere the framebuffer still holds the previous glass |
| `shown` | Framebuffer pixels where the glass can look different: `output`, grown by how far the glass shader bends its reads |
| `screen` | What is damaged: `source` and `shown` |

The changed area is the damage of the surface's commit, 2 logical pixels wider for scaled content, and wider by the reach of Hyprland's own blur when `decoration:blur` is on: a surface it blurs may lie in between. It is read from the states on their way to the commit: by the time the commit is announced, Hyprland has consumed a dmabuf's. A rotated or cropped buffer counts as changed all over, because Hyprland misplaces its damage. A client that reports its whole surface as damaged gets that whole surface blurred again.

The blur's reach is the reach of one pass times the number of passes, so it follows `blur_strength` and `blur_iterations`. The shader's reach follows `refraction_strength`, `chromatic_aberration`, `lens_distortion`, `edge_height` and `edge_thickness`.

The sample holds blurred texels, so the unblurred `input` goes to a framebuffer of its own. The passes run between that one and the usual temporary one, each clipped to what the later ones read, and only the last writes the sample.

## Glass over glass

A changed area makes the glass above it look different a little farther out. Another glass over that one, of a window or a layer, is told of the larger area, and so on up the stack (`markWindowGlass()` in `src/BackgroundDamageObserver.cpp`). Glass that is not drawn, on a hidden workspace for example, passes nothing on.

## When the whole sample is taken again

- The window or its workspace moves, the scene changes (windows opened, closed, restacked), or a setting that the sample depends on changes
- The change covers most of the sample
- `frost`, `self_sample`, x-ray, or an `adaptive_mode` other than `pixel` is in use: each reads or builds the sample as a whole
- Layer glass under the windows changed, or subsurface items are in use: their glass is always blurred whole
- One second has passed since the last whole sample when a change comes, or since the last partial blur when none does. Some changes come with no commit (a border that fades behind the glass), and a whole sample picks them up. Until then the refreshed part can show such a change and the rest not yet: an endlessly animated border behind the glass is up to a second late there. After the last whole sample a still screen draws nothing

Layer and subsurface item glass always takes whole samples.

## Counters

In `hyprctl hyprglass stats`, `win_area` counts the `win_miss` resamples that were partial. `blur_pass` counts passes whatever their size; `blurred_mpx` is the area they wrote.
