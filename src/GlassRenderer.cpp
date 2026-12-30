#include "GlassRenderer.hpp"
#include "BuiltInPresets.hpp"
#include "Diagnostics.hpp"
#include "Frost.hpp"
#include "Globals.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <GLES3/gl32.h>
#include <hyprland/src/desktop/view/window/Window.hpp>
#include <hyprland/src/desktop/view/window/WindowEffectsController.hpp>
#include <hyprland/src/helpers/math/Math.hpp>
#include <hyprland/src/protocols/core/Compositor.hpp>
#include <hyprland/src/render/OpenGL.hpp>
#include <hyprland/src/render/pass/TexPassElement.hpp>
#include <hyprland/src/render/Renderer.hpp>
#include <hyprutils/utils/ScopeGuard.hpp>

namespace GlassRenderer {

static GLuint fbId(const SP<Render::IFramebuffer>& framebuffer) {
    return dynamic_cast<Render::GL::CGLFramebuffer*>(framebuffer.get())->getFBID();
}

static SurfaceContrast::SRgb rgbOf(int64_t packed) {
    return {static_cast<float>((packed >> 24) & 0xFF) / 255.0f, static_cast<float>((packed >> 16) & 0xFF) / 255.0f,
            static_cast<float>((packed >> 8) & 0xFF) / 255.0f};
}

STint resolveTint(const SResolveContext& resolveContext) {
    const int64_t packed = resolvePresetInt(resolveContext, &SPresetValues::tintColor, &SOverridableConfig::tintColor, GlobalDefaults::TINT_COLOR);
    return {rgbOf(packed), static_cast<float>(packed & 0xFF) / 255.0f};
}

SurfaceContrast::SRgb resolveGainColor(const SResolveContext& resolveContext) {
    const auto&   defaults = resolveContext.isDark ? DARK_THEME_DEFAULTS : LIGHT_THEME_DEFAULTS;
    const int64_t packed   = resolvePresetInt(resolveContext, &SPresetValues::adaptiveColor, &SOverridableConfig::adaptiveColor, defaults.adaptiveColor);
    const float   amount   = resolvePresetFloat(resolveContext, &SPresetValues::accentMix, &SOverridableConfig::accentMix, GlobalDefaults::ACCENT_MIX);
    // unset reads as a negative value, whatever the colour
    const int64_t accent   = resolvePresetInt(resolveContext, &SPresetValues::accentColor, &SOverridableConfig::accentColor);

    SurfaceContrast::SRgb color = rgbOf(packed);
    if (accent >= 0 && amount > 0.0f)
        color = SurfaceContrast::mixAccent(color, rgbOf(accent), amount);
    return color;
}

float adaptiveContrastFor(const SResolveContext& resolveContext) {
    // pixel mode measures nothing, whatever adaptive_contrast says
    if (resolveAdaptiveMode(resolveContext) == EAdaptiveMode::PIXEL)
        return 0.0f;

    const float value = resolvePresetFloat(resolveContext, &SPresetValues::adaptiveContrast, &SOverridableConfig::adaptiveContrast, GlobalDefaults::ADAPTIVE_CONTRAST);
    // not std::clamp: a NaN must read as off
    return value > 0.0f ? std::min(value, SurfaceContrast::TARGET_MAX) : 0.0f;
}

float adaptiveSpreadFor(const SResolveContext& resolveContext) {
    const float value = resolvePresetFloat(resolveContext, &SPresetValues::adaptiveSpread, &SOverridableConfig::adaptiveSpread, GlobalDefaults::ADAPTIVE_SPREAD);
    return std::isfinite(value) ? std::clamp(value, ADAPTIVE_SPREAD_MIN, ADAPTIVE_SPREAD_MAX) : GlobalDefaults::ADAPTIVE_SPREAD;
}

float adaptiveFloorFor(const SResolveContext& resolveContext) {
    const float value = resolvePresetFloat(resolveContext, &SPresetValues::adaptiveFloor, &SOverridableConfig::adaptiveFloor, GlobalDefaults::ADAPTIVE_FLOOR);
    // not std::clamp: a NaN reads as 0
    return value > 0.0f ? std::min(value, 1.0f) : 0.0f;
}

float adaptiveCeilingFor(const SResolveContext& resolveContext) {
    const float value   = resolvePresetFloat(resolveContext, &SPresetValues::adaptiveCeiling, &SOverridableConfig::adaptiveCeiling, GlobalDefaults::ADAPTIVE_CEILING);
    const float ceiling = value > 0.0f ? std::min(value, 1.0f) : 0.0f;
    return std::max(ceiling, adaptiveFloorFor(resolveContext));
}

SurfaceContrast::SSettings contrastSettingsFor(const SResolveContext& ctx) {
    const auto& defaults = ctx.isDark ? DARK_THEME_DEFAULTS : LIGHT_THEME_DEFAULTS;

    SurfaceContrast::SSettings settings;
    settings.tone.brightness       = resolvePresetFloat(ctx, &SPresetValues::brightness, &SOverridableConfig::brightness, defaults.brightness);
    settings.tone.contrast         = resolvePresetFloat(ctx, &SPresetValues::contrast, &SOverridableConfig::contrast, defaults.contrast);
    settings.tone.saturation       = resolvePresetFloat(ctx, &SPresetValues::saturation, &SOverridableConfig::saturation, defaults.saturation);
    settings.tone.vibrancy         = resolvePresetFloat(ctx, &SPresetValues::vibrancy, &SOverridableConfig::vibrancy, defaults.vibrancy);
    settings.tone.vibrancyDarkness = resolvePresetFloat(ctx, &SPresetValues::vibrancyDarkness, &SOverridableConfig::vibrancyDarkness, defaults.vibrancyDarkness);
    settings.tone.adaptiveDim      = resolvePresetFloat(ctx, &SPresetValues::adaptiveDim, &SOverridableConfig::adaptiveDim, defaults.adaptiveDim);
    settings.tone.adaptiveBoost    = resolvePresetFloat(ctx, &SPresetValues::adaptiveBoost, &SOverridableConfig::adaptiveBoost, defaults.adaptiveBoost);

    const STint tint     = resolveTint(ctx);
    settings.tint        = tint.color;
    settings.gain        = resolveGainColor(ctx);
    settings.styleAlpha  = tint.alpha;
    settings.text        = rgbOf(resolvePresetInt(ctx, &SPresetValues::textColor, &SOverridableConfig::textColor, defaults.textColor));
    settings.target      = adaptiveContrastFor(ctx);
    settings.spreadPx    = adaptiveSpreadFor(ctx);
    settings.gainFloor   = adaptiveFloorFor(ctx);
    settings.gainCeiling = adaptiveCeilingFor(ctx);
    return settings;
}

static void uploadThemeUniforms(const SResolveContext& ctx, const SGlassProgram& program) {
    const auto& uniforms    = program.uniforms;
    const auto& glassShader = program.shader;
    const auto& defaults = ctx.isDark ? DARK_THEME_DEFAULTS : LIGHT_THEME_DEFAULTS;

    glassShader->setUniformFloat(SHADER_BRIGHTNESS, resolvePresetFloat(ctx, &SPresetValues::brightness, &SOverridableConfig::brightness, defaults.brightness));
    glassShader->setUniformFloat(SHADER_CONTRAST,   resolvePresetFloat(ctx, &SPresetValues::contrast, &SOverridableConfig::contrast, defaults.contrast));
    glUniform1f(uniforms.saturation,                 resolvePresetFloat(ctx, &SPresetValues::saturation, &SOverridableConfig::saturation, defaults.saturation));
    glassShader->setUniformFloat(SHADER_VIBRANCY,   resolvePresetFloat(ctx, &SPresetValues::vibrancy, &SOverridableConfig::vibrancy, defaults.vibrancy));
    glUniform1f(uniforms.vibrancyDarkness,           resolvePresetFloat(ctx, &SPresetValues::vibrancyDarkness, &SOverridableConfig::vibrancyDarkness, defaults.vibrancyDarkness));

    glUniform1f(uniforms.adaptiveDim,   resolvePresetFloat(ctx, &SPresetValues::adaptiveDim, &SOverridableConfig::adaptiveDim, defaults.adaptiveDim));
    glUniform1f(uniforms.adaptiveBoost, resolvePresetFloat(ctx, &SPresetValues::adaptiveBoost, &SOverridableConfig::adaptiveBoost, defaults.adaptiveBoost));
}

CBox SSampleMap::toSample(const CBox& framebufferBox) const {
    return CBox{(framebufferBox.x - srcX0) * scaleX, (framebufferBox.y - srcY0) * scaleY,
                framebufferBox.width * scaleX, framebufferBox.height * scaleY};
}

SSampleMap sampleMapFor(const CBox& box, const Vector2D& framebufferSize, int downscale) {
    // Only the part of the box on the framebuffer has pixels to sample. The box's size is
    // the client's choice and can exceed any texture size the GPU accepts. A non-finite
    // coordinate lands on a bound, never in an int conversion.
    const auto bounded = [](double value, double low, double high) { return value > low ? std::min(value, high) : low; };
    const double left   = bounded(box.x, 0.0, framebufferSize.x);
    const double top    = bounded(box.y, 0.0, framebufferSize.y);
    const double right  = bounded(box.x + box.width, left, framebufferSize.x);
    const double bottom = bounded(box.y + box.height, top, framebufferSize.y);
    // The size never follows the position, or a box crossing an edge would reallocate its
    // sample every frame: the box moved inside the framebuffer, padded.
    const double width  = bounded(box.width, 0.0, framebufferSize.x);
    const double height = bounded(box.height, 0.0, framebufferSize.y);

    SSampleMap map;
    map.fullWidth  = static_cast<int>(width) + 2 * SAMPLE_PADDING_PX;
    map.fullHeight = static_cast<int>(height) + 2 * SAMPLE_PADDING_PX;
    map.srcX0      = static_cast<int>(bounded(box.x, 0.0, framebufferSize.x - width)) - SAMPLE_PADDING_PX;
    map.srcY0      = static_cast<int>(bounded(box.y, 0.0, framebufferSize.y - height)) - SAMPLE_PADDING_PX;
    map.srcX1      = map.srcX0 + map.fullWidth;
    map.srcY1      = map.srcY0 + map.fullHeight;
    map.readX0     = std::max(map.srcX0, static_cast<int>(left) - SAMPLE_PADDING_PX);
    map.readY0     = std::max(map.srcY0, static_cast<int>(top) - SAMPLE_PADDING_PX);
    map.readX1     = std::min(map.srcX1, static_cast<int>(right) + SAMPLE_PADDING_PX);
    map.readY1     = std::min(map.srcY1, static_cast<int>(bottom) + SAMPLE_PADDING_PX);

    // Reduced resolution when blur is strong enough to hide it.
    // Weak blur at half-res shows pixelation.
    map.width  = std::max(1, map.fullWidth / downscale);
    map.height = std::max(1, map.fullHeight / downscale);
    map.scaleX = static_cast<float>(map.width) / map.fullWidth;
    map.scaleY = static_cast<float>(map.height) / map.fullHeight;

    // the glass quad still spans the whole box
    map.uvScale  = {box.width / map.fullWidth, box.height / map.fullHeight};
    map.uvOffset = {(box.x - map.srcX0) / map.fullWidth, (box.y - map.srcY0) / map.fullHeight};
    return map;
}

bool damageCoversBox(const CBox& box, const SP<Render::IFramebuffer>& framebuffer, const CRegion& damage) {
    if (!framebuffer)
        return false;

    // Hyprland clips element damage to the monitor, and what a blit reads beyond the
    // framebuffer is cleared padding: neither can be missing from the damage.
    const double x1 = std::max(box.x, 0.0);
    const double y1 = std::max(box.y, 0.0);
    const double x2 = std::min(box.x + box.w, framebuffer->m_size.x);
    const double y2 = std::min(box.y + box.h, framebuffer->m_size.y);
    if (x2 <= x1 || y2 <= y1)
        return true;

    return CRegion(CBox{x1, y1, x2 - x1, y2 - y1}).subtract(damage).empty();
}

bool sampleRegionCovered(const CBox& box, const SP<Render::IFramebuffer>& source, const CRegion& damage) {
    if (!source)
        return false;

    // The exact source rect the blit reads.
    const auto map = sampleMapFor(box, source->m_size, 1);
    return damageCoversBox(CBox{static_cast<double>(map.readX0), static_cast<double>(map.readY0), static_cast<double>(map.readX1 - map.readX0),
                                static_cast<double>(map.readY1 - map.readY0)},
                           source, damage);
}

// Runs `draw` once per rectangle, clipped to it. Leaves the scissor off.
template <typename Draw>
static void drawInside(Render::CRenderContext& ctx, const CRegion& region, Draw&& draw) {
    region.forEachRect([&](const auto& rect) {
        g_pHyprOpenGL->scissor(ctx, CBox{static_cast<double>(rect.x1), static_cast<double>(rect.y1), static_cast<double>(rect.x2 - rect.x1),
                                         static_cast<double>(rect.y2 - rect.y1)}, false);
        draw();
    });
    g_pHyprOpenGL->scissor(ctx, nullptr);
}

SBlur blurFor(const SResolveContext& resolveContext) {
    const float strength   = resolvePresetFloat(resolveContext, &SPresetValues::blurStrength, &SOverridableConfig::blurStrength);
    const int   iterations = static_cast<int>(resolvePresetInt(resolveContext, &SPresetValues::blurIterations, &SOverridableConfig::blurIterations));
    const bool  fold       = resolveContext.config.blurFold && **resolveContext.config.blurFold;
    // self_sample draws the window's surface into the sample with plain filtering, which would alias at a quarter
    const bool  selfSample = resolvePresetFloat(resolveContext, &SPresetValues::selfSample, &SOverridableConfig::selfSample, 0.0f) > 0.0f;
    return blurOf(strength, iterations, fold, !selfSample);
}

// Fullscreen quad projection: maps VAO positions [0,1] to clip space [-1,1]
static constexpr std::array<float, 9> FULLSCREEN_PROJECTION = {
    2.0f, 0.0f, 0.0f,
    0.0f, 2.0f, 0.0f,
   -1.0f,-1.0f, 1.0f,
};

struct SPixelRect {
    int x0, y0, x1, y1;
};

// Averages 4x4 framebuffer pixels, those inside `read`, into each texel of `texels`: a linear blit
// reads only 2x2 of them and would alias. Leaves the scissor as it is.
static void drawQuarterSample(const SP<Render::IFramebuffer>& source, const SP<Render::IFramebuffer>& sample, const SSampleMap& map,
                              const SPixelRect& read, const SPixelRect& texels) {
    const auto& shaders = g_pGlobalState->shaderManager;

    g_pHyprRenderer->blend(false);
    g_pHyprOpenGL->setCapStatus(GL_STENCIL_TEST, false);
    g_pHyprOpenGL->bindFramebuffer(GL_FRAMEBUFFER, fbId(sample));
    g_pHyprOpenGL->setActiveTexture(GL_TEXTURE0);
    const auto texture = source->getTexture();
    texture->bind();
    // Hyprland's draws set the filter they want and leave it, GL_NEAREST at times (0.57.2)
    texture->setTexParameter(GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    texture->setTexParameter(GL_TEXTURE_MAG_FILTER, GL_LINEAR);

    auto shader = g_pHyprOpenGL->useShader(shaders.quarterShader);
    shader->setUniformMatrix3fv(SHADER_PROJ, 1, GL_FALSE, FULLSCREEN_PROJECTION);
    shader->setUniformInt(SHADER_TEX, 0);
    glUniform2f(shaders.quarterUniforms.pixelsPerTexel, 1.0f / map.scaleX, 1.0f / map.scaleY);
    glUniform2f(shaders.quarterUniforms.originPx, static_cast<float>(map.srcX0), static_cast<float>(map.srcY0));
    glUniform4f(shaders.quarterUniforms.readPx, read.x0 + 0.5f, read.y0 + 0.5f, read.x1 - 0.5f, read.y1 - 0.5f);
    glUniform2f(shaders.quarterUniforms.invSourceSize, static_cast<float>(1.0 / source->m_size.x), static_cast<float>(1.0 / source->m_size.y));

    glBindVertexArray(shader->getUniformLocation(SHADER_SHADER_VAO));
    g_pHyprOpenGL->setViewport(texels.x0, texels.y0, texels.x1 - texels.x0, texels.y1 - texels.y0);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);

    glBindVertexArray(0);
    g_pHyprOpenGL->setViewport(0, 0, static_cast<int>(source->m_size.x), static_cast<int>(source->m_size.y));
    g_pHyprRenderer->blend(true); // Hyprland's state at every element boundary
}

PartialBlur::SReach reachFor(const SResolveContext& resolveContext, const SBlur& blur, const CBox& box, float monitorScale) {
    const auto value = [&](auto preset, auto config, float fallback = 0.0f) {
        const float resolved = std::fabs(resolvePresetFloat(resolveContext, preset, config, fallback));
        return std::isfinite(resolved) ? resolved : 0.0f;
    };
    const float minDimension = static_cast<float>(std::min(box.w, box.h));

    // the offsets the glass shader adds to its own place (Shaders.hpp): the dome's slope is at most 4
    float look = 4.0f * value(&SPresetValues::lensDistortion, &SOverridableConfig::lensDistortion) * minDimension * 0.006f;
    if (value(&SPresetValues::edgeHeight, &SOverridableConfig::edgeHeight) > 0.0f)
        look += LENS_REFLECTION_REACH_PX + minDimension *
            effectiveEdgeThickness(value(&SPresetValues::edgeThickness, &SOverridableConfig::edgeThickness),
                                   value(&SPresetValues::edgeThicknessPx, &SOverridableConfig::edgeThicknessPx), monitorScale, minDimension);
    else
        look += value(&SPresetValues::refractionStrength, &SOverridableConfig::refractionStrength, GlobalDefaults::REFRACTION_STRENGTH) * 50.0f *
            (1.0f + 0.35f * value(&SPresetValues::chromaticAberration, &SOverridableConfig::chromaticAberration));

    PartialBlur::SReach reach;
    if (blur.radius > 0.0f) {
        reach.passTexels = static_cast<int>(std::ceil(std::min(blur.radius, BLUR_SHADER_TAP_CAP)));
        reach.iterations = blur.iterations;
    }
    // two texels: the sample is drawn with linear filtering
    reach.lookPx = static_cast<int>(std::ceil(std::min(look, 1e6f))) + 2 * blur.downscale;
    return reach;
}

PartialBlur::SGrid gridOf(const SSampleMap& map, const Vector2D& framebufferSize) {
    PartialBlur::SGrid grid;
    grid.width   = map.width;
    grid.height  = map.height;
    grid.originX = map.srcX0;
    grid.originY = map.srcY0;
    grid.scaleX  = static_cast<double>(map.width) / map.fullWidth;
    grid.scaleY  = static_cast<double>(map.height) / map.fullHeight;
    grid.read    = CBox{static_cast<double>(map.readX0), static_cast<double>(map.readY0), static_cast<double>(map.readX1 - map.readX0),
                        static_cast<double>(map.readY1 - map.readY0)}
                    .intersection(CBox{0.0, 0.0, framebufferSize.x, framebufferSize.y});
    return grid;
}

void sampleBackground(Render::CRenderContext& ctx, SP<Render::IFramebuffer>& sampleFramebuffer,
                       SP<Render::IFramebuffer> sourceFramebuffer, CBox box, SSampleMap& outMap, int downscale, const CRegion* area) {
    if (!sourceFramebuffer)
        return;

    Diagnostics::CScopedStageTimer stageTimer(ctx, Diagnostics::EStage::SampleBackground);

    const auto map = sampleMapFor(box, sourceFramebuffer->m_size, downscale);

    // Full-res source pixels this call blits, before any downscale — what the
    // GPU actually reads off the source framebuffer, not the (possibly
    // half-res) destination the sample FBO ends up holding.
    if (const auto monitor = ctx.m_data.pMonitor.lock())
        Diagnostics::recordSampledPixels(monitor->m_id, area ? PartialBlur::areaOf(*area) / (map.scaleX * map.scaleY) :
            static_cast<double>(map.readX1 - map.readX0) * static_cast<double>(map.readY1 - map.readY0));

    int sampleWidth  = map.width;
    int sampleHeight = map.height;

    if (!sampleFramebuffer)
        sampleFramebuffer = g_pHyprRenderer->createFB("hyprglass-sample");

    // the format follows the monitor framebuffer, which changes with cm/bitdepth
    if (sampleFramebuffer->m_size.x != sampleWidth || sampleFramebuffer->m_size.y != sampleHeight ||
        sampleFramebuffer->m_drmFormat != sourceFramebuffer->m_drmFormat)
        sampleFramebuffer->alloc(sampleWidth, sampleHeight, sourceFramebuffer->m_drmFormat);

    int srcX0 = map.readX0;
    int srcX1 = map.readX1;
    int srcY0 = map.readY0;
    int srcY1 = map.readY1;

    // Clamp source coordinates to framebuffer bounds to avoid reading black/undefined pixels
    int framebufferWidth  = static_cast<int>(sourceFramebuffer->m_size.x);
    int framebufferHeight = static_cast<int>(sourceFramebuffer->m_size.y);

    // Scale destination adjustments proportionally for the downscaled FBO
    const float xScale = map.scaleX;
    const float yScale = map.scaleY;

    // Destination coords in downscaled FBO space: the read part's place in the sample
    int dstX0 = static_cast<int>((srcX0 - map.srcX0) * xScale), dstY0 = static_cast<int>((srcY0 - map.srcY0) * yScale);
    int dstX1 = sampleWidth - static_cast<int>((map.srcX1 - srcX1) * xScale);
    int dstY1 = sampleHeight - static_cast<int>((map.srcY1 - srcY1) * yScale);

    // Tracks whether the destination rect is smaller than the full FBO,
    // which is the only case that can leave uninitialized texels after the blit.
    bool destinationClamped = dstX0 > 0 || dstY0 > 0 || dstX1 < sampleWidth || dstY1 < sampleHeight;

    if (srcX0 < 0) { dstX0 += static_cast<int>(-srcX0 * xScale); srcX0 = 0; destinationClamped = true; }
    if (srcY0 < 0) { dstY0 += static_cast<int>(-srcY0 * yScale); srcY0 = 0; destinationClamped = true; }
    if (srcX1 > framebufferWidth)  { dstX1 -= static_cast<int>((srcX1 - framebufferWidth) * xScale);  srcX1 = framebufferWidth; destinationClamped = true; }
    if (srcY1 > framebufferHeight) { dstY1 -= static_cast<int>((srcY1 - framebufferHeight) * yScale); srcY1 = framebufferHeight; destinationClamped = true; }

    outMap = map;

    // The render pass scissors each element to its damage region.
    // That scissor state leaks here and clips glBlitFramebuffer on the
    // DRAW framebuffer, causing partial writes and stale noise artifacts.
    g_pHyprOpenGL->setCapStatus(GL_SCISSOR_TEST, false);
    // the tracker skips glDisable when it believes the test is already off
    if (glIsEnabled(GL_SCISSOR_TEST)) {
        glDisable(GL_SCISSOR_TEST);
        Diagnostics::recordStateDesync("scissor on before the background blit");
    }

    // Clear the sample FBO before blitting only when the blit destination
    // doesn't cover the whole FBO. Clamped regions (near monitor edges)
    // would otherwise leave uninitialized GPU memory (pink artifacts) outside
    // the blit; a full-rect blit overwrites every texel, so the clear is redundant.
    const auto clearAndBlit = [&] {
        if (destinationClamped) {
            g_pHyprOpenGL->bindFramebuffer(GL_FRAMEBUFFER, fbId(sampleFramebuffer));
            glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
            glClear(GL_COLOR_BUFFER_BIT);
        }

        if (downscale == BLUR_DOWNSCALE_QUARTER && sourceFramebuffer->getTexture()) {
            if (dstX1 > dstX0 && dstY1 > dstY0 && srcX1 > srcX0 && srcY1 > srcY0)
                drawQuarterSample(sourceFramebuffer, sampleFramebuffer, map, {srcX0, srcY0, srcX1, srcY1}, {dstX0, dstY0, dstX1, dstY1});
            return;
        }

        g_pHyprOpenGL->bindFramebuffer(GL_READ_FRAMEBUFFER, fbId(sourceFramebuffer));
        g_pHyprOpenGL->bindFramebuffer(GL_DRAW_FRAMEBUFFER, fbId(sampleFramebuffer));
        glBlitFramebuffer(srcX0, srcY0, srcX1, srcY1,
                          dstX0, dstY0, dstX1, dstY1,
                          GL_COLOR_BUFFER_BIT, GL_LINEAR);
    };

    // An area is the whole blit, clipped: a blit of its own coordinates would round differently.
    if (area)
        drawInside(ctx, *area, clearAndBlit);
    else
        clearAndBlit();
}

void blendOwnContent(Render::CRenderContext& ctx, SP<Render::IFramebuffer>& sampleFramebuffer, PHLWINDOW window,
                      PHLMONITOR monitor, const CBox& box, const SSampleMap& map, float amount, float cornerRadius, float roundingPower) {
    if (amount <= 0.0f || !sampleFramebuffer || !window || !monitor)
        return;

    // Hyprland renders a transformed window through a redirected pass and blits the
    // result; our untransformed copy would not match what the user sees.
    if (window->effects().hasActiveTransformers())
        return;

    const auto hlSurface = window->wlSurface();
    const auto root      = hlSurface ? hlSurface->resource() : nullptr;
    if (!root)
        return;

    const Vector2D fbSize = sampleFramebuffer->m_size;

    // The map only describes this framebuffer if sampleBackground() sized it with this
    // map; otherwise boxes would project against one size and rasterise into another.
    if (fbSize.x != map.width || fbSize.y != map.height)
        return;

    auto& renderData = ctx.m_data;

    // Leave the caller the state sampleBackground leaves: scissor off, viewport from
    // the re-bound framebuffer's own size.
    // Declared before the framebuffer/draw-state guards so it runs last.
    // By then currentFB and the GL framebuffer binding have been restored.
    const Hyprutils::Utils::CScopeGuard restoreGLState([&] {
        g_pHyprOpenGL->scissor(ctx, nullptr);
        if (const auto& restored = renderData.currentFB)
            g_pHyprOpenGL->setViewport(0, 0, static_cast<int>(restored->m_size.x), static_cast<int>(restored->m_size.y));
    });

    Render::GL::CFramebufferBindingGuard bindings{g_pHyprRenderer->glBackend()};
    auto state = ctx.saveDrawState();
    g_pHyprRenderer->bindFB(ctx, sampleFramebuffer);

    renderData.fbSize = fbSize;
    g_pHyprRenderer->setProjectionType(ctx, Render::RPT_EXPORT);
    // our boxes and damage rects are sample-framebuffer pixels, not monitor space
    renderData.transformDamage = false;
    // an overview plugin's modifier would otherwise be applied a second time
    renderData.renderModif = {};
    // a monitor-space clip would scissor the injection to the wrong rectangle
    renderData.clipBox = {};
    // Only for the rgbx shader variant, the one thing the texture draw cannot be told
    // any other way. It also lets dim_inactive and the not-responding tint into the
    // self image of those windows: accepted, there is no allowDim on this draw path.
    if (window->m_ruleApplicator && window->m_ruleApplicator->RGBX().valueOrDefault())
        renderData.currentWindow = window;

    g_pHyprOpenGL->setViewport(0, 0, static_cast<int>(fbSize.x), static_cast<int>(fbSize.y));
    // Premultiplied source-over. Not restored afterwards: m_blend is private, and every
    // element boundary already leaves blending on with this same function.
    g_pHyprRenderer->blend(true);

    // Must be non-empty: renderTextureInternal drops empty damage, and an empty
    // region here makes Hyprland substitute its own, which is in monitor space.
    const CRegion fullDamage = CBox{0, 0, fbSize.x, fbSize.y};

    root->breadthfirst(
        [&](SP<CWLSurfaceResource> surface, const Vector2D& offset, void*) {
            const auto texture = surface->m_current.texture;
            // renderTextureInternal asserts on both, and an assert kills the compositor
            if (!texture || !texture->ok())
                return;
            if (surface->m_current.size.x < 1 || surface->m_current.size.y < 1)
                return;

            const bool mainSurface = surface == root;

            CBox       framebufferBox = box;
            if (!mainSurface) {
                framebufferBox = CBox{box.x + offset.x * monitor->m_scale, box.y + offset.y * monitor->m_scale,
                                      surface->m_current.size.x * monitor->m_scale, surface->m_current.size.y * monitor->m_scale};
                framebufferBox.round();
            }

            // Viewporter source crop, the one surface-state correction video players
            // need. Small and misaligned surfaces keep their uncorrected placement.
            // Each surface also blends at the same alpha, so where a subsurface covers
            // the main one the desktop share is (1-amount)^2: visible as a ghost of the
            // main surface at mid values, gone at 1.0. Fixing it needs a scratch target.
            const auto& viewport   = surface->m_current.viewport;
            const auto& bufferSize = surface->m_current.bufferSize;
            bool        customUV   = false;
            if (viewport.hasSource && bufferSize.x > 0 && bufferSize.y > 0) {
                // The source is in surface space: the buffer transform and scale come first,
                // as in IElementRenderer::calculateUVForSurface() for Hyprland's own draw.
                auto           source      = viewport.source;
                const Vector2D transformed = surface->m_current.transform % 2 == 1 ? Vector2D{bufferSize.y, bufferSize.x} : bufferSize;
                source.scale(surface->m_current.scale);
                source.transform(Math::wlTransformToHyprutils(Math::invertTransform(surface->m_current.transform)), transformed.x, transformed.y);

                const Vector2D uvTopLeft{source.x / bufferSize.x, source.y / bufferSize.y};
                const Vector2D uvBottomRight{(source.x + source.width) / bufferSize.x, (source.y + source.height) / bufferSize.y};
                if (uvBottomRight.x > 0.00001 && uvBottomRight.y > 0.00001) {
                    renderData.primarySurfaceUVTopLeft     = uvTopLeft;
                    renderData.primarySurfaceUVBottomRight = uvBottomRight;
                    customUV                               = true;
                }
            }
            if (!customUV) {
                renderData.primarySurfaceUVTopLeft     = Vector2D(-1, -1);
                renderData.primarySurfaceUVBottomRight = Vector2D(-1, -1);
            }

            g_pHyprRenderer->draw(ctx, CTexPassElement::SRenderData{
                .tex           = texture,
                .box           = map.toSample(framebufferBox),
                .a             = amount,
                .damage        = fullDamage,
                .round         = mainSurface ? static_cast<int>(cornerRadius * map.scaleX) : 0,
                .roundingPower = roundingPower,
                .allowCustomUV = customUV,
                .surface       = surface,
            });

            // The texture path tracks no buffer of its own, and the window's real draw
            // may be discarded as occluded, releasing the buffer we just read.
            if (surface->m_current.buffer && !surface->m_current.buffer->isSynchronous())
                Render::addSurfaceBufferUse(ctx.m_usedAsyncBuffers, surface, surface->m_current.buffer);
        },
        nullptr);
}

// Hyprland aborts on a framebuffer it cannot complete instead of failing here: what keeps
// this allocation possible is the bounded sample size (sampleMapFor()).
static bool matchFramebuffer(SP<Render::IFramebuffer>& framebuffer, const SP<Render::IFramebuffer>& model, const char* name) {
    if (!framebuffer)
        framebuffer = g_pHyprRenderer->createFB(name);

    if (framebuffer->m_size.x != model->m_size.x || framebuffer->m_size.y != model->m_size.y || framebuffer->m_drmFormat != model->m_drmFormat)
        framebuffer->alloc(static_cast<int>(model->m_size.x), static_cast<int>(model->m_size.y), model->m_drmFormat);

    return framebuffer->isAllocated() && framebuffer->getTexture();
}

// The one of `recent` that has the model's size, or the one longest unused.
static SP<Render::IFramebuffer>& recentFramebuffer(SGlobalState::TRecentFramebuffers& recent, const SP<Render::IFramebuffer>& model) {
    auto match = std::ranges::find_if(recent, [&](const auto& framebuffer) {
        return framebuffer && framebuffer->m_size == model->m_size && framebuffer->m_drmFormat == model->m_drmFormat;
    });
    if (match == recent.end())
        match = std::prev(recent.end());
    std::rotate(recent.begin(), match, std::next(match));
    return recent.front();
}

// The blur program and the state its passes need. pass() draws one, from one framebuffer into another of
// the same size; the destructor hands the caller's GL state back without querying (avoids pipeline stalls).
class CBlurPasses {
  public:
    CBlurPasses(int width, int height, float radius, SP<Render::IFramebuffer> callerFramebuffer) :
        m_width(width), m_height(height), m_caller(std::move(callerFramebuffer)) {
        // Each pass overwrites its whole target: blending would mix in the temp FBO's
        // previous contents, a leaked scissor or stencil would leave texels unwritten.
        g_pHyprRenderer->blend(false);
        if (glIsEnabled(GL_SCISSOR_TEST)) {
            glDisable(GL_SCISSOR_TEST);
            Diagnostics::recordStateDesync("scissor on before the blur passes");
        }
        g_pHyprOpenGL->setCapStatus(GL_STENCIL_TEST, false);
        if (glIsEnabled(GL_STENCIL_TEST)) {
            glDisable(GL_STENCIL_TEST);
            Diagnostics::recordStateDesync("stencil on before the blur passes");
        }

        auto shader = g_pHyprOpenGL->useShader(g_pGlobalState->shaderManager.blurShader);
        shader->setUniformMatrix3fv(SHADER_PROJ, 1, GL_FALSE, FULLSCREEN_PROJECTION);
        shader->setUniformInt(SHADER_TEX, 0);
        glUniform1f(uniforms().radius, radius);
        glBindVertexArray(shader->getUniformLocation(SHADER_SHADER_VAO));
        g_pHyprOpenGL->setViewport(0, 0, m_width, m_height);
        g_pHyprOpenGL->setActiveTexture(GL_TEXTURE0);
    }

