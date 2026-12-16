#include "ContrastMeter.hpp"
#include "Diagnostics.hpp"
#include "Globals.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <vector>
#include <GLES3/gl32.h>
#include <hyprland/src/render/OpenGL.hpp>
#include <hyprland/src/render/Renderer.hpp>

namespace SurfaceContrast {

namespace {

constexpr GLsizeiptr READBACK_BYTES = static_cast<GLsizeiptr>(MAP_MAX_CELLS) * 4; // the larger of the two grids

// Maps the VAO's [0,1] positions to clip space, as blurBackground() does.
constexpr std::array<float, 9> FULLSCREEN_PROJECTION = {
    2.0f, 0.0f, 0.0f,
    0.0f, 2.0f, 0.0f,
   -1.0f,-1.0f, 1.0f,
};

// GL objects of meters that went away. A destructor may run with no GL context current,
// so they are deleted by the next draw instead.
struct SDiscarded {
    std::vector<GLuint> buffers;
    std::vector<GLsync> fences;
    std::vector<GLuint> textures;
};
SDiscarded s_discarded;

GLuint framebufferId(const SP<Render::IFramebuffer>& framebuffer) {
    return dynamic_cast<Render::GL::CGLFramebuffer*>(framebuffer.get())->getFBID();
}

bool sameRgb(const SRgb& a, const SRgb& b) {
    return a.r == b.r && a.g == b.g && a.b == b.b;
}

bool sameSettings(const SSettings& a, const SSettings& b) {
    return a.tone.brightness == b.tone.brightness && a.tone.contrast == b.tone.contrast && a.tone.saturation == b.tone.saturation &&
           a.tone.vibrancy == b.tone.vibrancy && a.tone.vibrancyDarkness == b.tone.vibrancyDarkness &&
           a.tone.adaptiveDim == b.tone.adaptiveDim && a.tone.adaptiveBoost == b.tone.adaptiveBoost && sameRgb(a.tint, b.tint) &&
           sameRgb(a.gain, b.gain) && sameRgb(a.text, b.text) && a.styleAlpha == b.styleAlpha && a.target == b.target && a.spreadPx == b.spreadPx &&
           a.gainFloor == b.gainFloor && a.gainCeiling == b.gainCeiling;
}

} // namespace

CContrastMeter::~CContrastMeter() {
    discardGlObjects();
}

void CContrastMeter::flushDiscarded() {
    if (s_discarded.buffers.empty() && s_discarded.fences.empty() && s_discarded.textures.empty())
        return;

    for (const auto fence : s_discarded.fences)
        glDeleteSync(fence);
    if (!s_discarded.buffers.empty())
        glDeleteBuffers(static_cast<GLsizei>(s_discarded.buffers.size()), s_discarded.buffers.data());

    if (!s_discarded.textures.empty())
        glDeleteTextures(static_cast<GLsizei>(s_discarded.textures.size()), s_discarded.textures.data());
    s_discarded.textures.clear();
    s_discarded.fences.clear();
    s_discarded.buffers.clear();
}

void CContrastMeter::discardGlObjects() noexcept {
    if (m_buffer != 0) {
        s_discarded.buffers.push_back(m_buffer);
        m_buffer = 0;
    }
    if (m_fence) {
        s_discarded.fences.push_back(m_fence);
        m_fence = nullptr;
    }
    if (m_mapTex != 0) {
        s_discarded.textures.push_back(m_mapTex);
        m_mapTex = 0;
    }
    m_mapGrid = {0, 0};
    m_polls = 0;
}

void CContrastMeter::release() noexcept {
    // called every draw of a surface that measures nothing: holding nothing is the common case
    if (!m_ease.seen() && !m_localEase.seen() && !m_target && m_buffer == 0 && m_mapTex == 0 && !m_fence && !m_measureOwed && !m_haveCells && !m_asked)
        return;

    discardGlObjects();
    m_target.reset();
    m_measureOwed = false;
    m_haveCells   = false;
    m_asked       = false;
    m_targetValid = false;
    m_ease.reset();
    m_localEase.reset();
    m_mapDirty = false;
    m_lastBox  = {-1.0, -1.0};
}

void CContrastMeter::abandonReadback() noexcept {
    // runs from update(), with the context current; the measure is not asked for again until the sample changes
    if (m_fence) {
        glDeleteSync(m_fence);
        m_fence = nullptr;
    }
    m_polls = 0;
}

bool CContrastMeter::reduceAndRequest(MONITORID monitor, const SP<Render::IFramebuffer>& sample, const GlassRenderer::SSampleMap& map,
                                      const SP<Render::IFramebuffer>& caller, SGrid grid, bool local) {
    // Before any GL binding: the first use compiles the program, which rebinds the VAO and array buffer.
    const auto* program = g_pGlobalState->shaderManager.contrastReduceProgram();
    if (!program)
        return false;

    // Allocation re-binds the renderer's own framebuffer and viewport; everything below binds its own.
    if (!m_target)
        m_target = Render::renderer()->createFB("hyprglass-contrast");
    if (m_target->m_size.x != MAP_MAX_AXIS || m_target->m_size.y != MAP_MAX_AXIS)
        m_target->alloc(MAP_MAX_AXIS, MAP_MAX_AXIS);
    if (!m_target->isAllocated() || !m_target->getTexture()) {
        m_target.reset();
        return false;
    }

    if (m_buffer == 0) {
        glGenBuffers(1, &m_buffer);
        glBindBuffer(GL_PIXEL_PACK_BUFFER, m_buffer);
        glBufferData(GL_PIXEL_PACK_BUFFER, READBACK_BYTES, nullptr, GL_STREAM_READ);
        glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    }

    // The pass overwrites its whole target: a leaked scissor or stencil would leave cells
    // unwritten, blending would mix in what the target held before.
    Render::GL::gl()->setCapStatus(GL_SCISSOR_TEST, false);
    if (glIsEnabled(GL_SCISSOR_TEST)) {
        glDisable(GL_SCISSOR_TEST);
        Diagnostics::recordStateDesync("scissor on before the contrast pass");
    }
    Render::GL::gl()->setCapStatus(GL_STENCIL_TEST, false);
    if (glIsEnabled(GL_STENCIL_TEST)) {
        glDisable(GL_STENCIL_TEST);
        Diagnostics::recordStateDesync("stencil on before the contrast pass");
    }
    Render::renderer()->blend(false);
    Render::GL::gl()->setViewport(0, 0, grid.nx, grid.ny);
    Render::GL::gl()->setActiveTexture(GL_TEXTURE0);

    auto shader = Render::GL::gl()->useShader(program->shader);
    shader->setUniformMatrix3fv(SHADER_PROJ, 1, GL_FALSE, FULLSCREEN_PROJECTION);
    glUniform1i(program->tex, 0);
    glUniform2f(program->cells, static_cast<float>(grid.nx), static_cast<float>(grid.ny));
    glUniform2f(program->boxUVOffset, static_cast<float>(map.uvOffset.x), static_cast<float>(map.uvOffset.y));
    glUniform2f(program->boxUVScale, static_cast<float>(map.uvScale.x), static_cast<float>(map.uvScale.y));
    glBindVertexArray(shader->getUniformLocation(SHADER_SHADER_VAO));
    Render::GL::gl()->bindFramebuffer(GL_FRAMEBUFFER, framebufferId(m_target));
    sample->getTexture()->bind();
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);

