# Text contrast

Reference for the adaptive contrast options. Usage and an example are in the [README](../README.md#text-contrast).

## Modes

`adaptive_mode` picks how the glass keeps text readable.

- `"pixel"` (default): nothing is laid over the glass and `adaptive_contrast` does nothing. Only `adaptive_dim` and `adaptive_boost` act, pixel by pixel
- `"uniform"`: one layer of the theme's `adaptive_color`, mixed toward `accent_color` by `accent_mix`, over the whole surface. Behind a dark wallpaper the glass stays as its style sets it; slide the window over something bright and the layer comes over the glass until the text reaches `adaptive_contrast`
- `"local"`: the layer, and `adaptive_dim` and `adaptive_boost`, follow a soft low-resolution map of the backdrop instead of each pixel or the whole surface. The layer is strongest over the bright or dark area that needs it and fades out over `adaptive_spread` pixels around it

`adaptive_contrast = 0` lays nothing over, whatever the mode.

```lua
hg.preset("terminal", { inherits = "clear", adaptive_mode = "uniform", adaptive_contrast = 4.5 })
hg.preset("accented", { inherits = "clear", adaptive_mode = "uniform", adaptive_contrast = 4.5, accent_color = 0x3584e4ff, accent_mix = 0.15 })
hg.preset("map", { inherits = "clear", adaptive_mode = "local", adaptive_contrast = 4.5, adaptive_spread = 300 })
```

## How the target is reached

The target is a WCAG contrast ratio, from 1 to 21, between the text color and what the glass shows over the backdrop.

- `3` is enough for large text, `4.5` is the usual minimum for body text, `7` the strict one
- The layer gets as strong as needed and no more
- `"uniform"` works on the worst part of the surface: one bright patch strengthens the whole layer, evenly
- `"local"` does so per region: each region gets the layer it needs, and the layer fades over `adaptive_spread` pixels around it
- The style's own tint is left as it is; the layer comes on top of it
- With `adaptive_dim` and `adaptive_boost` at `0` the layer alone does the work

The layer's alpha goes from `adaptive_floor` to `adaptive_ceiling`. When the target cannot be reached, the layer goes to `adaptive_ceiling`, unless that shows the worst part no better than `adaptive_floor` does: then it stays at the floor.

What is measured: `"uniform"` reduces the backdrop behind the glass to an 8 x 8 grid of mean colors; `"local"` uses about one cell per 100 logical pixels, at most 32 per axis and 256 in all. A cell that is less than 5% on the screen does not count.

## Options

| Option | Default | Range | Description |
|---|---|---|---|
| `adaptive_mode` | `"pixel"` | `"pixel"`, `"uniform"`, `"local"` | How the glass keeps text readable, see [Modes](#modes) |
| `adaptive_contrast` | `0.0` | 0-21 (clamped) | With `"uniform"` or `"local"`: the layer gets as strong as needed for the text color to reach this contrast ratio (WCAG) over the worst part behind the surface (`"local"`: behind each region). `0` off |
| `adaptive_spread` | `200.0` | 16-2000 (clamped) | With `"local"`: the distance in pixels over which the layer fades around a bright or dark area |
| `adaptive_floor` | `0.0` | 0.0-1.0 (clamped) | The least `adaptive_color` laid over the glass, whatever `adaptive_mode`. `0` lays nothing over; above `0` every surface gets at least that much, flat, without measuring anything |
| `adaptive_ceiling` | `0.9` | 0.0-1.0 (clamped) | The most `adaptive_color` the layer lays over the glass. Under `adaptive_floor` it counts as the floor |
| `text_color` | dark `0xf5f5faff`, light `0x0f0f17ff` | 0xRRGGBBAA, alpha unused | The text color `adaptive_contrast` measures against. Set it when the surface does not use the theme text |
| `adaptive_color` | dark `0x0f0f17ff`, light `0xf5f5faff` | 0xRRGGBBAA, alpha unused | The color of the layer laid over the glass, mixed toward `accent_color` by `accent_mix`. Set it to the color of the surface the text is read on: the layer fades the glass toward it |
| `accent_color` | none | 0xRRGGBBAA, alpha unused | The color `adaptive_color` is mixed toward by `accent_mix` |
| `accent_mix` | `0.0` | 0.0-1.0 (clamped) | How far `adaptive_color` moves toward `accent_color`: `0` keeps it as set, `1` is the accent |

`text_color` and `adaptive_color` are per theme, like the other overridable settings. A layer's theme is its `theme` field, see [Layer surfaces](../README.md#layer-surfaces).

## Surfaces

- Windows, layers, popups and subsurface items all use it, from the style they draw with
- A layer measures the box its glass is sampled from (the blur region an app requests, else the whole layer), whatever its mask

## Animations

The layer eases toward its target: it rises faster (time constant 0.12 s) than it falls (0.6 s), so text never waits for its contrast. With `animations.enabled = false` it changes without an ease.

## Cost

None while `adaptive_mode` is `"pixel"` or `adaptive_contrast` is `0` (`"local"` also measures for `adaptive_dim` and `adaptive_boost`). Otherwise a tiny extra GPU pass each time the glass samples what is behind it, and a few redrawn frames while the layer settles. Nothing is redrawn once it has.

## Diagnostics

`hyprctl hyprglass stats` counts the passes and readbacks (`contrast_pass`, `contrast_read`) and, per monitor, the lowest and highest layer alpha drawn in the last frame. See [diagnostics](diagnostics.md).
