#include "AppColor.hpp"

#include "../../../desktop/view/window/Window.hpp"
#include "../../../protocols/core/Compositor.hpp"
#include "../../OpenGL.hpp"
#include "../../Texture.hpp"
#include "../../gl/AsyncReadback.hpp"

#include <hyprgraphics/egl/Egl.hpp>

#include <GLES3/gl32.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <unordered_map>
#include <vector>

namespace {
    // Clear of any 1px top-edge frame highlight.
    constexpr double SAMPLE_Y  = 2;
    constexpr double AGREEMENT = 0.75;

    using Shown = std::vector<std::optional<std::array<double, 3>>>;

    bool finiteVec(const Vector2D& v) {
        return std::isfinite(v.x) && std::isfinite(v.y);
    }

    bool finitePos(const Vector2D& v) {
        return finiteVec(v) && v.x > 0.0 && v.y > 0.0;
    }

    bool finiteBox(const CBox& b) {
        return std::isfinite(b.x) && std::isfinite(b.y) && std::isfinite(b.w) && std::isfinite(b.h);
    }

    std::optional<CBox> clientGeometryOf(const PHLWINDOW& window) {
        if (!window || window->backend().isX11())
            return std::nullopt;
        const auto geom = window->effectiveClientGeometry();
        if (geom.empty())
            return std::nullopt;
        return geom;
    }

    GLuint g_readFB     = 0;
    GLuint g_scratchFB  = 0;
    GLuint g_scratchTex = 0;
    int    g_scratchW   = 0;

    struct SPboSlice {
        size_t                              offsetBytes = 0;
        int                                 bx0         = 0;
        int                                 width       = 0;
        int                                 first       = 0;
        int                                 last        = 0;
        double                              x0          = 0.0;
        double                              step        = 1.0;
        double                              offsetX     = 0.0;
        double                              surfW       = 1.0;
        double                              srcX        = 0.0;
        double                              srcW        = 1.0;
        double                              scale       = 1.0;
        double                              texW        = 1.0;
        std::optional<std::array<GLint, 4>> swizzle;
        bool                                opaque = false;
    };

    struct SAsyncJob {
        PHLWINDOWREF                  window;
        Render::GL::SAsyncReadbackJob readback;
        size_t                        spanCount = 0;
        std::vector<SPboSlice>        slices;
    };

    constexpr size_t                           MAX_ASYNC_JOBS = 8;
    std::unordered_map<const void*, SAsyncJob> g_asyncJobs;

    void                                       destroyAsyncJob(SAsyncJob& job) {
        job.readback.release();
        job.spanCount = 0;
        job.slices.clear();
    }

    void pruneExpiredJobs() {
        for (auto it = g_asyncJobs.begin(); it != g_asyncJobs.end();) {
            if (it->second.window.expired()) {
                destroyAsyncJob(it->second);
                it = g_asyncJobs.erase(it);
            } else {
                ++it;
            }
        }
    }

    std::optional<CHyprColor> computeDominantColor(const Shown& shown) {
        // Bucket nearby colours (5 bits/channel) and average the dominant bucket.
        std::unordered_map<uint32_t, std::pair<int, std::array<double, 3>>> groups;
        for (const auto& c : shown) {
            if (!c)
                continue;
            const auto key     = (sc<uint32_t>((*c)[0] * 255) >> 3) << 10 | (sc<uint32_t>((*c)[1] * 255) >> 3) << 5 | (sc<uint32_t>((*c)[2] * 255) >> 3);
            auto& [count, sum] = groups[key];
            ++count;
            for (int ch = 0; ch < 3; ++ch)
                sum[ch] += (*c)[ch];
        }

        const auto best = std::ranges::max_element(groups, {}, [](const auto& g) { return g.second.first; });
        if (best == groups.end() || best->second.first < shown.size() * AGREEMENT)
            return std::nullopt;
        const auto& [count, sum] = best->second;
        return CHyprColor{sc<float>(sum[0] / count), sc<float>(sum[1] / count), sc<float>(sum[2] / count), 1.F};
    }