    ~CBlurPasses() {
        // The viewport must match the re-bound framebuffer's own size.
        g_pHyprRenderer->blend(true); // Hyprland's state at every element boundary
        g_pHyprOpenGL->bindFramebuffer(GL_FRAMEBUFFER, fbId(m_caller));
        glBindVertexArray(0);
        g_pHyprOpenGL->setViewport(0, 0, static_cast<int>(m_caller->m_size.x), static_cast<int>(m_caller->m_size.y));
    }

    CBlurPasses(const CBlurPasses&)            = delete;
    CBlurPasses& operator=(const CBlurPasses&) = delete;

    void horizontal(const SP<Render::IFramebuffer>& from, const SP<Render::IFramebuffer>& to) const { bind(from, to, 1.0f / m_width, 0.0f); }
    void vertical(const SP<Render::IFramebuffer>& from, const SP<Render::IFramebuffer>& to) const { bind(from, to, 0.0f, 1.0f / m_height); }
    static void draw() { glDrawArrays(GL_TRIANGLE_STRIP, 0, 4); }

  private:
    static const SBlurUniforms& uniforms() { return g_pGlobalState->shaderManager.blurUniforms; }

    static void bind(const SP<Render::IFramebuffer>& from, const SP<Render::IFramebuffer>& to, float directionX, float directionY) {
        g_pHyprOpenGL->bindFramebuffer(GL_FRAMEBUFFER, fbId(to));
        from->getTexture()->bind();
        glUniform2f(uniforms().direction, directionX, directionY);
    }

