#include "SelfFramedProbe.hpp"
#include "../../output/Damage.hpp"

#include "AsyncReadback.hpp"
#include "../../desktop/view/WLSurface.hpp"
#include "../../desktop/view/window/Window.hpp"
#include "../../fullscreen/FullscreenController.hpp"
#include "../../layout/LayoutManager.hpp"
#include "../../protocols/LerpBlur.hpp"
#include "../../protocols/core/Compositor.hpp"
#include "../OpenGL.hpp"
#include "../Renderer.hpp"
#include "../Texture.hpp"

#include <hyprgraphics/egl/Egl.hpp>

#include <drm_fourcc.h>
#include <GLES3/gl32.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <optional>
#include <unordered_map>

namespace Render::GL::SelfFramedProbe {

    namespace {
        using Clock = std::chrono::steady_clock;

        constexpr int    MIN_PROBE_DIM         = 48;
        constexpr int    MIN_INSET_PX          = 2;
        constexpr int    RECT_EDGE_TOLERANCE   = 3;
        constexpr double MIN_INNER_RATIO       = 0.45;
        constexpr double MIN_LOGICAL_INNER_W   = 160.0;
        constexpr double MIN_LOGICAL_INNER_H   = 120.0;
        constexpr int    MAX_INCONCLUSIVE      = 12;
        constexpr int    MAX_INSET_ADJUSTMENTS = 4;
        constexpr auto   RETRY_INTERVAL        = std::chrono::milliseconds(100);
        constexpr auto   CONFIRM_DELAY         = std::chrono::milliseconds(150);
        constexpr size_t MAX_TRACKED_WINDOWS   = 64;

        GLuint           g_readFB     = 0;
        GLuint           g_scratchFB  = 0;
        GLuint           g_scratchTex = 0;
        int              g_scratchW   = 0;
        int              g_scratchH   = 0;

        struct SStripSpec {
            size_t offsetBytes = 0;
            int    x           = 0;
            int    y           = 0;
            int    w           = 0;
            int    h           = 0;
        };

        struct SProbeEntry {
            PHLWINDOWREF      window;
            Vector2D          lastTexSize       = {};
            CBox              lastRawSampleBox  = {};
            Vector2D          lastLogicalSize   = {};
            uint32_t          lastTexID         = 0;
            Clock::time_point lastProbeTime     = {};
            int               inconclusiveCount = 0;
            int               adjustCount       = 0;
            uint8_t           shapedStreak      = 0;
            uint32_t          lastTiledEdges    = 0;
            bool              lastFloating      = false;
            bool              lastOpaqueEmpty   = false;
            bool              probed            = false;
            bool              confirmed         = false;

            // Active async PBO job (destroyed immediately after harvest so idle VRAM == 0).
            SAsyncReadbackJob                   job;
            Vector2D                            pxPerLogical = {1.0, 1.0};
            std::optional<std::array<GLint, 4>> swizzle;
            std::array<SStripSpec, 8>           strips = {};
        };

        std::unordered_map<const void*, SProbeEntry> g_entries;

        void                                         releaseJobGL(SProbeEntry& entry) {
            entry.job.release();
        }

        void pruneExpired() {
            for (auto it = g_entries.begin(); it != g_entries.end();) {
                if (it->second.window.expired()) {
                    releaseJobGL(it->second);
                    it = g_entries.erase(it);
                } else {
                    ++it;
                }
            }
        }

        bool isWideFormat(uint32_t fmt) {
            switch (fmt) {
                case DRM_FORMAT_XRGB2101010:
                case DRM_FORMAT_XBGR2101010:
                case DRM_FORMAT_RGBX1010102:
                case DRM_FORMAT_BGRX1010102:
                case DRM_FORMAT_ARGB2101010:
                case DRM_FORMAT_ABGR2101010:
                case DRM_FORMAT_RGBA1010102:
                case DRM_FORMAT_BGRA1010102:
                case DRM_FORMAT_XRGB16161616F:
                case DRM_FORMAT_XBGR16161616F:
                case DRM_FORMAT_ARGB16161616F:
                case DRM_FORMAT_ABGR16161616F:
                case DRM_FORMAT_XRGB16161616:
                case DRM_FORMAT_XBGR16161616:
                case DRM_FORMAT_ARGB16161616:
                case DRM_FORMAT_ABGR16161616: return true;
                default: return false;
            }
        }