    bool ensureScratch(int width) {
        if (g_scratchFB == 0)
            glGenFramebuffers(1, &g_scratchFB);
        if (g_scratchTex == 0)
            glGenTextures(1, &g_scratchTex);
        if (width > g_scratchW) {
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
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, width, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
            if (Render::GL::gl()) {
                Render::GL::gl()->bindTexture(GL_TEXTURE_2D, 0);
            } else {
                glBindTexture(GL_TEXTURE_2D, 0);
            }
            if (glGetError() != GL_NO_ERROR)
                return false;
            g_scratchW = width;
        }
        if (Render::GL::gl())
            Render::GL::gl()->bindFramebuffer(GL_DRAW_FRAMEBUFFER, g_scratchFB);
        else
            glBindFramebuffer(GL_DRAW_FRAMEBUFFER, g_scratchFB);
        glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, g_scratchTex, 0);
        return glCheckFramebufferStatus(GL_DRAW_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
    }

    std::array<double, 4> swizzled(const uint8_t* px, const std::optional<std::array<GLint, 4>>& swizzle, bool opaque) {
        const std::array<double, 4> stored = {px[0] / 255.0, px[1] / 255.0, px[2] / 255.0, px[3] / 255.0};
        auto                        out    = stored;
        if (swizzle) {
            for (int i = 0; i < 4; ++i) {
                switch ((*swizzle)[i]) {
                    case GL_RED: out[i] = stored[0]; break;
                    case GL_GREEN: out[i] = stored[1]; break;
                    case GL_BLUE: out[i] = stored[2]; break;
                    case GL_ALPHA: out[i] = stored[3]; break;
                    case GL_ZERO: out[i] = 0; break;
                    default: out[i] = 1; break;
                }
            }
        }
        if (opaque)
            out[3] = 1;
        return out;
    }
}

std::optional<TitleBarDecor::AppColor::SSampleSpan> TitleBarDecor::AppColor::computeSampleSpan(const Vector2D& rootSize, const std::optional<CBox>& clientGeometry) {
    if (!finitePos(rootSize))
        return std::nullopt;

    CBox box = {{}, rootSize};
    if (clientGeometry.has_value()) {
        if (!finiteBox(*clientGeometry))
            return std::nullopt;
        if (!clientGeometry->empty())
            box = clientGeometry->intersection(box);
    }

    if (box.empty() || box.h <= SAMPLE_Y || box.y + SAMPLE_Y >= rootSize.y)
        return std::nullopt;

    const double spanW = box.w * 0.8;
    if (!std::isfinite(spanW) || spanW < 8.0)
        return std::nullopt;

    const size_t count = spanW >= sc<double>(MAX_SAMPLE_WIDTH) ? MAX_SAMPLE_WIDTH : sc<size_t>(std::floor(spanW));
    if (count < 8)
        return std::nullopt;

    return SSampleSpan{
        .x0    = box.x + box.w * 0.1,
        .y     = box.y + SAMPLE_Y,
        .step  = spanW / sc<double>(count),
        .count = count,
    };
}

bool TitleBarDecor::AppColor::damageTouchesSampleSpan(const SSampleSpan& span, const Vector2D& surfaceOffset, const Vector2D& surfaceSize, const CRegion& surfaceDamage,
                                                      const CRegion& bufferDamage, const CBox& bufferSource, int bufferScale, wl_output_transform transform) {
    if (span.count == 0 || !std::isfinite(span.x0) || !std::isfinite(span.y) || !std::isfinite(span.step) || span.step <= 0.0 || !finiteVec(surfaceOffset) ||
        !finitePos(surfaceSize))
        return false;

    CBox localBand = CBox{span.x0 - surfaceOffset.x, span.y - 1.0 - surfaceOffset.y, span.step * sc<double>(span.count), 3.0}.intersection(CBox{{}, surfaceSize});
    if (localBand.empty())
        return false;

    if (transform != WL_OUTPUT_TRANSFORM_NORMAL)
        return true;

    if (!surfaceDamage.empty() && !surfaceDamage.copy().intersect(localBand.x, localBand.y, localBand.w, localBand.h).empty())
        return true;

    if (!bufferDamage.empty()) {
        if (!finiteBox(bufferSource) || bufferSource.w <= 0.0 || bufferSource.h <= 0.0)
            return true;

        const double   scale = sc<double>(std::max(1, bufferScale));
        const Vector2D ratio = bufferSource.size() / surfaceSize;
        const double   bx0   = std::floor((bufferSource.x + localBand.x * ratio.x) * scale);
        const double   by0   = std::floor((bufferSource.y + localBand.y * ratio.y) * scale);
        const double   bx1   = std::ceil((bufferSource.x + (localBand.x + localBand.w) * ratio.x) * scale);
        const double   by1   = std::ceil((bufferSource.y + (localBand.y + localBand.h) * ratio.y) * scale);
        if (!bufferDamage.copy().intersect(bx0, by0, std::max(1.0, bx1 - bx0), std::max(1.0, by1 - by0)).empty())
            return true;
    }

    return false;
}

