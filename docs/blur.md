# Blur

Developer reference for how a glass samples and blurs what is behind it. Back to the [README](../README.md).

Window, layer and subsurface item glass all do the same: read the frame into a smaller framebuffer (the sample), blur it with a horizontal and a vertical pass, repeated, and draw the glass from it. `blurFor()` in `src/GlassRenderer.cpp` turns the settings into a plan, with the maths of `src/BlurPlan.hpp`: no Hyprland and no GL in there, so tests reach it.

## Resolution

| Blur | Sample | Read with |
|---|---|---|
| `blur_strength` under 0.35 | full resolution | a blit |
| Stronger | half | a linear blit, the mean of 2x2 pixels |
| Wide enough at a quarter | quarter | `quartersample.frag`, the mean of 4x4 pixels |

At a quarter the passes write a quarter of the texels a half-resolution sample has, and usually half as many passes are enough. "Wide enough" is a variance of 2 quarter-resolution texels (`BLUR_QUARTER_MIN_VARIANCE`): `default`, `subtle` and `high_contrast` are, `glass` stays at half.

The frosted copy of `frost` is a quarter of the framebuffer over a half-resolution sample and over a quarter one (`frostShrink()`): the same passes, so the same width at every `frost_blur` and the same cost. At an eighth the 8 taps would reach twice as far, and a `frost_blur` from about 4 up would spread wider.

`blur_fold = false` keeps every pass and half resolution. So does `self_sample` for the resolution: the window's surface is drawn into the sample with plain filtering, which would alias.

## The same picture

- The plan keeps the variance the half-resolution passes really have, which for a wide blur is less than `blur_strength` asks for: the shader stops at 8 taps
- The larger texels blur a little by themselves. That is taken off the passes
- A linear blit to a quarter would read 4 of each 16 pixels and alias, so a shader reads them all

Measured on a test pattern of thin lines and hard edges, away from the screen edges: 4 colour steps of 255 at most with `subtle`, 0.15 on average.

Near a screen edge the difference is larger, up to 1.5 pixels of position, and there the quarter is the right one: the blit rounds its destination there and stretches the backdrop to fit.

## The glass program

A window with none of `noise_strength`, `bevel_strength`, `refraction_flow`, `refraction_spread`, `specular_angle` and the local `adaptive_mode` in use, and a `rounding_power` of 2, draws with a form of the program that has them compiled out (`GLASS_FEATURE_PLAIN` in `src/ShaderVariants.hpp`). It computes the same picture with fewer instructions.

## Cost

Hyprland's render engine time, headless on an Intel Arc A380: three monitors (3840x2160 and two 2560x1440), a 24 fps video wallpaper on each, two `subtle` windows on each, `live_resample_fps` at 30.

| | Busy |
|---|---|
| Glass off | 22.1% |
| Half resolution, one program | 31.3% |
| Quarter resolution, plain program | 28.0% |

Of the 9.2 points at half resolution, the blur passes took 3.7, the copy 0.9, the glass program 2.9 and blending a layer of that size 1.7.