    // Into the pack buffer, so the call returns at once; the fence says when it can be mapped.
    glBindBuffer(GL_PIXEL_PACK_BUFFER, m_buffer);
    glReadPixels(0, 0, grid.nx, grid.ny, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    m_fence = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    // a fence in a command stream nobody flushes would not signal before the frame ends
    glFlush();
    m_polls = 0;

    // Hand back the state blurBackground() hands back: Hyprland's blending at every element
    // boundary, the caller's framebuffer and the viewport of its own size.
    Render::renderer()->blend(true);
    Render::GL::gl()->bindFramebuffer(GL_FRAMEBUFFER, framebufferId(caller));
    glBindVertexArray(0);
    Render::GL::gl()->setViewport(0, 0, static_cast<int>(caller->m_size.x), static_cast<int>(caller->m_size.y));

    m_reqGrid  = grid;
    m_reqLocal = local;
    Diagnostics::recordContrastPass(monitor);
    return m_fence != nullptr;
}

void CContrastMeter::poll(MONITORID monitor) {
    if (!m_fence)
        return;

    const GLenum status = glClientWaitSync(m_fence, 0, 0);
    if (status == GL_TIMEOUT_EXPIRED) {
        if (++m_polls >= MAX_PENDING_POLLS)
            abandonReadback();
        return;
    }
    if (status != GL_ALREADY_SIGNALED && status != GL_CONDITION_SATISFIED) {
        abandonReadback();
        return;
    }

    glBindBuffer(GL_PIXEL_PACK_BUFFER, m_buffer);
    const int  count = m_reqGrid.nx * m_reqGrid.ny;
    const auto* bytes = static_cast<const uint8_t*>(glMapBufferRange(GL_PIXEL_PACK_BUFFER, 0, static_cast<GLsizeiptr>(count) * 4, GL_MAP_READ_BIT));
    if (bytes) {
        for (int i = 0; i < count; i++) {
            const uint8_t* texel = bytes + 4 * i;
            const SCell cell = {{texel[0] / 255.0f, texel[1] / 255.0f, texel[2] / 255.0f}, texel[3] / 255.0f};
            if (m_reqLocal)
                m_localCells[i] = cell;
            else
                m_cells[i] = cell;
        }
        glUnmapBuffer(GL_PIXEL_PACK_BUFFER);

        m_haveCells   = true;
        m_cellsGrid   = m_reqGrid;
        m_mapDirty    = true;
        m_targetValid = false;
        Diagnostics::recordContrastReadback(monitor);
    }
    glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);