        bool ensureScratch(int width, int height) {
            if (g_scratchFB == 0)
                glGenFramebuffers(1, &g_scratchFB);
            if (g_scratchTex == 0)
                glGenTextures(1, &g_scratchTex);
            if (width > g_scratchW || height > g_scratchH) {
                const int newW = std::max(width, g_scratchW);
                const int newH = std::max(height, g_scratchH);
                if (Render::GL::gl()) {
                    Render::GL::gl()->setActiveTexture(GL_TEXTURE0);
                    Render::GL::gl()->bindTexture(GL_TEXTURE_2D, g_scratchTex);
                } else {
                    glActiveTexture(GL_TEXTURE0);
                    glBindTexture(GL_TEXTURE_2D, g_scratchTex);
                }
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
                glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, newW, newH, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
                if (Render::GL::gl())
                    Render::GL::gl()->bindTexture(GL_TEXTURE_2D, 0);
                else
                    glBindTexture(GL_TEXTURE_2D, 0);
                if (glGetError() != GL_NO_ERROR)
                    return false;
                g_scratchW = newW;
                g_scratchH = newH;
            }
            if (Render::GL::gl())
                Render::GL::gl()->bindFramebuffer(GL_DRAW_FRAMEBUFFER, g_scratchFB);
            else
                glBindFramebuffer(GL_DRAW_FRAMEBUFFER, g_scratchFB);
            glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, g_scratchTex, 0);
            return glCheckFramebufferStatus(GL_DRAW_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
        }

        uint8_t extractAlpha(const uint8_t* px, const std::optional<std::array<GLint, 4>>& swizzle) {
            if (!swizzle)
                return px[3];
            switch ((*swizzle)[3]) {
                case GL_RED: return px[0];
                case GL_GREEN: return px[1];
                case GL_BLUE: return px[2];
                case GL_ALPHA: return px[3];
                case GL_ZERO: return 0;
                default: return 255;
            }
        }

        uint8_t maxAlphaInStrip(const uint8_t* data, size_t pixelCount, const std::optional<std::array<GLint, 4>>& swizzle) {
            uint8_t maxA = 0;
            for (size_t i = 0; i < pixelCount; ++i) {
                const uint8_t a = extractAlpha(data + i * 4, swizzle);
                if (a > maxA) {
                    maxA = a;
                    if (maxA == 255)
                        break;
                }
            }
            return maxA;
        }

        std::vector<uint8_t> extractAlphaVector(const uint8_t* data, size_t pixelCount, const std::optional<std::array<GLint, 4>>& swizzle) {
            std::vector<uint8_t> out(pixelCount);
            for (size_t i = 0; i < pixelCount; ++i)
                out[i] = extractAlpha(data + i * 4, swizzle);
            return out;
        }

        std::optional<std::pair<int, int>> findSolidSpan(const std::vector<uint8_t>& alphas, uint8_t threshold) {
            const int n     = sc<int>(alphas.size());
            int       first = -1;
            int       last  = -1;
            for (int i = 0; i < n; ++i) {
                if (alphas[i] >= threshold) {
                    first = i;
                    break;
                }
            }
            if (first < 0)
                return std::nullopt;
            for (int i = n - 1; i >= first; --i) {
                if (alphas[i] >= threshold) {
                    last = i;
                    break;
                }
            }
            if (last < first)
                return std::nullopt;
            return std::pair<int, int>{first, (n - 1) - last};
        }

