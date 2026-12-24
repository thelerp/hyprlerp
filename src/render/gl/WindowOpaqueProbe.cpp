#include "WindowOpaqueProbe.hpp"
#include "../../output/Damage.hpp"

#include "AsyncReadback.hpp"
#include "../../desktop/rule/windowRule/WindowRuleApplicator.hpp"
#include "../../desktop/view/WLSurface.hpp"
#include "../../desktop/view/window/Window.hpp"
#include "../../protocols/core/Compositor.hpp"
#include "../OpenGL.hpp"
#include "../Renderer.hpp"

#include <GLES3/gl32.h>

#include <algorithm>
#include <chrono>
#include <optional>
#include <unordered_map>

namespace Render::GL::WindowOpaqueProbe {

    namespace {
        using Clock = std::chrono::steady_clock;

        constexpr int         POOL_STEP           = 8; // 8x8 per pass -> 2 passes = 64x64 tiles
        constexpr int         MIN_WINDOW_DIM      = 128;
        constexpr int         STABLE_FRAMES_REQ   = 4;
        constexpr auto        REVERIFY_INTERVAL   = std::chrono::milliseconds(120);
        constexpr size_t      MAX_TRACKED_WINDOWS = 64;

        constexpr const char* POOL_VERT_SRC = R"(#version 310 es
layout(location = 0) in vec2 pos;
layout(location = 1) in vec2 texcoord;
out vec2 v_texcoord;
void main() {
    gl_Position = vec4(pos * 2.0 - 1.0, 0.0, 1.0);
    v_texcoord = texcoord;
}
)";