    glDeleteSync(m_fence);
    m_fence = nullptr;
    m_polls = 0;
}

// Hyprland's animations:enabled; a key that cannot be read counts as on.
static bool animationsEnabled() {
    const auto& pointer = g_pGlobalState->config.animationsEnabled;
    return !pointer.dataptr || readBoolConfig(pointer);
}

CContrastMeter::SDrive CContrastMeter::drive(const SResolveContext& resolveContext, MONITORID monitor, const SP<Render::IFramebuffer>& sample,
                                             const GlassRenderer::SSampleMap& map, const SP<Render::IFramebuffer>& caller,
                                             const Vector2D& boxLogicalPx) {
    flushDiscarded();

    const EAdaptiveMode mode = resolveAdaptiveMode(resolveContext);
    // nothing to measure: the floor alone, flat
    const auto flatFloor = [&]() {
        release();
        SDrive flat;
        const float floorAlpha = GlassRenderer::adaptiveFloorFor(resolveContext);
        if (floorAlpha > 0.0f) {
            flat.alpha = floorAlpha;
            Diagnostics::recordContrastGain(monitor, floorAlpha, floorAlpha);
        }
        return flat;
    };
    if (mode == EAdaptiveMode::PIXEL)
        return flatFloor();

    if (mode == EAdaptiveMode::LOCAL) {
        const SSettings settings = GlassRenderer::contrastSettingsFor(resolveContext);
        // the map serves the gain and the per-region dim and boost
        if (!(settings.target > 0.0f || settings.tone.adaptiveDim > 0.0f || settings.tone.adaptiveBoost > 0.0f))
            return flatFloor();
        if (!m_local) {
            release();
            m_local = true;
        }
        return updateLocal(monitor, sample, map, caller, settings, boxLogicalPx, animationsEnabled(), std::chrono::steady_clock::now());
    }

    if (GlassRenderer::adaptiveContrastFor(resolveContext) <= 0.0f)
        return flatFloor();
    if (m_local) {
        release();
        m_local = false;
    }

    const auto result = update(monitor, sample, map, caller, GlassRenderer::contrastSettingsFor(resolveContext), animationsEnabled(),
                               std::chrono::steady_clock::now());
    SDrive     out;
    out.alpha      = result.alpha;
    out.needsFrame = result.needsFrame;
    Diagnostics::recordContrastGain(monitor, result.alpha, result.alpha);
    return out;
}

SUpdate CContrastMeter::update(MONITORID monitor, const SP<Render::IFramebuffer>& sample, const GlassRenderer::SSampleMap& map,
                               const SP<Render::IFramebuffer>& caller, const SSettings& settings, bool animated,
                               std::chrono::steady_clock::time_point now) {
    poll(monitor);

    if (!m_asked && !m_haveCells && !m_fence)
        m_measureOwed = true;

    if (m_measureOwed && !m_fence && sample && sample->getTexture() && caller) {
        // not asked for again until the sample changes, whatever comes of it
        m_measureOwed = false;
        m_asked       = true;
        reduceAndRequest(monitor, sample, map, caller, {GRID, GRID}, false);
    }

    // until the cells exist the floor is shown: nothing waits for the GPU
    if (!m_targetValid || !sameSettings(m_lastSettings, settings)) {
        m_cachedTarget = m_haveCells ? targetAlpha(m_cells, settings) : gainFloorOf(settings);
        m_lastSettings = settings;
        m_targetValid  = true;
    }

    const float seconds = std::chrono::duration<float>(now - m_lastStep).count();
    m_lastStep          = now;

    bool moving = false;
    if (animated) {
        moving = m_ease.step(m_cachedTarget, seconds);
    } else {
        m_ease.reset();
        moving = m_ease.step(m_cachedTarget, 0.0f);
    }

    // a pending readback keeps frames coming too: it is picked up on a later draw, even on a still screen
    return {m_ease.alpha(), moving || m_fence != nullptr};
}