        bool hasEdgeCoveringSubsurface(const SP<CWLSurfaceResource>& root) {
            if (!root || root->m_subsurfaces.empty())
                return false;

            const Vector2D rootSize = root->m_current.size;
            bool           touches  = false;
            root->breadthfirst(
                [&](SP<CWLSurfaceResource> s, const Vector2D& offset, void*) {
                    if (touches || !s || s == root || !s->m_mapped || !s->m_current.texture)
                        return;
                    const auto sz = s->m_current.size;
                    if (sz.x < 1.0 || sz.y < 1.0)
                        return;
                    if (offset.x <= 2.0 || offset.y <= 2.0 || offset.x + sz.x >= rootSize.x - 2.0 || offset.y + sz.y >= rootSize.y - 2.0)
                        touches = true;
                },
                nullptr);
            return touches;
        }

        bool isEligible(const PHLWINDOW& window, SP<Render::ITexture>& outTex, CBox& outSampleBox, Vector2D& outPxPerLogical, bool& outOpaqueEmpty) {
            if (!Desktop::View::validMapped(window) || window->backend().isX11() || !window->backend().clientDecorated())
                return false;

            if (window->m_ruleApplicator->RGBX().valueOrDefault())
                return false;

            const auto wlSurf = window->wlSurface();
            const auto root   = wlSurf ? wlSurf->resource() : nullptr;
            if (!root || !root->m_mapped)
                return false;

            if (wlSurf->m_backdrop.active || wlSurf->m_hasBackgroundEffect)
                return false;

            const auto& state = root->m_current;
            const auto  tex   = state.texture;
            if (!tex || !tex->ok() || tex->m_texID == 0 || tex->m_type == Render::TEXTURE_EXTERNAL || tex->m_type == Render::TEXTURE_RGBX || tex->m_opaque)
                return false;

            if (state.transform != WL_OUTPUT_TRANSFORM_NORMAL)
                return false;

            if (!std::isfinite(state.size.x) || !std::isfinite(state.size.y) || state.size.x < 1.0 || state.size.y < 1.0 || !std::isfinite(tex->m_size.x) ||
                !std::isfinite(tex->m_size.y) || tex->m_size.x < MIN_PROBE_DIM || tex->m_size.y < MIN_PROBE_DIM)
                return false;

            if (hasEdgeCoveringSubsurface(root))
                return false;

            // Probe against raw xdg_surface geometry so re-probing after resize converges.
            const CBox rawGeom     = window->backend().geometry().box;
            CBox       logicalCrop = (rawGeom.w >= 1.0 && rawGeom.h >= 1.0) ? rawGeom.intersection(CBox{{}, state.size}) : CBox{{}, state.size};
            if (logicalCrop.w < 1.0 || logicalCrop.h < 1.0)
                logicalCrop = CBox{{}, state.size};

            if (!state.opaque.empty() && CRegion{logicalCrop}.subtract(state.opaque).empty())
                return false;

            const double scale  = std::max(1, state.scale);
            const CBox   source = state.viewport.hasSource ? state.viewport.source : CBox{{}, state.bufferSize / scale};
            if (!std::isfinite(source.x) || !std::isfinite(source.y) || !std::isfinite(source.w) || !std::isfinite(source.h) || source.w <= 0.0 || source.h <= 0.0)
                return false;

            const Vector2D uvScale      = source.size() / state.size;
            const Vector2D pxPerLogical = uvScale * scale;
            if (!std::isfinite(pxPerLogical.x) || !std::isfinite(pxPerLogical.y) || pxPerLogical.x <= 0.0 || pxPerLogical.y <= 0.0)
                return false;

            const double px0 = std::clamp(std::floor((source.x + logicalCrop.x * uvScale.x) * scale), 0.0, tex->m_size.x);
            const double py0 = std::clamp(std::floor((source.y + logicalCrop.y * uvScale.y) * scale), 0.0, tex->m_size.y);
            const double px1 = std::clamp(std::ceil((source.x + (logicalCrop.x + logicalCrop.w) * uvScale.x) * scale), 0.0, tex->m_size.x);
            const double py1 = std::clamp(std::ceil((source.y + (logicalCrop.y + logicalCrop.h) * uvScale.y) * scale), 0.0, tex->m_size.y);
            if (px1 - px0 < MIN_PROBE_DIM || py1 - py0 < MIN_PROBE_DIM)
                return false;

            outTex          = tex;
            outSampleBox    = CBox{px0, py0, px1 - px0, py1 - py0};
            outPxPerLogical = pxPerLogical;
            outOpaqueEmpty  = state.opaque.empty();
            return true;
        }