bool TitleBarDecor::AppColor::commitTouchesTop(PHLWINDOW window, const SP<CWLSurfaceResource>& surface, const Vector2D& offset, const SSurfaceState& pending) {
    const auto& u = pending.updated.bits;
    if (u.viewport || u.scale || u.transform || u.offset || !surface->m_current.texture)
        return true;

    const auto root = window ? window->resource() : nullptr;
    if (!root)
        return false;

    const Vector2D rootSize = (surface == root && finitePos(pending.size)) ? pending.size : root->m_current.size;
    const auto     span     = computeSampleSpan(rootSize, clientGeometryOf(window));
    if (!span)
        return false;

    const Vector2D surfSize = finitePos(pending.size) ? pending.size : surface->m_current.size;
    const Vector2D bufSize  = finitePos(pending.bufferSize) ? pending.bufferSize : surface->m_current.bufferSize;
    const int      bufScale = std::max(1, surface->m_current.scale);
    const auto&    vp       = surface->m_current.viewport;
    const CBox     srcBox   = vp.hasSource ? vp.source : CBox{{}, bufSize / bufScale};
    return damageTouchesSampleSpan(*span, offset, surfSize, pending.damage, pending.bufferDamage, srcBox, bufScale, surface->m_current.transform);
}

TitleBarDecor::AppColor::SSampleResult TitleBarDecor::AppColor::sampleAsync(PHLWINDOW window) {
    const auto root = window ? window->resource() : nullptr;
    if (!root || root->m_current.size.x <= 0 || root->m_current.size.y <= 0 || !Render::GL::gl())
        return {eSampleStatus::READY, std::nullopt};

    pruneExpiredJobs();

    const void* key = window.get();
    auto        it  = g_asyncJobs.find(key);

    // 1. If a previous async PBO transfer is in flight for this window, poll its fence
    //    without stalling the GPU pipeline and release the PBO immediately on harvest.
    if (it != g_asyncJobs.end() && it->second.readback.active()) {
        auto&      job    = it->second;
        const auto status = job.readback.poll();
        if (status == Render::GL::SAsyncReadbackJob::ePollStatus::PENDING)
            return {eSampleStatus::PENDING, std::nullopt};

        if (status == Render::GL::SAsyncReadbackJob::ePollStatus::FAILED || job.spanCount == 0) {
            destroyAsyncJob(job);
            g_asyncJobs.erase(it);
            return {eSampleStatus::READY, std::nullopt};
        }

        Shown shown(job.spanCount);
        job.readback.mapAndRead([&](const uint8_t* mapped) {
            for (const auto& s : job.slices) {
                const uint8_t* row = mapped + s.offsetBytes;
                for (int i = s.first; i < s.last; ++i) {
                    const double lx  = s.x0 + (sc<double>(i) + 0.5) * s.step - s.offsetX;
                    const double pxD = std::floor((s.srcX + lx * (s.srcW / s.surfW)) * s.scale);
                    if (!std::isfinite(pxD))
                        continue;
                    const int bx = sc<int>(std::clamp(pxD, -1.0, s.texW)) - s.bx0;
                    if (bx < 0 || bx >= s.width)
                        continue;
                    const auto c = swizzled(row + sc<size_t>(bx) * 4, s.swizzle, s.opaque);
                    if (c[3] >= 0.98)
                        shown[i] = std::array<double, 3>{c[0], c[1], c[2]};
                }
            }
        });

        destroyAsyncJob(job);
        g_asyncJobs.erase(it);

        return {eSampleStatus::READY, computeDominantColor(shown)};
    }

    // 2. Collect all surface slices intersecting the top sample row.
    const auto span = computeSampleSpan(root->m_current.size, clientGeometryOf(window));
    if (!span)
        return {eSampleStatus::READY, std::nullopt};

    struct SQueuedRead {
        SP<Render::ITexture> tex;
        int                  bx0   = 0;
        int                  by    = 0;
        int                  width = 0;
        SPboSlice            slice;
    };
    std::vector<SQueuedRead> reads;
    size_t                   totalBytes = 0;

    root->breadthfirst(
        [&](SP<CWLSurfaceResource> surface, const Vector2D& offset, void*) {
            const auto& state = surface->m_current;
            const auto  tex   = state.texture;
            if (!surface->m_mapped || !tex || !tex->ok() || tex->m_texID == 0 || tex->m_type == Render::TEXTURE_EXTERNAL || state.transform != WL_OUTPUT_TRANSFORM_NORMAL ||
                !std::isfinite(offset.x) || !std::isfinite(offset.y) || !std::isfinite(state.size.x) || !std::isfinite(state.size.y) || state.size.x <= 0 || state.size.y <= 0 ||
                tex->m_size.x <= 0 || tex->m_size.y <= 0 || span->step <= 0.0 || span->count == 0)
                return;

            const double ly = span->y - offset.y;
            if (ly < 0.0 || ly >= state.size.y)
                return;

            const double firstD = std::ceil((offset.x - span->x0) / span->step - 0.5);
            const double lastD  = std::ceil((offset.x + state.size.x - span->x0) / span->step - 0.5);
            if (!std::isfinite(firstD) || !std::isfinite(lastD))
                return;
            const int first = sc<int>(std::clamp(firstD, 0.0, sc<double>(span->count)));
            const int last  = sc<int>(std::clamp(lastD, 0.0, sc<double>(span->count)));
            if (last <= first)
                return;

            const double scale  = std::max(1, state.scale);
            const CBox   source = state.viewport.hasSource ? state.viewport.source : CBox{{}, state.bufferSize / scale};
            if (!std::isfinite(source.x) || !std::isfinite(source.y) || !std::isfinite(source.w) || !std::isfinite(source.h) || source.w <= 0.0 || source.h <= 0.0)
                return;

            const auto   localX = [&](int i) { return span->x0 + (sc<double>(i) + 0.5) * span->step - offset.x; };
            const auto   pixel  = [&](double lx) { return (source.pos() + Vector2D{lx, ly} * (source.size() / state.size)) * scale; };

            const double byD = std::floor(pixel(0.0).y);
            if (!std::isfinite(byD) || byD < 0.0 || byD >= tex->m_size.y)
                return;
            const int    by = sc<int>(byD);

            const double pFirstX = pixel(localX(first)).x;
            const double pLastX  = pixel(localX(last - 1)).x;
            if (!std::isfinite(pFirstX) || !std::isfinite(pLastX))
                return;
            const int bx0 = sc<int>(std::clamp(std::floor(std::min(pFirstX, pLastX)), 0.0, tex->m_size.x));
            const int bx1 = sc<int>(std::clamp(std::floor(std::max(pFirstX, pLastX)) + 1.0, 0.0, tex->m_size.x));
            const int w   = bx1 - bx0;
            if (w <= 0 || sc<double>(bx0) + sc<double>(w) > tex->m_size.x)
                return;

            const auto format = tex->isDMA() ? nullptr : Hyprgraphics::Egl::getPixelFormatFromDRM(tex->m_drmFormat);
            reads.push_back(SQueuedRead{
                .tex   = tex,
                .bx0   = bx0,
                .by    = by,
                .width = w,
                .slice =
                    SPboSlice{
                        .offsetBytes = totalBytes,
                        .bx0         = bx0,
                        .width       = w,
                        .first       = first,
                        .last        = last,
                        .x0          = span->x0,
                        .step        = span->step,
                        .offsetX     = offset.x,
                        .surfW       = state.size.x,
                        .srcX        = source.x,
                        .srcW        = source.w,
                        .scale       = scale,
                        .texW        = tex->m_size.x,
                        .swizzle     = format ? format->swizzle : std::nullopt,
                        .opaque      = tex->m_type == Render::TEXTURE_RGBX || tex->m_opaque,
                    },
            });
            totalBytes += sc<size_t>(w) * 4;
        },
        nullptr);

    if (reads.empty() || totalBytes == 0)
        return {eSampleStatus::READY, std::nullopt};

    if (it == g_asyncJobs.end()) {
        if (g_asyncJobs.size() >= MAX_ASYNC_JOBS) {
            auto victim = std::ranges::find_if(g_asyncJobs, [](const auto& kv) { return !kv.second.readback.active(); });
            if (victim == g_asyncJobs.end())
                victim = g_asyncJobs.begin();
            destroyAsyncJob(victim->second);
            g_asyncJobs.erase(victim);
        }
        it = g_asyncJobs.emplace(key, SAsyncJob{.window = window}).first;
    }

    auto& job               = it->second;
    GLint prevPackAlignment = 4;
    glGetIntegerv(GL_PACK_ALIGNMENT, &prevPackAlignment);

    if (!job.readback.beginRead(totalBytes, 4)) {
        glPixelStorei(GL_PACK_ALIGNMENT, prevPackAlignment);
        destroyAsyncJob(job);
        g_asyncJobs.erase(it);
        return {eSampleStatus::READY, std::nullopt};
    }

    job.spanCount = span->count;
    job.slices.clear();
    job.slices.reserve(reads.size());

    auto&                                glBackend = Render::GL::gl();
    Render::GL::CFramebufferBindingGuard fbGuard{glBackend};
    const bool                           prevScissor = glBackend->getCapStatus(GL_SCISSOR_TEST);

    if (g_readFB == 0)
        glGenFramebuffers(1, &g_readFB);

    bool anyQueued = false;
    for (const auto& r : reads) {
        glBackend->bindFramebuffer(GL_READ_FRAMEBUFFER, g_readFB);
        glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, r.tex->m_texID, 0);
        if (glCheckFramebufferStatus(GL_READ_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
            continue;

        const auto offsetPtr = rc<void*>(sc<uintptr_t>(r.slice.offsetBytes));
        if (Render::GL::isWideFormat(r.tex->m_drmFormat)) {
            if (!ensureScratch(r.width))
                continue;
            if (prevScissor)
                glBackend->setCapStatus(GL_SCISSOR_TEST, false);
            glBackend->bindFramebuffer(GL_READ_FRAMEBUFFER, g_readFB);
            glBackend->bindFramebuffer(GL_DRAW_FRAMEBUFFER, g_scratchFB);
            glBlitFramebuffer(r.bx0, r.by, r.bx0 + r.width, r.by + 1, 0, 0, r.width, 1, GL_COLOR_BUFFER_BIT, GL_NEAREST);
            glBackend->bindFramebuffer(GL_READ_FRAMEBUFFER, g_scratchFB);
            glReadPixels(0, 0, r.width, 1, GL_RGBA, GL_UNSIGNED_BYTE, offsetPtr);
            if (prevScissor)
                glBackend->setCapStatus(GL_SCISSOR_TEST, true);
        } else {
            glReadPixels(r.bx0, r.by, r.width, 1, GL_RGBA, GL_UNSIGNED_BYTE, offsetPtr);
        }

        job.slices.push_back(r.slice);
        anyQueued = true;
    }

    glBackend->bindFramebuffer(GL_READ_FRAMEBUFFER, g_readFB);
    glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
    glPixelStorei(GL_PACK_ALIGNMENT, prevPackAlignment);

    if (!anyQueued || !job.readback.finishRead()) {
        glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
        destroyAsyncJob(job);
        g_asyncJobs.erase(it);
        return {eSampleStatus::READY, std::nullopt};
    }

    return {eSampleStatus::PENDING, std::nullopt};
}

void TitleBarDecor::AppColor::cleanup() {
    if (g_readFB == 0 && g_scratchFB == 0 && g_scratchTex == 0 && g_asyncJobs.empty()) {
        g_scratchW = 0;
        return;
    }
    auto* glBackend = Render::GL::gl().get();
    if (glBackend)
        glBackend->makeEGLCurrent();
    for (auto& [_, job] : g_asyncJobs)
        destroyAsyncJob(job);
    g_asyncJobs.clear();
    if (g_readFB != 0) {
        if (glBackend)
            glBackend->onFramebufferDeleted(g_readFB);
        glDeleteFramebuffers(1, &g_readFB);
        g_readFB = 0;
    }
    if (g_scratchFB != 0) {
        if (glBackend)
            glBackend->onFramebufferDeleted(g_scratchFB);
        glDeleteFramebuffers(1, &g_scratchFB);
        g_scratchFB = 0;
    }
    if (g_scratchTex != 0) {
        if (glBackend)
            glBackend->onTextureDeleted(g_scratchTex);
        glDeleteTextures(1, &g_scratchTex);
        g_scratchTex = 0;
    }
    g_scratchW = 0;
}