    int                      m_width, m_height;
    SP<Render::IFramebuffer> m_caller;
};

void blurBackground(Render::CRenderContext& ctx, SP<Render::IFramebuffer> sampleFramebuffer, float radius,
                     int iterations, SP<Render::IFramebuffer> callerFramebuffer,
                     SP<Render::IFramebuffer>* temporaryFramebuffer) {
    if (!sampleFramebuffer || !callerFramebuffer || radius <= 0.0f || iterations <= 0 || !g_pGlobalState->shaderManager.isInitialized())
        return;

    Diagnostics::CScopedStageTimer stageTimer(ctx, Diagnostics::EStage::BlurBackground);

    const int width  = static_cast<int>(sampleFramebuffer->m_size.x);
    const int height = static_cast<int>(sampleFramebuffer->m_size.y);

    // Two ping-pong passes (horizontal, vertical) per iteration.
    if (const auto monitor = ctx.m_data.pMonitor.lock())
        Diagnostics::recordBlurPasses(monitor->m_id, static_cast<uint64_t>(iterations) * 2, 2.0 * iterations * width * height);

    auto& blurTempFramebuffer = temporaryFramebuffer ? *temporaryFramebuffer : recentFramebuffer(g_pGlobalState->blurTempFramebuffers, sampleFramebuffer);
    if (!matchFramebuffer(blurTempFramebuffer, sampleFramebuffer, "hyprglass-blur-temp") || !sampleFramebuffer->getTexture())
        return;

    const CBlurPasses passes(width, height, radius, callerFramebuffer);

    // Ping-pong at full resolution: sampleFramebuffer ↔ blurTempFramebuffer
    for (int iteration = 0; iteration < iterations; iteration++) {
        passes.horizontal(sampleFramebuffer, blurTempFramebuffer);
        passes.draw();
        passes.vertical(blurTempFramebuffer, sampleFramebuffer);
        passes.draw();
    }
}

bool refreshArea(Render::CRenderContext& ctx, const SP<Render::IFramebuffer>& sample, const SP<Render::IFramebuffer>& source, const CBox& box,
                 const PartialBlur::SPlan& plan, const PartialBlur::SReach& reach, const SBlur& blur) {
    if (!sample || !sample->getTexture() || !source || !g_pGlobalState->shaderManager.isInitialized())
        return false;

    SSampleMap map;
    // no blur: the backdrop goes straight into the sample
    if (reach.blurTexels() == 0) {
        auto target = sample;
        sampleBackground(ctx, target, source, box, map, blur.downscale, &plan.output);
        g_pHyprOpenGL->bindFramebuffer(GL_FRAMEBUFFER, fbId(source));
        return true;
    }

    auto& input = recentFramebuffer(g_pGlobalState->blurInputFramebuffers, sample);
    auto& temp  = recentFramebuffer(g_pGlobalState->blurTempFramebuffers, sample);
    if (!matchFramebuffer(input, sample, "hyprglass-blur-input") || !matchFramebuffer(temp, sample, "hyprglass-blur-temp"))
        return false;

    sampleBackground(ctx, input, source, box, map, blur.downscale, &plan.input);

    Diagnostics::CScopedStageTimer stageTimer(ctx, Diagnostics::EStage::BlurBackground);

    const int   width  = static_cast<int>(sample->m_size.x);
    const int   height = static_cast<int>(sample->m_size.y);
    const CBox  texels{0.0, 0.0, static_cast<double>(width), static_cast<double>(height)};
    double      drawn = 0.0;

    // The passes of blurBackground(), each clipped to what the later ones read. The last one writes the
    // sample: until then it keeps the blurred rest, which the passes must never see.
    {
        const CBlurPasses passes(width, height, blur.radius, source);
        for (int iteration = 0; iteration < reach.iterations; iteration++) {
            const CRegion across = PartialBlur::horizontalTarget(plan.output, reach, iteration, texels);
            const CRegion down   = PartialBlur::verticalTarget(plan.output, reach, iteration, texels);
            passes.horizontal(input, temp);
            drawInside(ctx, across, CBlurPasses::draw);
            passes.vertical(temp, iteration + 1 == reach.iterations ? sample : input);
            drawInside(ctx, down, CBlurPasses::draw);
            drawn += PartialBlur::areaOf(across) + PartialBlur::areaOf(down);
        }
    }

    if (const auto monitor = ctx.m_data.pMonitor.lock())
        Diagnostics::recordBlurPasses(monitor->m_id, static_cast<uint64_t>(reach.iterations) * 2, drawn);
    return true;
}

bool buildFrostCopy(Render::CRenderContext& ctx, const SP<Render::IFramebuffer>& sample, SP<Render::IFramebuffer>& copy,
                    SP<Render::IFramebuffer>& temporary, int shrink, float radius, int iterations,
                    const SP<Render::IFramebuffer>& callerFramebuffer) {
    if (!sample || !callerFramebuffer || !g_pGlobalState->shaderManager.isInitialized())
        return false;

    const int sampleWidth  = static_cast<int>(sample->m_size.x);
    const int sampleHeight = static_cast<int>(sample->m_size.y);
    const int width        = std::max(1, sampleWidth / shrink);
    const int height       = std::max(1, sampleHeight / shrink);
    if (sampleWidth < 1 || sampleHeight < 1)
        return false;

    if (!copy)
        copy = g_pHyprRenderer->createFB("hyprglass-frost");
    if (copy->m_size.x != width || copy->m_size.y != height || copy->m_drmFormat != sample->m_drmFormat)
        copy->alloc(width, height, sample->m_drmFormat);

    // Dropped, so the caller sees a missing copy and retries rather than drawing a texture-less one.
    if (!copy->isAllocated() || !copy->getTexture()) {
        copy.reset();
        return false;
    }

    // same as the sample blit: the render pass's damage scissor would clip it
    g_pHyprOpenGL->setCapStatus(GL_SCISSOR_TEST, false);
    if (glIsEnabled(GL_SCISSOR_TEST)) {
        glDisable(GL_SCISSOR_TEST);
        Diagnostics::recordStateDesync("scissor on before the frost blit");
    }

    g_pHyprOpenGL->bindFramebuffer(GL_READ_FRAMEBUFFER, fbId(sample));
    g_pHyprOpenGL->bindFramebuffer(GL_DRAW_FRAMEBUFFER, fbId(copy));
    glBlitFramebuffer(0, 0, sampleWidth, sampleHeight, 0, 0, width, height, GL_COLOR_BUFFER_BIT, GL_LINEAR);

    blurBackground(ctx, copy, radius, iterations, callerFramebuffer, &temporary);

    // blurBackground() returns without binding when it has nothing to blur
    g_pHyprOpenGL->bindFramebuffer(GL_FRAMEBUFFER, fbId(callerFramebuffer));
    return true;
}

// The optional effects (ShaderVariants.hpp) this draw's resolved settings turn on.
// Must stay GLASS_FEATURE_NONE whenever every effect is at its off value, so the
// draw runs the default program, or its GLASS_FEATURE_PLAIN form.
static GlassFeatureMask glassFeaturesFor(float edgeHeight, float focusLight, bool frost, bool contour) {
    GlassFeatureMask features = GLASS_FEATURE_NONE;
    if (edgeHeight > 0.0f)
        features |= GLASS_FEATURE_LENS_EDGE;
    if (focusLight > 0.0f)
        features |= GLASS_FEATURE_FOCUS_LIGHT;
    if (frost)
        features |= GLASS_FEATURE_FROST;
    if (contour)
        features |= GLASS_FEATURE_CONTOUR;
    return features;
}

static constexpr int FROST_TEXTURE_UNIT   = 2; // 0 is the sample, 1 the layer surface mask
static constexpr int CONTOUR_TEXTURE_UNIT = 3; // layers only, so never at the same time as frost

void applyGlassEffect(Render::CRenderContext& ctx,
                       SP<Render::IFramebuffer> sampleFramebuffer, SP<Render::IFramebuffer> targetFramebuffer,
                       const CBox& box,
                       float alpha, const std::array<float, 4>& radii, float roundingPower,
                       const SSampleMap& sampleMap, const SResolveContext& resolveContext,
                       const SMaskInfo* mask, float focusLight, const SFrostInput* frost, std::optional<float> gainAlpha,
                       const SAdaptiveMap* adaptiveMap) {
    if (!sampleFramebuffer || !targetFramebuffer)
        return;

    Diagnostics::CScopedStageTimer stageTimer(ctx, Diagnostics::EStage::ApplyGlassEffect);

    if (const auto monitor = ctx.m_data.pMonitor.lock())
        Diagnostics::recordGlassPixels(monitor->m_id, box.w * box.h);

    const float edgeHeightValue =
        std::min(resolvePresetFloat(resolveContext, &SPresetValues::edgeHeight, &SOverridableConfig::edgeHeight), EDGE_HEIGHT_MAX);
    // windows only: a masked draw is a layer or an item
    const float focusLightValue = !mask && focusLight > 0.0f ? std::min(focusLight, 1.0f) : 0.0f;
    // windows only, like the light
    const bool  frosted         = !mask && frost && frost->copy && frost->copy->getTexture() && frost->amount > Frost::MINIMUM_AMOUNT;
    // layers only too, and only when the layer has a field to draw
    const bool  wantsContour    = mask && mask->contourTextureId != 0 && mask->contourReferencePx > 0.0f;
    const bool  mapped          = adaptiveMap && adaptiveMap->texture != 0;
    // a rounding_power window rule bypasses Hyprland's [2, 10] clamp; <= 0 is NaN in the SDF
    const float safeRoundingPower = std::max(roundingPower, 1.0f);

    const float noiseStrengthValue    = resolvePresetFloat(resolveContext, &SPresetValues::noiseStrength, &SOverridableConfig::noiseStrength);
    const float refractionFlowValue   = resolvePresetFloat(resolveContext, &SPresetValues::refractionFlow, &SOverridableConfig::refractionFlow);
    const float refractionSpreadValue = resolvePresetFloat(resolveContext, &SPresetValues::refractionSpread, &SOverridableConfig::refractionSpread);
    const float bevelStrengthValue    = resolvePresetFloat(resolveContext, &SPresetValues::bevelStrength, &SOverridableConfig::bevelStrength);
    const float specularAngleValue    = resolvePresetFloat(resolveContext, &SPresetValues::specularAngle, &SOverridableConfig::specularAngle);
    // the same bounds as the shader's own (the HAS_ macros in Shaders.hpp)
    const bool  plain = !mask && !mapped && safeRoundingPower == 2.0f && noiseStrengthValue <= 0.001f && refractionFlowValue <= 0.001f &&
        refractionSpreadValue >= 0.999f && bevelStrengthValue <= 0.001f && std::fabs(specularAngleValue) <= 0.001f;

    const auto  features = glassFeaturesFor(edgeHeightValue, focusLightValue, frosted, wantsContour) | (plain ? GLASS_FEATURE_PLAIN : GLASS_FEATURE_NONE);

    // Before any GL binding: a variant's first use compiles it, which rebinds the VAO and array buffer.
    const auto& program  = g_pGlobalState->shaderManager.glassProgram(features);
    const auto& uniforms = program.uniforms;
    // A variant that failed to compile falls back to the default program: the layer then keeps its rectangle.
    const bool  contoured = wantsContour && (program.features & GLASS_FEATURE_CONTOUR);

    // No transform: the pass is drawn unrotated, as Hyprland's own elements project their boxes.
    Mat3x3 glMatrix = g_pHyprRenderer->projectBoxToTarget(ctx, box);
    auto texture    = sampleFramebuffer->getTexture();

    glMatrix.transpose();

    g_pHyprOpenGL->bindFramebuffer(GL_FRAMEBUFFER, fbId(targetFramebuffer));
    g_pHyprOpenGL->setActiveTexture(GL_TEXTURE0);
    texture->bind();

    if (frosted) {
        g_pHyprOpenGL->setActiveTexture(GL_TEXTURE0 + FROST_TEXTURE_UNIT);
        frost->copy->getTexture()->bind();
        g_pHyprOpenGL->setActiveTexture(GL_TEXTURE0);
    }

    if (contoured) {
        g_pHyprOpenGL->setActiveTexture(GL_TEXTURE0 + CONTOUR_TEXTURE_UNIT);
        glBindTexture(GL_TEXTURE_2D, mask->contourTextureId);
        g_pHyprOpenGL->setActiveTexture(GL_TEXTURE0);
    }

    // Layers only: bind the temp FBO texture (rendered surface) on texture unit 1.
    // The shader samples it to mask glass to visible content and composite surface on top.
    // Windows pass mask=nullptr so this block is skipped.
    if (mask && mask->textureId != 0) {
        g_pHyprOpenGL->setActiveTexture(GL_TEXTURE1);
        glBindTexture(mask->target, mask->textureId);
        g_pHyprOpenGL->setActiveTexture(GL_TEXTURE0);
    }

    auto shader = g_pHyprOpenGL->useShader(program.shader);

    shader->setUniformMatrix3fv(SHADER_PROJ, 1, GL_FALSE, glMatrix.getMatrix());
    shader->setUniformInt(SHADER_TEX, 0);

    const auto fullSize = Vector2D(box.width, box.height);
    shader->setUniformFloat2(SHADER_FULL_SIZE,
        static_cast<float>(fullSize.x), static_cast<float>(fullSize.y));

    // The glass shape within the drawn box (see SMaskInfo::glassBoxSizePx): only
    // subsurface items and shaped layers set one; the sentinel (negative) means the whole box.
    // Bezel, lens and refraction are sized and centred on it, not on the drawn box.
    Vector2D glassBoxOffsetPx{0.0, 0.0};
    Vector2D glassBoxSizePx = fullSize;
    if (mask && !contoured && mask->glassBoxSizePx.x >= 0.0 && mask->glassBoxSizePx.y >= 0.0) {
        glassBoxOffsetPx = mask->glassBoxOffsetPx;
        glassBoxSizePx   = mask->glassBoxSizePx;
    }
    glUniform2f(uniforms.glassBoxOffsetPx, static_cast<float>(glassBoxOffsetPx.x), static_cast<float>(glassBoxOffsetPx.y));
    glUniform2f(uniforms.glassBoxSizePx, static_cast<float>(glassBoxSizePx.x), static_cast<float>(glassBoxSizePx.y));
    // x / x is exactly 1 and 0 / x exactly 0, so the whole-box case maps uv to itself bit for bit
    glUniform2f(uniforms.glassUVScale,
        static_cast<float>(glassBoxSizePx.x > 0.0 ? fullSize.x / glassBoxSizePx.x : 1.0),
        static_cast<float>(glassBoxSizePx.y > 0.0 ? fullSize.y / glassBoxSizePx.y : 1.0));
    glUniform2f(uniforms.glassUVOffset,
        static_cast<float>(glassBoxSizePx.x > 0.0 ? glassBoxOffsetPx.x / glassBoxSizePx.x : 0.0),
        static_cast<float>(glassBoxSizePx.y > 0.0 ? glassBoxOffsetPx.y / glassBoxSizePx.y : 0.0));

    // Reciprocals computed once per draw instead of once per pixel in the shader.
    // a contoured layer's edge is measured against a card's size, not the layer's
    const float minDimensionPx = contoured ? mask->contourReferencePx : static_cast<float>(std::min(glassBoxSizePx.x, glassBoxSizePx.y));
    glUniform2f(uniforms.invFullSize,
        1.0f / static_cast<float>(fullSize.x), 1.0f / static_cast<float>(fullSize.y));
    glUniform1f(uniforms.invRoundingPower, 1.0f / safeRoundingPower);

    const auto  monitor            = ctx.m_data.pMonitor.lock();
    const float monitorScale       = monitor && monitor->m_scale > 0.0f ? monitor->m_scale : 1.0f;
    const float edgeThicknessValue = effectiveEdgeThickness(
        resolvePresetFloat(resolveContext, &SPresetValues::edgeThickness, &SOverridableConfig::edgeThickness),
        resolvePresetFloat(resolveContext, &SPresetValues::edgeThicknessPx, &SOverridableConfig::edgeThicknessPx),
        monitorScale, minDimensionPx);
    const float lensDistortionValue = resolvePresetFloat(resolveContext, &SPresetValues::lensDistortion, &SOverridableConfig::lensDistortion);
    // Epsilon guard matches the shader's own degenerate-size behaviour (bezelWidthPx == 0 would divide by zero).
    glUniform1f(uniforms.invBezelWidthPx, 1.0f / std::max(edgeThicknessValue * minDimensionPx, 1e-4f));
    glUniform1f(uniforms.lensMaxPx, lensDistortionValue * minDimensionPx * 0.006f);

    // inf * 0 at a square lens corner would give NaN offsets
    const float refractionStrengthValue = resolvePresetFloat(
        resolveContext, &SPresetValues::refractionStrength, &SOverridableConfig::refractionStrength, GlobalDefaults::REFRACTION_STRENGTH);
    glUniform1f(uniforms.refractionStrength,  std::isfinite(refractionStrengthValue) ? refractionStrengthValue : 0.0f);
    glUniform1f(uniforms.noiseStrength,       noiseStrengthValue);
    glUniform1f(uniforms.chromaticAberration, resolvePresetFloat(resolveContext, &SPresetValues::chromaticAberration, &SOverridableConfig::chromaticAberration));
    glUniform1f(uniforms.fresnelStrength,     resolvePresetFloat(resolveContext, &SPresetValues::fresnelStrength, &SOverridableConfig::fresnelStrength));
    glUniform1f(uniforms.specularStrength,    resolvePresetFloat(resolveContext, &SPresetValues::specularStrength, &SOverridableConfig::specularStrength));
    glUniform1f(uniforms.specularAngle,       specularAngleValue);
    glUniform1f(uniforms.glassOpacity,        resolvePresetFloat(resolveContext, &SPresetValues::glassOpacity, &SOverridableConfig::glassOpacity, GlobalDefaults::GLASS_OPACITY) * alpha);
    glUniform1f(uniforms.edgeThickness,       edgeThicknessValue);
    glUniform1f(uniforms.lensDistortion,      lensDistortionValue);
    glUniform1f(uniforms.refractionFlow,      refractionFlowValue);
    glUniform1f(uniforms.refractionSpread,    refractionSpreadValue);
    glUniform1f(uniforms.fresnelTint,         resolvePresetFloat(resolveContext, &SPresetValues::fresnelTint, &SOverridableConfig::fresnelTint));
    glUniform1f(uniforms.bevelStrength,       bevelStrengthValue);
    glUniform1f(uniforms.bevelSize,           resolvePresetFloat(resolveContext, &SPresetValues::bevelSize, &SOverridableConfig::bevelSize));
    glUniform1f(uniforms.bevelTint,           resolvePresetFloat(resolveContext, &SPresetValues::bevelTint, &SOverridableConfig::bevelTint));
    glUniform1f(uniforms.bevelAngle,          resolvePresetFloat(resolveContext, &SPresetValues::bevelAngle, &SOverridableConfig::bevelAngle));
    glUniform1f(uniforms.bevelShadow,         resolvePresetFloat(resolveContext, &SPresetValues::bevelShadow, &SOverridableConfig::bevelShadow));

    // bevel width is defined in logical px; scale it to framebuffer px per monitor
    glUniform1f(uniforms.monitorScale, monitorScale);

    if (features & GLASS_FEATURE_LENS_EDGE) {
        const float reflection =
            resolvePresetFloat(resolveContext, &SPresetValues::fresnelReflection, &SOverridableConfig::fresnelReflection);
        glUniform1f(uniforms.lensHeightPx, edgeHeightValue * monitorScale);
        glUniform1f(uniforms.lensReflection, reflection > 0.0f ? std::min(reflection, 1.0f) : 0.0f);
        glUniform1f(uniforms.lensReflectionReachPx, LENS_REFLECTION_REACH_PX);
    }

    if (features & GLASS_FEATURE_FOCUS_LIGHT) {
        const int64_t focusLightColorValue =
            resolvePresetInt(resolveContext, &SPresetValues::focusLightColor, &SOverridableConfig::focusLightColor);
        glUniform1f(uniforms.focusLight, focusLightValue);
        glUniform3f(uniforms.focusLightColor,
            static_cast<float>((focusLightColorValue >> 24) & 0xFF) / 255.0f,
            static_cast<float>((focusLightColorValue >> 16) & 0xFF) / 255.0f,
            static_cast<float>((focusLightColorValue >> 8) & 0xFF) / 255.0f);
        glUniform1f(uniforms.focusLightColorAlpha,
            static_cast<float>(focusLightColorValue & 0xFF) / 255.0f);
    }

    if (features & GLASS_FEATURE_FROST) {
        glUniform1i(uniforms.frostTex, FROST_TEXTURE_UNIT);
        glUniform1f(uniforms.frostAmount, std::min(frost->amount, 1.0f));
    }

    if (contoured) {
        glUniform1i(uniforms.contourTex, CONTOUR_TEXTURE_UNIT);
        glUniform2f(uniforms.contourUVScale, static_cast<float>(mask->contourUVScale.x), static_cast<float>(mask->contourUVScale.y));
        glUniform1f(uniforms.contourReferencePx, mask->contourReferencePx);
        glUniform1f(uniforms.contourReachPx, mask->contourReachPx);
    }

    uploadThemeUniforms(resolveContext, program);

    const STint tint = resolveTint(resolveContext);
    glUniform3f(uniforms.tintColor, tint.color.r, tint.color.g, tint.color.b);
    glUniform1f(uniforms.tintAlpha, tint.alpha);
    // with no gain drawn its colour is not resolved: the shader mixes it in at alpha 0
    if (gainAlpha || mapped) {
        const SurfaceContrast::SRgb gain = resolveGainColor(resolveContext);
        glUniform3f(uniforms.gainColor, gain.r, gain.g, gain.b);
    }
    glUniform1f(uniforms.gainAlpha, gainAlpha.value_or(0.0f));

    // adaptive_mode = local: the map on its own unit; every draw says whether it is used, the program keeps its uniforms
    if (mapped) {
        g_pHyprOpenGL->setActiveTexture(GL_TEXTURE0 + ADAPTIVE_MAP_TEXTURE_UNIT);
        glBindTexture(GL_TEXTURE_2D, adaptiveMap->texture);
        g_pHyprOpenGL->setActiveTexture(GL_TEXTURE0);
        glUniform1i(uniforms.adaptiveLocal, 1);
        glUniform1i(uniforms.adaptiveMap, ADAPTIVE_MAP_TEXTURE_UNIT);
        glUniform2f(uniforms.adaptiveMapSize, static_cast<float>(adaptiveMap->width), static_cast<float>(adaptiveMap->height));
        glUniform2f(uniforms.adaptiveMapUVScale, static_cast<float>(adaptiveMap->uvScale.x), static_cast<float>(adaptiveMap->uvScale.y));
        glUniform2f(uniforms.adaptiveMapUVOffset, static_cast<float>(adaptiveMap->uvOffset.x), static_cast<float>(adaptiveMap->uvOffset.y));
    } else {
        glUniform1i(uniforms.adaptiveLocal, 0);
    }

    const int64_t fresnelColorValue = resolvePresetInt(resolveContext, &SPresetValues::fresnelColor, &SOverridableConfig::fresnelColor);
    glUniform3f(uniforms.fresnelColor,
        static_cast<float>((fresnelColorValue >> 24) & 0xFF) / 255.0f,
        static_cast<float>((fresnelColorValue >> 16) & 0xFF) / 255.0f,
        static_cast<float>((fresnelColorValue >> 8) & 0xFF) / 255.0f);
    glUniform1f(uniforms.fresnelColorAlpha,
        static_cast<float>(fresnelColorValue & 0xFF) / 255.0f);

    const int64_t bevelColorValue = resolvePresetInt(resolveContext, &SPresetValues::bevelColor, &SOverridableConfig::bevelColor);
    glUniform3f(uniforms.bevelColor,
        static_cast<float>((bevelColorValue >> 24) & 0xFF) / 255.0f,
        static_cast<float>((bevelColorValue >> 16) & 0xFF) / 255.0f,
        static_cast<float>((bevelColorValue >> 8) & 0xFF) / 255.0f);
    glUniform1f(uniforms.bevelColorAlpha,
        static_cast<float>(bevelColorValue & 0xFF) / 255.0f);

    glUniform2f(uniforms.texUVOffset, static_cast<float>(sampleMap.uvOffset.x), static_cast<float>(sampleMap.uvOffset.y));
    glUniform2f(uniforms.texUVScale, static_cast<float>(sampleMap.uvScale.x), static_cast<float>(sampleMap.uvScale.y));

    // Layers only: enable mask and provide UV mapping from the glass quad into
    // the monitor-sized temp FBO. Windows use useMask=0 (no masking).
    if (mask && mask->textureId != 0) {
        glUniform1i(uniforms.useMask, 1);
        glUniform1i(uniforms.maskTex, 1);
        glUniform2f(uniforms.maskUVOffset,
            static_cast<float>(mask->uvOffset.x),
            static_cast<float>(mask->uvOffset.y));
        glUniform2f(uniforms.maskUVScale,
            static_cast<float>(mask->uvScale.x),
            static_cast<float>(mask->uvScale.y));
        glUniform1f(uniforms.maskAlphaThreshold, mask->alphaThreshold);
        glUniform1f(uniforms.maskCoverage, mask->coverage);
        glUniform1i(uniforms.maskMode, mask->maskMode);
        glUniform1i(uniforms.regionRectCount, mask->regionRectCount);
        if (mask->regionRectCount > 0)
            glUniform4fv(uniforms.regionRects, mask->regionRectCount,
                         reinterpret_cast<const float*>(mask->regionRects.data()));
        glUniform2f(uniforms.sampleUVOffset,
            static_cast<float>(mask->sampleUVOffset.x), static_cast<float>(mask->sampleUVOffset.y));
        glUniform2f(uniforms.sampleUVScale,
            static_cast<float>(mask->sampleUVScale.x), static_cast<float>(mask->sampleUVScale.y));
    } else {
        glUniform1i(uniforms.useMask, 0);
        glUniform1f(uniforms.maskAlphaThreshold, 0.001f);
        glUniform1f(uniforms.maskCoverage, 0.0f);
        glUniform1i(uniforms.maskMode, 0);
        glUniform1i(uniforms.regionRectCount, 0);
        // Windows, and layers outside PROTOCOL_REGION, always sample the same
        // box they draw — identity, since this shader program's uniforms
        // persist across draws that don't set them (a prior region-mode
        // layer's non-identity value would otherwise leak into this draw).
        glUniform2f(uniforms.sampleUVOffset, 0.0f, 0.0f);
        glUniform2f(uniforms.sampleUVScale, 1.0f, 1.0f);
    }

    glUniform4f(uniforms.radii, radii[0], radii[1], radii[2], radii[3]);
    shader->setUniformFloat(SHADER_ROUNDING_POWER, safeRoundingPower);

    glBindVertexArray(shader->getUniformLocation(SHADER_SHADER_VAO));

    // Only finalDamage is copied to the screen, and elementDamage (which finalDamage is a
    // subset of) already covers every pixel we're visible at, so scissoring to the damage
    // clips no pixel that would otherwise reach the screen.
    CBox damageExtents = ctx.m_data.damage.copy().intersect(box).getExtents();
    g_pHyprOpenGL->scissor(ctx, damageExtents.w > 0 && damageExtents.h > 0 ? damageExtents : box, ctx.m_data.transformDamage);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    g_pHyprOpenGL->scissor(ctx, nullptr);
}

} // namespace GlassRenderer