        void applyResult(const PHLWINDOW& window, SProbeEntry& entry, const SProbeResult& res) {
            entry.probed        = true;
            entry.lastProbeTime = Clock::now();

            if (res.verdict == eSelfFramedVerdict::INCONCLUSIVE) {
                entry.shapedStreak = 0;
                ++entry.inconclusiveCount;
                if (entry.inconclusiveCount >= MAX_INCONCLUSIVE)
                    entry.confirmed = true;
                return;
            }

            entry.inconclusiveCount = 0;

            if (res.verdict == eSelfFramedVerdict::EDGE_TO_EDGE) {
                entry.shapedStreak = 0;
                window->setCsdContentInset({});
                window->setSelfFramedCSD(false);
                return;
            }

            if (res.verdict == eSelfFramedVerdict::RECT_INSET) {
                const Desktop::View::CWindow::SCsdContentInset logicalInset{
                    .left   = std::round(res.insetsPx.left / entry.pxPerLogical.x),
                    .top    = std::round(res.insetsPx.top / entry.pxPerLogical.y),
                    .right  = std::round(res.insetsPx.right / entry.pxPerLogical.x),
                    .bottom = std::round(res.insetsPx.bottom / entry.pxPerLogical.y),
                };

                const double innerLogicalW = (entry.lastRawSampleBox.w / entry.pxPerLogical.x) - logicalInset.left - logicalInset.right;
                const double innerLogicalH = (entry.lastRawSampleBox.h / entry.pxPerLogical.y) - logicalInset.top - logicalInset.bottom;
                if (innerLogicalW >= MIN_LOGICAL_INNER_W && innerLogicalH >= MIN_LOGICAL_INNER_H && !logicalInset.empty()) {
                    const auto prev = window->csdContentInset();
                    const bool same = std::abs(prev.left - logicalInset.left) <= 1.0 && std::abs(prev.top - logicalInset.top) <= 1.0 &&
                        std::abs(prev.right - logicalInset.right) <= 1.0 && std::abs(prev.bottom - logicalInset.bottom) <= 1.0;

                    entry.shapedStreak = 0;
                    entry.confirmed    = true;
                    window->setSelfFramedCSD(false);
                    if (!same && entry.adjustCount < MAX_INSET_ADJUSTMENTS) {
                        ++entry.adjustCount;
                        window->setCsdContentInset(logicalInset);
                    }
                    return;
                }
            }

            // Tiled windows occupy rectangular slots; never strip compositor frame for a shaped verdict.
            if (!window->isFloating()) {
                entry.shapedStreak = 0;
                entry.confirmed    = true;
                window->setCsdContentInset({});
                window->setSelfFramedCSD(false);
                return;
            }

            // Require a second confirmation probe before locking SHAPED so transient startup frames don't strip corners.
            entry.shapedStreak = std::min<uint8_t>(entry.shapedStreak + 1, 2);
            if (!shouldApplyShapedVerdict(true, entry.shapedStreak)) {
                entry.confirmed = false;
                return;
            }

            entry.confirmed = true;
            window->setCsdContentInset({});
            window->setSelfFramedCSD(true);
        }