        constexpr const char* POOL_MIN_FRAG_SRC = R"(#version 310 es
precision highp float;
uniform sampler2D tex;
uniform vec2 invSrcSize;
uniform vec2 outSize;
uniform vec4 cropUv;
in vec2 v_texcoord;
out vec4 fragColor;
void main() {
    vec2 base = floor(v_texcoord * outSize) * 8.0;
    float m = 1.0;
    for (int y = 0; y < 4; ++y) {
        for (int x = 0; x < 4; ++x) {
            vec2 uv = (base + vec2(float(x) * 2.0 + 1.0, float(y) * 2.0 + 1.0)) * invSrcSize;
            vec2 clamped = clamp(uv, cropUv.xy, cropUv.zw);
            vec4 g = textureGather(tex, clamped, 3);
            m = min(m, min(min(g.x, g.y), min(g.z, g.w)));
        }
    }
    fragColor = vec4(0.0, 0.0, 0.0, m >= 0.998 ? 1.0 : 0.0);
}
)";

        struct SMinPoolProgram {
            GLuint prog       = 0;
            GLint  uTex       = -1;
            GLint  uInvSrc    = -1;
            GLint  uOutSize   = -1;
            GLint  uCropUv    = -1;
            bool   initFailed = false;
        };

        SMinPoolProgram g_prog;
        GLuint          g_nearestSampler = 0;

        struct SWindowOpaqueEntry {
            PHLWINDOWREF        window;
            uint64_t            commitSerial = 0;
            uint32_t            texID        = 0;
            Vector2D            bufSize      = {};
            std::optional<CBox> crop;
            int                 stableFrames = 0;

            SAsyncReadbackJob   job;
            int                 gridW      = 0;
            int                 gridH      = 0;
            uint64_t            jobSerial  = 0;
            uint32_t            jobTexID   = 0;
            Vector2D            jobBufSize = {};
            std::optional<CBox> jobCrop;

            bool                probed              = false;
            bool                isOpaque            = false;
            bool                everSeenTranslucent = false;
            bool                needsReverify       = false;
            Clock::time_point   lastVerify          = {};
        };

        std::unordered_map<uintptr_t, SWindowOpaqueEntry> g_entries;

        bool                                              ensureProgram() {
            if (g_prog.prog != 0)
                return true;
            if (g_prog.initFailed)
                return false;

            const GLuint prog = linkProbeProgram(POOL_VERT_SRC, POOL_MIN_FRAG_SRC);
            if (!prog) {
                g_prog.initFailed = true;
                return false;
            }

            g_prog.prog     = prog;
            g_prog.uTex     = glGetUniformLocation(prog, "tex");
            g_prog.uInvSrc  = glGetUniformLocation(prog, "invSrcSize");
            g_prog.uOutSize = glGetUniformLocation(prog, "outSize");
            g_prog.uCropUv  = glGetUniformLocation(prog, "cropUv");
            return true;
        }

        void releaseJobGL(SWindowOpaqueEntry& entry) {
            entry.job.release();
            entry.gridW = 0;
            entry.gridH = 0;
        }

        void pruneStaleEntries() {
            pruneExpiredProbeEntries(g_entries, [](const auto& e) { return e.window.expired(); }, releaseJobGL);
        }

        bool isEligible(const PHLWINDOW& window, const SP<CWLSurfaceResource>& surface, const SP<Render::ITexture>& tex) {
            if (!window || !surface || !tex || !tex->ok() || tex->m_opaque)
                return false;
            if (window->backend().isX11() || window->isSelfFramedCSD())
                return false;
            if (window->m_ruleApplicator->RGBX().valueOrDefault())
                return false;
            if (tex->m_type != Render::TEXTURE_RGBA)
                return false;
            if (!surface->m_current.opaque.empty())
                return false;
            if (surface->m_current.transform != WL_OUTPUT_TRANSFORM_NORMAL || surface->m_current.viewport.hasSource)
                return false;
            if (const auto hlSurf = Desktop::View::CWLSurface::fromResource(surface); hlSurf && hlSurf->m_backdrop.active && !hlSurf->m_backdrop.disabled)
                return false;
            if (tex->m_size.x < MIN_WINDOW_DIM || tex->m_size.y < MIN_WINDOW_DIM)
                return false;
            return true;
        }

        void harvest(SWindowOpaqueEntry& entry) {
            const auto status = entry.job.poll();
            if (status == SAsyncReadbackJob::ePollStatus::PENDING)
                return;
            if (status == SAsyncReadbackJob::ePollStatus::FAILED || entry.gridW <= 0 || entry.gridH <= 0) {
                releaseJobGL(entry);
                return;
            }

            bool                      allOpaq  = false;
            const bool                mappedOk = entry.job.mapAndRead([&](const uint8_t* mapped) { allOpaq = isGridAllOpaque(mapped, entry.gridW, entry.gridH); });

            const uint64_t            jobSerial  = entry.jobSerial;
            const Vector2D            jobBufSize = entry.jobBufSize;
            const std::optional<CBox> jobCrop    = entry.jobCrop;
            releaseJobGL(entry);

            if (mappedOk && jobBufSize == entry.bufSize && jobCrop == entry.crop) {
                const bool wasOpaque = entry.probed && entry.isOpaque;
                if (!allOpaq)
                    entry.everSeenTranslucent = true;
                entry.isOpaque       = allOpaq;
                entry.probed         = true;
                entry.lastVerify     = Clock::now();
                entry.needsReverify  = (jobSerial != entry.commitSerial);

                // If a previously-opaque window genuinely became translucent, damage it so
                // backdrop/blur behind it renders on the next frame.
                if (wasOpaque && !allOpaq) {
                    if (const auto win = entry.window.lock(); win && Render::renderer())
                        Monitor::Damage::window(win);
                }
            }
        }

        void kickProbe(const SP<CWLSurfaceResource>& surface, const SP<Render::ITexture>& tex, SWindowOpaqueEntry& entry) {
            auto& glBackend = Render::GL::gl();
            if (!glBackend || glBackend->m_eglContextVersion < CHyprOpenGLImpl::EGL_CONTEXT_GLES_3_2)
                return;

            if (!ensureProgram())
                return;

            const auto dims = compute2PassPoolDims(sc<int>(tex->m_size.x), sc<int>(tex->m_size.y), POOL_STEP);
            if (!dims.valid())
                return;

            // Compute normalized crop UV bounds so CSD windows cropped by clientGeometryCrop() only test visible texels.
            float u0 = 0.0F, v0 = 0.0F, u1 = 1.0F, v1 = 1.0F;
            if (entry.crop.has_value() && surface->m_current.size.x > 0.0 && surface->m_current.size.y > 0.0) {
                const double sx = tex->m_size.x / surface->m_current.size.x;
                const double sy = tex->m_size.y / surface->m_current.size.y;
                const double x0 = std::clamp(entry.crop->x * sx + 1.5, 0.0, tex->m_size.x - 1.0);
                const double y0 = std::clamp(entry.crop->y * sy + 1.5, 0.0, tex->m_size.y - 1.0);
                const double x1 = std::clamp((entry.crop->x + entry.crop->w) * sx - 1.5, x0 + 1.0, tex->m_size.x);
                const double y1 = std::clamp((entry.crop->y + entry.crop->h) * sy - 1.5, y0 + 1.0, tex->m_size.y);
                u0              = sc<float>(x0 / tex->m_size.x);
                v0              = sc<float>(y0 / tex->m_size.y);
                u1              = sc<float>(x1 / tex->m_size.x);
                v1              = sc<float>(y1 / tex->m_size.y);
            }

            CProbeGLStateGuard stateGuard{glBackend};

            auto&              midRT  = sharedProbeMidRT();
            auto&              gridRT = sharedProbeGridRT();
            if (!midRT.ensure(dims.midW, dims.midH, GL_NEAREST) || !gridRT.ensure(dims.gridW, dims.gridH, GL_NEAREST))
                return;

            glBackend->blend(false);
            glBackend->setCapStatus(GL_SCISSOR_TEST, false);
            glBackend->setCapStatus(GL_STENCIL_TEST, false);
            glBackend->bindVertexArray(glBackend->sharedQuadVao());
            glBackend->setActiveTexture(GL_TEXTURE0);
            glBindSampler(0, ensureProbeSampler(g_nearestSampler, GL_NEAREST));
            glBackend->useRawProgram(g_prog.prog);
            glUniform1i(g_prog.uTex, 0);

            // Pass 1: src -> mid (8x8 bit-exact textureGather min-alpha)
            glBackend->bindFramebuffer(GL_FRAMEBUFFER, midRT.fb);
            glBackend->setViewport(0, 0, dims.midW, dims.midH);
            glUniform2f(g_prog.uInvSrc, 1.0F / sc<float>(dims.srcW), 1.0F / sc<float>(dims.srcH));
            glUniform2f(g_prog.uOutSize, sc<float>(dims.midW), sc<float>(dims.midH));
            glUniform4f(g_prog.uCropUv, u0, v0, u1, v1);
            glBackend->bindTexture(GL_TEXTURE_2D, tex->m_texID);
            glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);

            // Pass 2: mid -> grid (64x64 bit-exact min-alpha)
            glBackend->bindFramebuffer(GL_FRAMEBUFFER, gridRT.fb);
            glBackend->setViewport(0, 0, dims.gridW, dims.gridH);
            glUniform2f(g_prog.uInvSrc, 1.0F / sc<float>(dims.midW), 1.0F / sc<float>(dims.midH));
            glUniform2f(g_prog.uOutSize, sc<float>(dims.gridW), sc<float>(dims.gridH));
            glUniform4f(g_prog.uCropUv, 0.0F, 0.0F, 1.0F, 1.0F);
            glBackend->bindTexture(GL_TEXTURE_2D, midRT.tex);
            glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);

            releaseJobGL(entry);
            if (!entry.job.enqueueRect(dims.gridW, dims.gridH, 1))
                return;

            entry.gridW      = dims.gridW;
            entry.gridH      = dims.gridH;
            entry.jobSerial  = entry.commitSerial;
            entry.jobTexID   = entry.texID;
            entry.jobBufSize = entry.bufSize;
            entry.jobCrop    = entry.crop;
        }
    }

    bool isGridAllOpaque(const uint8_t* rgba, int gridW, int gridH) {
        if (!rgba || gridW <= 0 || gridH <= 0)
            return false;

        const size_t count = sc<size_t>(gridW) * sc<size_t>(gridH);
        for (size_t i = 0; i < count; ++i) {
            if (rgba[i * 4 + 3] < 255)
                return false;
        }
        return true;
    }

    void update(const PHLWINDOW& window, const SP<CWLSurfaceResource>& surface, const SP<Render::ITexture>& tex) {
        if (!isEligible(window, surface, tex)) {
            if (window)
                eraseProbeEntry(g_entries, rc<uintptr_t>(window.get()), releaseJobGL);
            return;
        }

        pruneStaleEntries();
        const uintptr_t key = rc<uintptr_t>(window.get());
        auto            it  = g_entries.find(key);
        if (it == g_entries.end()) {
            if (g_entries.size() >= MAX_TRACKED_WINDOWS)
                return;
            it = g_entries.emplace(key, SWindowOpaqueEntry{.window = window}).first;
        }

        auto& entry = it->second;
        if (entry.window.expired())
            entry.window = window;

        const uint64_t            serial = surface->commitSerial();
        const std::optional<CBox> crop   = window->clientGeometryCrop();

        if (entry.bufSize != tex->m_size || entry.crop != crop) {
            releaseJobGL(entry);
            entry.commitSerial  = serial;
            entry.texID         = tex->m_texID;
            entry.bufSize       = tex->m_size;
            entry.crop          = crop;
            entry.stableFrames  = 0;
            entry.probed        = false;
            entry.isOpaque      = false;
            entry.needsReverify = false;
            entry.lastVerify    = {};
            return;
        }

        if (entry.commitSerial != serial || entry.texID != tex->m_texID) {
            entry.commitSerial = serial;
            entry.texID        = tex->m_texID;
            if (entry.everSeenTranslucent) {
                // Windows known to dynamically animate between solid and translucent (e.g.
                // frosted active sidebars) must drop optimistic opacity immediately on commit
                // so fade-to-glass animations blur from Frame 0 without popping.
                releaseJobGL(entry);
                entry.stableFrames  = 0;
                entry.probed        = false;
                entry.isOpaque      = false;
                entry.needsReverify = false;
                return;
            }
            if (entry.probed)
                entry.needsReverify = true;
        }

        if (entry.job.active()) {
            harvest(entry);
            return;
        }

        if (entry.probed) {
            if (!entry.needsReverify)
                return;
            if ((Clock::now() - entry.lastVerify) < REVERIFY_INTERVAL)
                return;
            kickProbe(surface, tex, entry);
            return;
        }

        ++entry.stableFrames;
        if (entry.stableFrames < STABLE_FRAMES_REQ)
            return;

        kickProbe(surface, tex, entry);
    }

    bool isOpaque(const PHLWINDOW& window, const SP<CWLSurfaceResource>& surface) {
        if (!window || !surface || window->backend().isX11() || window->isSelfFramedCSD())
            return false;
        const auto& tex = surface->m_current.texture;
        if (!tex || tex->m_opaque || tex->m_type != Render::TEXTURE_RGBA || !surface->m_current.opaque.empty())
            return false;
        if (surface->m_current.transform != WL_OUTPUT_TRANSFORM_NORMAL || surface->m_current.viewport.hasSource)
            return false;
        if (const auto hlSurf = Desktop::View::CWLSurface::fromResource(surface); hlSurf && hlSurf->m_backdrop.active && !hlSurf->m_backdrop.disabled)
            return false;

        const auto it = g_entries.find(rc<uintptr_t>(window.get()));
        if (it == g_entries.end())
            return false;

        const auto& entry = it->second;
        if (entry.window.expired() || entry.window.lock() != window)
            return false;
        const auto crop = window->clientGeometryCrop();
        if (!entry.probed || !entry.isOpaque || entry.bufSize != tex->m_size || entry.crop != crop)
            return false;
        if (entry.everSeenTranslucent && (entry.commitSerial != surface->commitSerial() || entry.texID != tex->m_texID))
            return false;
        return true;
    }

    void cleanup() {
        for (auto& [_, entry] : g_entries)
            releaseJobGL(entry);
        g_entries.clear();

        releaseSharedProbeRTs();

        if (g_prog.prog) {
            glDeleteProgram(g_prog.prog);
            g_prog = {};
        }
        if (g_nearestSampler) {
            glDeleteSamplers(1, &g_nearestSampler);
            g_nearestSampler = 0;
        }
    }

}