CContrastMeter::SDrive CContrastMeter::updateLocal(MONITORID monitor, const SP<Render::IFramebuffer>& sample, const GlassRenderer::SSampleMap& map,
                                                   const SP<Render::IFramebuffer>& caller, const SSettings& settings, const Vector2D& boxLogicalPx,
                                                   bool animated, std::chrono::steady_clock::time_point now) {
    poll(monitor);

    const SGrid grid = gridFor(boxLogicalPx.x, boxLogicalPx.y);

    // the box changed size: measured again, at its new grid, the old map staying until then
    if (m_haveCells && !(grid == m_cellsGrid))
        m_measureOwed = true;
    if (!m_asked && !m_haveCells && !m_fence)
        m_measureOwed = true;

    if (m_measureOwed && !m_fence && sample && sample->getTexture() && caller) {
        m_measureOwed = false;
        m_asked       = true;
        reduceAndRequest(monitor, sample, map, caller, grid, true);
    }

    SDrive result;
    result.needsFrame = m_fence != nullptr;
    // until the first map exists the glass shows the floor, flat: nothing waits for the GPU
    if (gainFloorOf(settings) > 0.0f)
        result.alpha = gainFloorOf(settings);
    if (!m_haveCells)
        return result;

    if (!m_targetValid || !sameSettings(m_lastSettings, settings) || m_lastBox.x != boxLogicalPx.x || m_lastBox.y != boxLogicalPx.y) {
        localTargets(m_localCells, m_cellsGrid, boxLogicalPx.x, boxLogicalPx.y, settings, m_localTargets);
        m_lastSettings = settings;
        m_lastBox      = boxLogicalPx;
        m_targetValid  = true;
        m_mapDirty     = true;
    }

    const float seconds = std::chrono::duration<float>(now - m_lastStep).count();
    m_lastStep          = now;

    bool moving = false;
    if (animated) {
        moving = m_localEase.step(m_localTargets, m_cellsGrid, seconds);
    } else {
        m_localEase.reset();
        moving = m_localEase.step(m_localTargets, m_cellsGrid, 0.0f);
    }

    if (moving || m_mapDirty || m_mapTex == 0) {
        uploadMap();
        m_mapDirty = false;
    }

    float lowest = 2.0f, highest = -1.0f;
    for (int i = 0; i < m_cellsGrid.nx * m_cellsGrid.ny; i++) {
        lowest  = std::min(lowest, m_localEase.values().alpha[i]);
        highest = std::max(highest, m_localEase.values().alpha[i]);
    }
    Diagnostics::recordContrastGain(monitor, lowest, highest);

    result.needsFrame = result.needsFrame || moving;
    result.map.texture = m_mapTex;
    result.map.width   = m_mapGrid.nx;
    result.map.height  = m_mapGrid.ny;
    return result;
}

void CContrastMeter::uploadMap() {
    const SGrid grid  = m_cellsGrid;
    const int   count = grid.nx * grid.ny;
    const auto& values = m_localEase.values();

    std::array<uint8_t, MAP_MAX_CELLS * 4> bytes{};
    for (int i = 0; i < count; i++) {
        bytes[4 * i + 0] = static_cast<uint8_t>(std::lround(std::clamp(values.lum[i], 0.0f, 1.0f) * 255.0f));
        bytes[4 * i + 1] = static_cast<uint8_t>(std::lround(std::clamp(values.alpha[i], 0.0f, 1.0f) * 255.0f));
        bytes[4 * i + 3] = 255;
    }

    // its own unit: the glass pass binds the map there, and unit 0 keeps what it had
    Render::GL::gl()->setActiveTexture(GL_TEXTURE0 + GlassRenderer::ADAPTIVE_MAP_TEXTURE_UNIT);
    if (m_mapTex == 0) {
        glGenTextures(1, &m_mapTex);
        glBindTexture(GL_TEXTURE_2D, m_mapTex);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    } else {
        glBindTexture(GL_TEXTURE_2D, m_mapTex);
    }

    if (!(grid == m_mapGrid)) {
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, grid.nx, grid.ny, 0, GL_RGBA, GL_UNSIGNED_BYTE, bytes.data());
        m_mapGrid = grid;
    } else {
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, grid.nx, grid.ny, GL_RGBA, GL_UNSIGNED_BYTE, bytes.data());
    }
    Render::GL::gl()->setActiveTexture(GL_TEXTURE0);
}

} // namespace SurfaceContrast