        void harvest(const PHLWINDOW& window, SProbeEntry& entry) {
            const auto status = entry.job.poll();
            if (status == SAsyncReadbackJob::ePollStatus::PENDING) {
                Monitor::Damage::window(window);
                return;
            }
            if (status == SAsyncReadbackJob::ePollStatus::FAILED) {
                releaseJobGL(entry);
                return;
            }

            SScanStrips sampled{};
            const bool  mappedOk = entry.job.mapAndRead([&](const uint8_t* mapped) {
                sampled.topEdgeMaxAlpha    = maxAlphaInStrip(mapped + entry.strips[0].offsetBytes, sc<size_t>(entry.strips[0].w) * sc<size_t>(entry.strips[0].h), entry.swizzle);
                sampled.bottomEdgeMaxAlpha = maxAlphaInStrip(mapped + entry.strips[1].offsetBytes, sc<size_t>(entry.strips[1].w) * sc<size_t>(entry.strips[1].h), entry.swizzle);
                sampled.leftEdgeMaxAlpha   = maxAlphaInStrip(mapped + entry.strips[2].offsetBytes, sc<size_t>(entry.strips[2].w) * sc<size_t>(entry.strips[2].h), entry.swizzle);
                sampled.rightEdgeMaxAlpha  = maxAlphaInStrip(mapped + entry.strips[3].offsetBytes, sc<size_t>(entry.strips[3].w) * sc<size_t>(entry.strips[3].h), entry.swizzle);
                sampled.hScan1             = extractAlphaVector(mapped + entry.strips[4].offsetBytes, sc<size_t>(entry.strips[4].w) * sc<size_t>(entry.strips[4].h), entry.swizzle);
                sampled.hScan2             = extractAlphaVector(mapped + entry.strips[5].offsetBytes, sc<size_t>(entry.strips[5].w) * sc<size_t>(entry.strips[5].h), entry.swizzle);
                sampled.vScan1             = extractAlphaVector(mapped + entry.strips[6].offsetBytes, sc<size_t>(entry.strips[6].w) * sc<size_t>(entry.strips[6].h), entry.swizzle);
                sampled.vScan2             = extractAlphaVector(mapped + entry.strips[7].offsetBytes, sc<size_t>(entry.strips[7].w) * sc<size_t>(entry.strips[7].h), entry.swizzle);
            });

            releaseJobGL(entry);

            if (mappedOk)
                applyResult(window, entry, analyzeStrips(sampled));
        }

        void kickProbe(const PHLWINDOW& window, const SP<Render::ITexture>& tex, const CBox& sampleBox, const Vector2D& pxPerLogical, bool opaqueEmpty, SProbeEntry& entry) {
            auto& glBackend = Render::GL::gl();
            if (!glBackend)
                return;

            const int boxX = sc<int>(sampleBox.x);
            const int boxY = sc<int>(sampleBox.y);
            const int boxW = sc<int>(sampleBox.w);
            const int boxH = sc<int>(sampleBox.h);
            if (boxW < MIN_PROBE_DIM || boxH < MIN_PROBE_DIM)
                return;

            // Sample 4 edge mid-spans (1px inset) plus 1/3 and 2/3 interior scanlines.
            const int                 hx0 = boxX + std::clamp(boxW / 4, 1, boxW - 2);
            const int                 hw  = std::max(1, (boxW * 3) / 4 - (hx0 - boxX));
            const int                 vy0 = boxY + std::clamp(boxH / 4, 1, boxH - 2);
            const int                 vh  = std::max(1, (boxH * 3) / 4 - (vy0 - boxY));

            std::array<SStripSpec, 8> strips = {{
                {.x = hx0, .y = boxY + 1, .w = hw, .h = 1},
                {.x = hx0, .y = boxY + boxH - 2, .w = hw, .h = 1},
                {.x = boxX + 1, .y = vy0, .w = 1, .h = vh},
                {.x = boxX + boxW - 2, .y = vy0, .w = 1, .h = vh},
                {.x = boxX, .y = boxY + boxH / 3, .w = boxW, .h = 1},
                {.x = boxX, .y = boxY + (boxH * 2) / 3, .w = boxW, .h = 1},
                {.x = boxX + boxW / 3, .y = boxY, .w = 1, .h = boxH},
                {.x = boxX + (boxW * 2) / 3, .y = boxY, .w = 1, .h = boxH},
            }};

            size_t                    totalBytes = 0;
            for (auto& s : strips) {
                s.offsetBytes = totalBytes;
                totalBytes += sc<size_t>(s.w) * sc<size_t>(s.h) * 4;
            }
            if (totalBytes == 0)
                return;

            if (!entry.job.beginRead(totalBytes, 4))
                return;

            Render::GL::CFramebufferBindingGuard fbGuard{glBackend};
            const bool                           prevScissor = glBackend->getCapStatus(GL_SCISSOR_TEST);

            if (g_readFB == 0)
                glGenFramebuffers(1, &g_readFB);

            glBackend->bindFramebuffer(GL_READ_FRAMEBUFFER, g_readFB);
            glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex->m_texID, 0);

