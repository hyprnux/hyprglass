# Performance diagnostics

Developer reference for `hyprctl hyprglass stats` and `hyprctl hyprglass items`. Back to the [README](../README.md).

## Layer status

```bash
hyprctl -j hyprglass status waybar
```

A namespace argument adds a `layer` object to [status](../README.md#status), even before the layer maps:

```json
{
  "namespace": "waybar",
  "included": true,
  "preset": "subtle",
  "active": true,
  "reason": null
}
```

- `included` follows the current layer rules: an exclusion wins, and an empty include list or `hg.layer("*")` includes unlisted names. A query for `*` checks that literal namespace.
- `preset` names the renderer's selected preset, which individual layer settings can override. It is `null` outside the include rules.
- `active` and `reason` follow `features.layers` for included names, even while `shaders` is `pending`; outside the include rules they are `false` and `not_included`.
- `active` describes eligibility for glass. Individual draws still depend on the surface and its mask.

A paused plugin has no status command. See [Status](../README.md#status) for the plugin list and pause reasons.

## Performance counters

Options of the `debug` table in `hg.config`.

| Option | Type | Default | Description |
|---|---|---|---|
| `mode` | string | `off` | `off`, `hints_only` (render pass hints only, no GL work — isolates render-pass cost), or `gl_work_only` (runs the GL pipeline but drops the live-blur hint — isolates pipeline cost from render-pass damage-expansion cost). For A/B GPU measurement; leave `off` for normal use. |
| `timers` | bool | `false` | Time each pipeline stage on the GPU (`GL_EXT_disjoint_timer_query`) and report per-stage averages in `hyprctl hyprglass stats`. No effect if the driver doesn't support the extension. |

```lua
hg.config({ debug = { timers = true } })
```

```bash
hyprctl hyprglass stats          # per-monitor counters and (if enabled) stage timers
hyprctl hyprglass stats reset    # zero every counter and accumulated timer
hyprctl -j hyprglass stats       # same, as JSON
```

```
hyprglass stats
  stage timers: off (hg.config({ debug = { timers = true } }))

  monitor        frames  win_draws  opaque_skip  win_hit  win_miss  win_defer  win_disc  layer_draws  layer_hit  layer_miss  layer_defer  sub_draws  sub_hit  sub_miss  sub_defer  xray_copy  xray_defer  xray_evict  blur_pass  sampled_mpx  glass_mpx  frost_build  contour_build  contrast_pass  contrast_read
  eDP-1            7212       3401         5122     3120       240         41         0         1560       1420          92            3        410      380        22          8          0           0           0       5520        41.30      18.77            0              0              0              0
  eDP-1          per frame: 0.47 win draws, 0.22 layer draws, 0.06 sub draws, 0.77 blur passes, 0.006 sampled mpx, 0.003 glass mpx
```

`contrast_pass` and `contrast_read` count the passes and readbacks of [text contrast](adaptive-contrast.md#diagnostics).

`hyprctl hyprglass items` lists every live subsurface glass item (`hyprglass_item_v1` protocol), its resolved preset and the box/radii it last drew with:

```bash
hyprctl hyprglass items
hyprctl -j hyprglass items       # same, as JSON
```

```
hyprglass items
  subsurfaces:enabled: on   hyprglass_item_v1 protocol: active

  window                         monitor    shape     preset (requested -> resolved)
  0x55f2a1b2c3d4 (kitty)         eDP-1      explicit  hx-frosted-menu (unknown) -> default
      hint rect: 12.0,8.0 240.0x32.0px  radii 8.0,8.0,8.0,8.0 (logical px)
      last drawn: box 620.0,140.0 480.0x64.0px  radii 16.0,16.0,16.0,16.0  roundingPower 2.00 (physical px)
```