            if (glCheckFramebufferStatus(GL_READ_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
                glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
                glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
                releaseJobGL(entry);
                return;
            }

            const bool wide = isWideFormat(tex->m_drmFormat);
            bool       ok   = true;
            for (const auto& s : strips) {
                const auto offsetPtr = rc<void*>(sc<uintptr_t>(s.offsetBytes));
                if (wide) {
                    if (!ensureScratch(s.w, s.h)) {
                        ok = false;
                        break;
                    }
                    if (prevScissor)
                        glBackend->setCapStatus(GL_SCISSOR_TEST, false);
                    glBackend->bindFramebuffer(GL_READ_FRAMEBUFFER, g_readFB);
                    glBackend->bindFramebuffer(GL_DRAW_FRAMEBUFFER, g_scratchFB);
                    glBlitFramebuffer(s.x, s.y, s.x + s.w, s.y + s.h, 0, 0, s.w, s.h, GL_COLOR_BUFFER_BIT, GL_NEAREST);
                    glBackend->bindFramebuffer(GL_READ_FRAMEBUFFER, g_scratchFB);
                    glReadPixels(0, 0, s.w, s.h, GL_RGBA, GL_UNSIGNED_BYTE, offsetPtr);
                    if (prevScissor)
                        glBackend->setCapStatus(GL_SCISSOR_TEST, true);
                } else {
                    glReadPixels(s.x, s.y, s.w, s.h, GL_RGBA, GL_UNSIGNED_BYTE, offsetPtr);
                }
            }

            glBackend->bindFramebuffer(GL_READ_FRAMEBUFFER, g_readFB);
            glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);

            if (!ok || !entry.job.finishRead()) {
                glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
                releaseJobGL(entry);
                return;
            }

            const auto format      = tex->isDMA() ? nullptr : Hyprgraphics::Egl::getPixelFormatFromDRM(tex->m_drmFormat);
            entry.swizzle          = format ? format->swizzle : std::nullopt;
            entry.strips           = strips;
            entry.pxPerLogical     = pxPerLogical;
            entry.lastTexSize      = tex->m_size;
            entry.lastRawSampleBox = sampleBox;
            entry.lastLogicalSize  = window->size(Desktop::View::IGeometric::GEOMETRIC_GOAL);
            entry.lastTexID        = tex->m_texID;
            entry.lastFloating     = window->isFloating();
            entry.lastTiledEdges   = window->backend().tiledEdges();
            entry.lastOpaqueEmpty  = opaqueEmpty;

            // Wake VFR once to harvest the fence on the next vblank.
            Monitor::Damage::window(window);
        }
    }

    bool shouldApplyShapedVerdict(bool isFloating, uint8_t consecutiveShapedHits) {
        return isFloating && consecutiveShapedHits >= 2;
    }

    SProbeResult analyzeStrips(const SScanStrips& strips) {
        uint8_t interiorMax = 0;
        for (const uint8_t a : strips.hScan1)
            interiorMax = std::max(interiorMax, a);
        for (const uint8_t a : strips.hScan2)
            interiorMax = std::max(interiorMax, a);

        if (interiorMax < INTERIOR_VISIBLE_MIN_ALPHA)
            return {.verdict = eSelfFramedVerdict::INCONCLUSIVE};

        const bool allEdgesTransparent = strips.topEdgeMaxAlpha <= EDGE_TRANSPARENT_MAX_ALPHA && strips.bottomEdgeMaxAlpha <= EDGE_TRANSPARENT_MAX_ALPHA &&
            strips.leftEdgeMaxAlpha <= EDGE_TRANSPARENT_MAX_ALPHA && strips.rightEdgeMaxAlpha <= EDGE_TRANSPARENT_MAX_ALPHA;

        if (!allEdgesTransparent)
            return {.verdict = eSelfFramedVerdict::EDGE_TO_EDGE};

        const auto h1 = findSolidSpan(strips.hScan1, CONTENT_EDGE_MIN_ALPHA);
        const auto h2 = findSolidSpan(strips.hScan2, CONTENT_EDGE_MIN_ALPHA);
        const auto v1 = findSolidSpan(strips.vScan1, CONTENT_EDGE_MIN_ALPHA);
        const auto v2 = findSolidSpan(strips.vScan2, CONTENT_EDGE_MIN_ALPHA);

        if (h1 && h2 && v1 && v2) {
            const bool alignedH = std::abs(h1->first - h2->first) <= RECT_EDGE_TOLERANCE && std::abs(h1->second - h2->second) <= RECT_EDGE_TOLERANCE;
            const bool alignedV = std::abs(v1->first - v2->first) <= RECT_EDGE_TOLERANCE && std::abs(v1->second - v2->second) <= RECT_EDGE_TOLERANCE;
            if (alignedH && alignedV) {
                const int left   = std::min(h1->first, h2->first);
                const int right  = std::min(h1->second, h2->second);
                const int top    = std::min(v1->first, v2->first);
                const int bottom = std::min(v1->second, v2->second);
                const int fullW  = sc<int>(strips.hScan1.size());
                const int fullH  = sc<int>(strips.vScan1.size());
                const int innerW = fullW - left - right;
                const int innerH = fullH - top - bottom;

                if (left >= MIN_INSET_PX && right >= MIN_INSET_PX && top >= MIN_INSET_PX && bottom >= MIN_INSET_PX && innerW >= sc<int>(fullW * MIN_INNER_RATIO) &&
                    innerH >= sc<int>(fullH * MIN_INNER_RATIO)) {
                    return {
                        .verdict = eSelfFramedVerdict::RECT_INSET,
                        .insetsPx =
                            SBoxInsets{
                                .left   = sc<double>(left),
                                .top    = sc<double>(top),
                                .right  = sc<double>(right),
                                .bottom = sc<double>(bottom),
                            },
                    };
                }
            }
        }

        return {.verdict = eSelfFramedVerdict::SHAPED};
    }

    void update(const PHLWINDOW& window) {
        if (!window)
            return;

        // Honor client-declared CSD padding directly and bypass GPU PBO probing.
        if (!window->backend().isX11() && window->backend().clientDecorated()) {
            const auto                             wlSurf = window->wlSurface();
            const auto                             root   = wlSurf ? wlSurf->resource() : nullptr;

            std::optional<std::array<uint32_t, 4>> declaredPadding;
            if (wlSurf && wlSurf->m_backdrop.hasCsdPadding)
                declaredPadding = wlSurf->m_backdrop.csdPadding;
            else if (root && PROTO::lerpBlur)
                declaredPadding = PROTO::lerpBlur->csdPaddingFor(root);

            if (declaredPadding.has_value()) {
                if (auto it = g_entries.find(window.get()); it != g_entries.end()) {
                    if (Render::GL::gl())
                        releaseJobGL(it->second);
                    g_entries.erase(it);
                }

                const Desktop::View::CWindow::SCsdContentInset inset{
                    .left   = sc<double>((*declaredPadding)[3]),
                    .top    = sc<double>((*declaredPadding)[0]),
                    .right  = sc<double>((*declaredPadding)[1]),
                    .bottom = sc<double>((*declaredPadding)[2]),
                };
                window->setSelfFramedCSD(false);
                if (Fullscreen::controller())
                    window->setCsdContentInset(inset);
                else
                    window->m_csdContentInset = inset;
                return;
            }
        }

        if (!Render::GL::gl())
            return;

        pruneExpired();

        // Keep the floating inset across maximize/fullscreen and active drags.
        const bool isMaximizedOrFS = Fullscreen::controller()->isFullscreen(window);
        const bool isDragging =
            Layout::mgr() && Layout::mgr()->dragController() && Layout::mgr()->dragController()->target() && Layout::mgr()->dragController()->target()->window() == window;
        if (isMaximizedOrFS || isDragging) {
            if (auto it = g_entries.find(window.get()); it != g_entries.end() && it->second.job.active())
                releaseJobGL(it->second);
            return;
        }

        SP<Render::ITexture> tex;
        CBox                 sampleBox;
        Vector2D             pxPerLogical;
        bool                 opaqueEmpty = false;
        const void*          key         = window.get();
        auto                 it          = g_entries.find(key);

        if (!isEligible(window, tex, sampleBox, pxPerLogical, opaqueEmpty)) {
            if (it != g_entries.end()) {
                releaseJobGL(it->second);
                g_entries.erase(it);
            }
            window->setCsdContentInset({});
            window->setSelfFramedCSD(false);
            return;
        }

        if (it == g_entries.end()) {
            if (g_entries.size() >= MAX_TRACKED_WINDOWS) {
                auto victim = std::ranges::find_if(g_entries, [](const auto& kv) { return !kv.second.job.active(); });
                if (victim == g_entries.end())
                    victim = g_entries.begin();
                releaseJobGL(victim->second);
                g_entries.erase(victim);
            }
            it = g_entries.emplace(key, SProbeEntry{.window = window}).first;
        }

        auto& entry = it->second;

        if (entry.job.active()) {
            harvest(window, entry);
            return;
        }

        const Vector2D goalSize = window->size(Desktop::View::IGeometric::GEOMETRIC_GOAL);
        if (entry.probed && entry.lastLogicalSize != goalSize)
            entry.adjustCount = 0;

        if (!window->isFloating() && window->isSelfFramedCSD())
            window->setSelfFramedCSD(false);

        // Re-probe on geometry, floating/tiled, or wl_surface.set_opaque_region changes.
        const bool stateChanged = entry.probed &&
            (entry.lastTexSize != tex->m_size || entry.lastRawSampleBox != sampleBox || entry.lastOpaqueEmpty != opaqueEmpty || entry.lastFloating != window->isFloating() ||
             entry.lastTiledEdges != window->backend().tiledEdges());
        if (stateChanged) {
            entry.probed            = false;
            entry.confirmed         = false;
            entry.inconclusiveCount = 0;
            entry.shapedStreak      = 0;
        }

        const auto now = Clock::now();

        if (!entry.probed) {
            kickProbe(window, tex, sampleBox, pxPerLogical, opaqueEmpty, entry);
            return;
        }

        if (entry.inconclusiveCount > 0 && entry.inconclusiveCount < MAX_INCONCLUSIVE) {
            if (now - entry.lastProbeTime >= RETRY_INTERVAL)
                kickProbe(window, tex, sampleBox, pxPerLogical, opaqueEmpty, entry);
            return;
        }

        // Confirmation probe after an initial EDGE_TO_EDGE or unconfirmed SHAPED result.
        if (!entry.confirmed && (tex->m_texID != entry.lastTexID || now - entry.lastProbeTime >= CONFIRM_DELAY)) {
            if (entry.shapedStreak == 0)
                entry.confirmed = true;
            kickProbe(window, tex, sampleBox, pxPerLogical, opaqueEmpty, entry);
        }
    }

    void cleanup() {
        if (g_readFB == 0 && g_scratchFB == 0 && g_scratchTex == 0 && g_entries.empty()) {
            g_scratchW = 0;
            g_scratchH = 0;
            return;
        }
        if (Render::GL::gl())
            Render::GL::gl()->makeEGLCurrent();
        for (auto& [_, entry] : g_entries)
            releaseJobGL(entry);
        g_entries.clear();
        if (g_readFB != 0) {
            glDeleteFramebuffers(1, &g_readFB);
            if (Render::GL::gl())
                Render::GL::gl()->onFramebufferDeleted(g_readFB);
            g_readFB = 0;
        }
        if (g_scratchFB != 0) {
            glDeleteFramebuffers(1, &g_scratchFB);
            if (Render::GL::gl())
                Render::GL::gl()->onFramebufferDeleted(g_scratchFB);
            g_scratchFB = 0;
        }
        if (g_scratchTex != 0) {
            glDeleteTextures(1, &g_scratchTex);
            if (Render::GL::gl())
                Render::GL::gl()->onTextureDeleted(g_scratchTex);
            g_scratchTex = 0;
        }
        g_scratchW = 0;
        g_scratchH = 0;
    }

}
