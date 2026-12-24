#include <GLES3/gl32.h>
#include <cstdint>
#include <hyprgraphics/color/Color.hpp>
#include <hyprutils/memory/SharedPtr.hpp>
#include <hyprutils/memory/UniquePtr.hpp>
#include <hyprutils/string/String.hpp>
#include <hyprutils/path/Path.hpp>
#include <numbers>
#include "../OpenGL.hpp"
#include "../Renderer.hpp"
#include "../SceneResources.hpp"
#include "../../Compositor.hpp"
#include "../../helpers/MiscFunctions.hpp"
#include "../../helpers/Format.hpp"
#include "../../helpers/TransferFunction.hpp"
#include "../../config/ConfigValue.hpp"
#include "../../config/ConfigManager.hpp"
#include "../../protocols/LayerShell.hpp"
#include "../../protocols/core/Compositor.hpp"
#include "../../eventLoop/EventLoopManager.hpp"
#include "../../helpers/fs/FsUtils.hpp"
#include "../../helpers/env/Env.hpp"
#include "../../helpers/Color.hpp"
#include "../../macros.hpp"
#include "../GLRenderer.hpp"
#include "../Shader.hpp"
#include <ranges>
#include <algorithm>
#include <string>
#include <fcntl.h>
#include <poll.h>
#include <cstring>
#include "../shaders/Shaders.hpp"
#include "../ShaderManifest.hpp"
#include "../Texture.hpp"
#include "GLFramebuffer.hpp"
#include "GLTexture.hpp"
#include "blur/Liquid.hpp"

using namespace Hyprutils::OS;
using namespace NColorManagement;
using namespace Desktop::View;
using namespace Render;
using namespace Render::GL;


void Render::GL::compressBands(std::span<const pixman_box32_t> rects, std::vector<pixman_box32_t>& out) {
    out.clear();
    if (rects.empty())
        return;

    out.reserve(rects.size());
    if (rects.size() == 1) {
        const auto& r = rects[0];
        if (r.x2 > r.x1 && r.y2 > r.y1)
            out.push_back(r);
        return;
    }

    static constexpr size_t STACK_CAP = 64;
    std::array<size_t, STACK_CAP> activeStack{};
    std::array<size_t, STACK_CAP> nextStack{};
    std::vector<size_t>           activeHeap;
    std::vector<size_t>           nextHeap;
    size_t                        activeCount = 0;
    bool                          activeOnHeap = false;
    int32_t                       prevY2       = std::numeric_limits<int32_t>::min();

    size_t                        i = 0;
    const size_t                  n = rects.size();
    while (i < n) {
        const int32_t bandY1  = rects[i].y1;
        const int32_t bandY2  = rects[i].y2;
        size_t        bandEnd = i + 1;
        while (bandEnd < n && rects[bandEnd].y1 == bandY1 && rects[bandEnd].y2 == bandY2)
            ++bandEnd;

        if (bandY2 <= bandY1) {
            i = bandEnd;
            continue;
        }

        if (bandY1 != prevY2) {
            activeCount  = 0;
            activeOnHeap = false;
        }

        const size_t* activePtr  = activeOnHeap ? activeHeap.data() : activeStack.data();
        const size_t  bandLen    = bandEnd - i;
        const bool    nextOnHeap = bandLen > STACK_CAP;
        if (nextOnHeap) {
            nextHeap.clear();
            nextHeap.reserve(bandLen);
        }
        size_t nextCount = 0;
        size_t a         = 0;

        for (size_t j = i; j < bandEnd; ++j) {
            const auto& cur = rects[j];
            if (cur.x2 <= cur.x1)
                continue;

            while (a < activeCount && out[activePtr[a]].x1 < cur.x1)
                ++a;

            size_t outIdx = 0;
            if (a < activeCount && out[activePtr[a]].x1 == cur.x1 && out[activePtr[a]].x2 == cur.x2) {
                outIdx        = activePtr[a];
                out[outIdx].y2 = cur.y2;
                ++a;
            } else {
                outIdx = out.size();
                out.push_back(cur);
            }

            if (nextOnHeap)
                nextHeap.push_back(outIdx);
            else
                nextStack[nextCount++] = outIdx;
        }

        if (nextOnHeap) {
            activeHeap.swap(nextHeap);
            activeCount  = activeHeap.size();
            activeOnHeap = true;
        } else {
            activeStack  = nextStack;
            activeCount  = nextCount;
            activeOnHeap = false;
        }

        prevY2 = bandY2;
        i      = bandEnd;
    }
}

void Render::GL::compressBands(const CRegion& region, std::vector<pixman_box32_t>& out) {
    int                   rectsNum = 0;
    const pixman_box32_t* rects    = pixman_region32_rectangles(region.pixman(), &rectsNum);
    if (rectsNum <= 0) {
        out.clear();
        return;
    }
    compressBands(std::span<const pixman_box32_t>{rects, sc<size_t>(rectsNum)}, out);
}

void CHyprOpenGLImpl::blend(bool enabled) {
    if (enabled) {
        setCapStatus(GL_BLEND, true);
        blendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA); // everything is premultiplied
    } else
        setCapStatus(GL_BLEND, false);

    m_blend = enabled;
}

bool CHyprOpenGLImpl::blendEnabled() const {
    return m_blend;
}

void CHyprOpenGLImpl::disableScissor() {
    setCapStatus(GL_SCISSOR_TEST, false);
}

void CHyprOpenGLImpl::setRawScissor(int x, int y, int w, int h) {
    const SScissorBox box{x, y, w, h};
    if (!m_scissorBoxValid || box != m_lastScissorBox) {
        GLCALL(glScissor(box.x, box.y, box.width, box.height));
        m_lastScissorBox  = box;
        m_scissorBoxValid = true;
    }
    setCapStatus(GL_SCISSOR_TEST, true);
}

void CHyprOpenGLImpl::scissor(CRenderContext& ctx, const CBox& originalBox, bool transform) {
    auto& m_renderData = ctx.m_data;
    RASSERT(m_renderData.pMonitor, "Tried to scissor without begin()!");

    if (transform) {
        CBox       box = originalBox;
        const auto TR  = Math::wlTransformToHyprutils(Math::invertTransform(m_renderData.pMonitor->m_transform));
        box.transform(TR, m_renderData.pMonitor->m_transformedSize.x, m_renderData.pMonitor->m_transformedSize.y);
        setRawScissor(sc<int>(box.x), sc<int>(box.y), sc<int>(box.width), sc<int>(box.height));
        return;
    }

    setRawScissor(sc<int>(originalBox.x), sc<int>(originalBox.y), sc<int>(originalBox.width), sc<int>(originalBox.height));
}

void CHyprOpenGLImpl::scissor(CRenderContext& ctx, const pixman_box32* pBox, bool transform) {
    RASSERT(ctx.m_data.pMonitor, "Tried to scissor without begin()!");

    if (!pBox) {
        setCapStatus(GL_SCISSOR_TEST, false);
        return;
    }

    CBox newBox = {pBox->x1, pBox->y1, pBox->x2 - pBox->x1, pBox->y2 - pBox->y1};

    scissor(ctx, newBox, transform);
}

void CHyprOpenGLImpl::scissor(CRenderContext& ctx, const int x, const int y, const int w, const int h, bool transform) {
    CBox box = {x, y, w, h};
    scissor(ctx, box, transform);
}

void CHyprOpenGLImpl::drawArraysWithDamage(CRenderContext& ctx, const CRegion& damage, bool transformDamage, GLenum mode, GLsizei count) {
    int                   rectsNum = 0;
    const pixman_box32_t* rects    = pixman_region32_rectangles(damage.pixman(), &rectsNum);
    if (rectsNum <= 0)
        return;

    if (rectsNum > 1) {
        compressBands(std::span<const pixman_box32_t>{rects, sc<size_t>(rectsNum)}, m_compressedRects);
        rects    = m_compressedRects.data();
        rectsNum = sc<int>(m_compressedRects.size());
        if (rectsNum <= 0)
            return;
    }

    if (rectsNum == 1 || !m_exts.EXT_window_rectangles || m_maxWindowRectangles < 2) {
        for (int i = 0; i < rectsNum; ++i) {
            scissor(ctx, &rects[i], transformDamage);
            glDrawArrays(mode, 0, count);
        }
        return;
    }

    const auto& monitor = ctx.m_data.pMonitor;
    RASSERT(monitor, "Tried to drawArraysWithDamage without begin()!");
    const auto tr = transformDamage ? Math::wlTransformToHyprutils(Math::invertTransform(monitor->m_transform)) : HYPRUTILS_TRANSFORM_NORMAL;

    int        idx = 0;
    while (idx < rectsNum) {
        int chunkCount = 0;
        int minX       = std::numeric_limits<int>::max();
        int minY       = std::numeric_limits<int>::max();
        int maxX       = std::numeric_limits<int>::min();
        int maxY       = std::numeric_limits<int>::min();

        for (; chunkCount < m_maxWindowRectangles && idx < rectsNum; ++idx) {
            CBox box = {sc<double>(rects[idx].x1), sc<double>(rects[idx].y1), sc<double>(rects[idx].x2 - rects[idx].x1), sc<double>(rects[idx].y2 - rects[idx].y1)};
            if (transformDamage)
                box.transform(tr, monitor->m_transformedSize.x, monitor->m_transformedSize.y);

            const int x = sc<int>(box.x);
            const int y = sc<int>(box.y);
            const int w = sc<int>(box.width);
            const int h = sc<int>(box.height);
            if (w <= 0 || h <= 0)
                continue;

            m_windowRects[chunkCount * 4 + 0] = x;
            m_windowRects[chunkCount * 4 + 1] = y;
            m_windowRects[chunkCount * 4 + 2] = w;
            m_windowRects[chunkCount * 4 + 3] = h;
            minX                              = std::min(minX, x);
            minY                              = std::min(minY, y);
            maxX                              = std::max(maxX, x + w);
            maxY                              = std::max(maxY, y + h);
            ++chunkCount;
        }

        if (chunkCount == 0)
            continue;

        setRawScissor(minX, minY, maxX - minX, maxY - minY);
        if (chunkCount == 1) {
            glDrawArrays(mode, 0, count);
        } else {
            m_proc.glWindowRectanglesEXT(GL_INCLUSIVE_EXT, chunkCount, m_windowRects.data());
            glDrawArrays(mode, 0, count);
            m_proc.glWindowRectanglesEXT(GL_EXCLUSIVE_EXT, 0, m_windowRects.data());
        }
    }
}

void CHyprOpenGLImpl::waitSurfaceScanoutFence(const SP<CWLSurfaceResource>& surface) {
    if LIKELY (!surface || !surface->m_current.scanoutInFence.isValid())
        return;

    if (!surface->m_current.scanoutInFence.isReadable())
        waitSyncFD(surface->m_current.scanoutInFence.get());

    surface->m_current.scanoutInFence.reset();
}

bool CHyprOpenGLImpl::waitSyncFD(int fd) {
    if (fd < 0)
        return true;

    if (CFileDescriptor::isReadable(fd))
        return true;

    if (m_exts.EGL_ANDROID_native_fence_sync_ext && m_proc.eglCreateSyncKHR && m_proc.eglWaitSyncKHR && m_proc.eglDestroySyncKHR && m_eglDisplay != EGL_NO_DISPLAY) {
        CFileDescriptor dupFd{fcntl(fd, F_DUPFD_CLOEXEC, 0)};
        if (dupFd.isValid()) {
            const EGLint attribs[] = {
                EGL_SYNC_NATIVE_FENCE_FD_ANDROID,
                dupFd.get(),
                EGL_NONE,
            };
            EGLSyncKHR sync = m_proc.eglCreateSyncKHR(m_eglDisplay, EGL_SYNC_NATIVE_FENCE_ANDROID, attribs);
            if LIKELY (sync != EGL_NO_SYNC_KHR) {
                // EGL takes ownership of the native fence FD on successful sync creation.
                (void)dupFd.take();
                const EGLint waitRes = m_proc.eglWaitSyncKHR(m_eglDisplay, sync, 0);
                if (m_proc.eglDestroySyncKHR(m_eglDisplay, sync) != EGL_TRUE)
                    LOG(Log::ERR, "waitSyncFD: eglDestroySyncKHR failed");
                if LIKELY (waitRes == EGL_TRUE)
                    return true;
                LOG(Log::ERR, "waitSyncFD: eglWaitSyncKHR failed: 0x{:x}", sc<int>(eglGetError()));
            } else {
                LOG(Log::ERR, "waitSyncFD: eglCreateSyncKHR failed: 0x{:x}", sc<int>(eglGetError()));
            }
        }
    }

    // Fallback when EGL_ANDROID_native_fence_sync is unavailable or sync import failed.
    pollfd pfd = {
        .fd      = fd,
        .events  = POLLIN,
        .revents = 0,
    };
    constexpr int MAX_WAIT_MS = 1000;
    int           ret         = 0;
    do {
        ret = poll(&pfd, 1, MAX_WAIT_MS);
    } while (ret < 0 && errno == EINTR);

    if (ret <= 0)
        LOG(Log::WARN, "waitSyncFD: fallback poll {} (fd={})", ret == 0 ? "timed out" : strerror(errno), fd);

    return ret > 0;
}

WP<CShader> CHyprOpenGLImpl::useShader(WP<CShader> prog) {
    if (m_currentProgram == prog->program())
        return prog;

    glUseProgram(prog->program());
    m_currentProgram = prog->program();

    return prog;
}

void CHyprOpenGLImpl::useRawProgram(GLuint prog) {
    if (m_currentProgram == prog)
        return;

    glUseProgram(prog);
    m_currentProgram = prog;
}

void CHyprOpenGLImpl::destroyMonitorResources(PHLMONITORREF pMonitor) {
    makeEGLCurrent();

    if (!Render::GL::gl())
        return;

    Render::GL::gl()->m_gpuTimer.destroyMonitor(pMonitor);

    auto TEXIT = Render::GL::gl()->m_monitorBGFBs.find(pMonitor);
    if (TEXIT != Render::GL::gl()->m_monitorBGFBs.end()) {
        TEXIT->second.reset();
        Render::GL::gl()->m_monitorBGFBs.erase(TEXIT);
    }

    releaseLiquidScratchFBs(*Render::GL::gl());

    if (pMonitor)
        LOG(Log::DEBUG, "Monitor {} -> destroyed all render data", pMonitor->m_name);
}

void CHyprOpenGLImpl::renderOffToMain(CRenderContext& ctx, SP<IFramebuffer> off) {
    CBox monbox = {0, 0, ctx.m_data.pMonitor->m_transformedSize.x, ctx.m_data.pMonitor->m_transformedSize.y};
    renderTexturePrimitive(ctx, off->getTexture(), monbox);
}

void CHyprOpenGLImpl::setViewport(GLint x, GLint y, GLsizei width, GLsizei height) {
    if (m_lastViewport.x == x && m_lastViewport.y == y && m_lastViewport.width == width && m_lastViewport.height == height)
        return;

    glViewport(x, y, width, height);
    m_lastViewport = {.x = x, .y = y, .width = width, .height = height};
}

void CHyprOpenGLImpl::setActiveTexture(GLenum texture) {
    if (m_activeTexture == texture)
        return;

    GLCALL(glActiveTexture(texture));
    m_activeTexture = texture;
}

void CHyprOpenGLImpl::bindTexture(GLenum target, GLuint texID) {
    if (m_activeTexture >= GL_TEXTURE0 && m_activeTexture < GL_TEXTURE0 + MAX_SHADOWED_TEX_UNITS) {
        const size_t unit = sc<size_t>(m_activeTexture - GL_TEXTURE0);
        if (target == GL_TEXTURE_2D) {
            if (m_boundTex2D[unit] == texID)
                return;
            m_boundTex2D[unit] = texID;
        } else if (target == GL_TEXTURE_EXTERNAL_OES) {
            if (m_boundTexExt[unit] == texID)
                return;
            m_boundTexExt[unit] = texID;
        }
    }

    GLCALL(glBindTexture(target, texID));
}

void CHyprOpenGLImpl::onTextureDeleted(GLuint texID) {
    if (texID == 0)
        return;

    for (size_t i = 0; i < MAX_SHADOWED_TEX_UNITS; ++i) {
        if (m_boundTex2D[i] == texID)
            m_boundTex2D[i] = 0;
        if (m_boundTexExt[i] == texID)
            m_boundTexExt[i] = 0;
    }
}

void CHyprOpenGLImpl::blendFunc(GLenum sfactor, GLenum dfactor) {
    if (m_blendSFactor == sfactor && m_blendDFactor == dfactor)
        return;

    GLCALL(glBlendFunc(sfactor, dfactor));
    m_blendSFactor = sfactor;
    m_blendDFactor = dfactor;
}

void CHyprOpenGLImpl::bindArrayBuffer(GLuint buffer) {
    if (m_boundArrayBuffer == buffer)
        return;

    GLCALL(glBindBuffer(GL_ARRAY_BUFFER, buffer));
    m_boundArrayBuffer = buffer;
}

void CHyprOpenGLImpl::bindVertexArray(GLuint vao) {
    if (m_boundVao == vao)
        return;

    GLCALL(glBindVertexArray(vao));
    m_boundVao = vao;
}

void CHyprOpenGLImpl::onVertexArrayDeleted(GLuint vao) {
    if (m_boundVao == vao)
        m_boundVao = 0;
}

void CHyprOpenGLImpl::bindFramebuffer(GLenum target, GLuint fb) {
    const bool DRAW = target == GL_FRAMEBUFFER || target == GL_DRAW_FRAMEBUFFER;
    const bool READ = target == GL_FRAMEBUFFER || target == GL_READ_FRAMEBUFFER;

    if ((DRAW || READ) && (!DRAW || m_boundDrawFB == fb) && (!READ || m_boundReadFB == fb))
        return;

    GLCALL(glBindFramebuffer(target, fb));

    if (DRAW)
        m_boundDrawFB = fb;
    if (READ)
        m_boundReadFB = fb;
}

void CHyprOpenGLImpl::onFramebufferDeleted(GLuint fb) {
    if (m_boundDrawFB == fb)
        m_boundDrawFB = 0;
    if (m_boundReadFB == fb)
        m_boundReadFB = 0;

    // Normalize every saved binding now, before GL can reuse the deleted name.
    for (auto guard = m_bindingGuard; guard; guard = guard->m_previous) {
        if (guard->m_drawFB == fb)
            guard->m_drawFB = 0;
        if (guard->m_readFB == fb)
            guard->m_readFB = 0;
    }
}

CFramebufferBindingGuard::CFramebufferBindingGuard(WP<CHyprOpenGLImpl> backend) : m_backend(std::move(backend)) {
    if (!m_backend)
        return;

    m_previous                = m_backend->m_bindingGuard;
    m_drawFB                  = m_backend->m_boundDrawFB;
    m_readFB                  = m_backend->m_boundReadFB;
    const auto& viewport      = m_backend->m_lastViewport;
    m_viewport                = {viewport.x, viewport.y, viewport.width, viewport.height};
    m_backend->m_bindingGuard = this;
}

CFramebufferBindingGuard::~CFramebufferBindingGuard() {
    if (!m_backend)
        return;

    RASSERT(m_backend->m_bindingGuard == this, "Framebuffer binding guards must unwind in order");
    m_backend->m_bindingGuard = m_previous;
    m_backend->bindFramebuffer(GL_DRAW_FRAMEBUFFER, m_drawFB);
    m_backend->bindFramebuffer(GL_READ_FRAMEBUFFER, m_readFB);
    m_backend->setViewport(m_viewport[0], m_viewport[1], m_viewport[2], m_viewport[3]);
}

void CHyprOpenGLImpl::setCapStatus(int cap, bool status) {
    const auto getCapIndex = [cap]() {
        switch (cap) {
            case GL_BLEND: return CAP_STATUS_BLEND;
            case GL_SCISSOR_TEST: return CAP_STATUS_SCISSOR_TEST;
            case GL_STENCIL_TEST: return CAP_STATUS_STENCIL_TEST;
            default: return CAP_STATUS_END;
        }
    };

    auto idx = getCapIndex();

    if (idx == CAP_STATUS_END) {
        if (status)
            GLCALL(glEnable(cap))
        else
            GLCALL(glDisable(cap));

        return;
    }

    if (m_capStatus[idx] == status)
        return;

    if (status) {
        m_capStatus[idx] = status;
        GLCALL(glEnable(cap));
    } else {
        m_capStatus[idx] = status;
        GLCALL(glDisable(cap));
    }
}

bool CHyprOpenGLImpl::getCapStatus(int cap) const {
    switch (cap) {
        case GL_BLEND: return m_capStatus[CAP_STATUS_BLEND];
        case GL_SCISSOR_TEST: return m_capStatus[CAP_STATUS_SCISSOR_TEST];
        case GL_STENCIL_TEST: return m_capStatus[CAP_STATUS_STENCIL_TEST];
        default: return false;
    }
}

std::vector<uint64_t> CHyprOpenGLImpl::getDRMFormatModifiers(DRMFormat drmFormat) {
    SDRMFormat format;

    for (const auto& fmt : m_drmFormats) {
        if (fmt.drmFormat == drmFormat) {
            format = fmt;
            break;
        }
    }

    return format.modifiers;
}

bool CHyprOpenGLImpl::explicitSyncSupported() {
    return m_exts.EGL_ANDROID_native_fence_sync_ext;
}

bool CHyprOpenGLImpl::fp16Supported() {
    return m_fp16Supported;
}

WP<CShader> CHyprOpenGLImpl::getShaderVariant(ePreparedFragmentShader frag, ShaderFeatureFlags features, eTransferFunction sourceTF, eTransferFunction targetTF) {
    return getShaderVariant(frag, SShaderVariant{.features = features, .sourceTF = sourceTF, .targetTF = targetTF});
}

bool CHyprOpenGLImpl::hasShaderVariant(ePreparedFragmentShader frag, const SShaderVariant& variant) const {
    return m_shaders && m_shaders->fragVariants[frag].contains(variant);
}

WP<CShader> CHyprOpenGLImpl::getShaderVariant(ePreparedFragmentShader frag, const SShaderVariant& variant) {
    auto& variants = m_shaders->fragVariants[frag];
    auto  it       = variants.find(variant);

    if (it == variants.end()) {
        if (auto inFlight = m_shaderPrewarmer.takeInFlight(frag, variant)) {
            if (inFlight->finishProgramAsync(true)) {
                it = variants.emplace(variant, std::move(inFlight)).first;
                return it->second;
            }
        }

        auto shader = makeShared<CShader>();

        LOG(Log::INFO, "compiling feature set {} (TFs {} -> {}) for {}", variant.features, sc<int>(variant.sourceTF), sc<int>(variant.targetTF), FRAG_SHADERS[frag]);

        const auto fragSrc = Render::shaderLoader()->getVariantSource(frag, variant);

        if (!shader->createProgram(m_shaders->TEXVERTSRC, fragSrc, true, true))
            LOG(Log::ERR, "shader features {} failed for {}", variant.features, FRAG_SHADERS[frag]);

        if (!shader->loadedFromBinaryCache())
            scheduleShaderCompilerRelease();

        it = variants.emplace(variant, std::move(shader)).first;
        return it->second;
    }

    ASSERT(it->second);
    return it->second;
}

static constexpr auto SHADER_COMPILER_RELEASE_DELAY = std::chrono::seconds(10);

// compiles tend to come in bursts, release once they've settled
void CHyprOpenGLImpl::scheduleShaderCompilerRelease() {
    m_shaderCompilerReleaseTimer->updateTimeout(SHADER_COMPILER_RELEASE_DELAY);
}

static constexpr auto IDLE_VRAM_TRIM_DELAY = std::chrono::seconds(120);

void                  CHyprOpenGLImpl::scheduleIdleVramTrim() {
    if (m_idleVramTrimTimer && !m_idleVramTrimTimer->armed())
        m_idleVramTrimTimer->updateTimeout(IDLE_VRAM_TRIM_DELAY);
}

void CHyprOpenGLImpl::trimIdleCaches(const PHLMONITOR& /*monitor*/, bool aggressive) {
    const auto now = std::chrono::steady_clock::now();

    makeEGLCurrent();

    bool       anyRemaining = m_halfMipCache.trimIdle(now, IDLE_VRAM_TRIM_DELAY, aggressive);

    if (aggressive)
        m_shadowNinePatchCache.clear(this);

    const bool hasLiquidScratch = std::ranges::any_of(m_liquidScratchFBs, [](const auto& fb) { return fb && fb->isAllocated(); }) || !m_liquidFinalFBPool.empty();
    if (hasLiquidScratch) {
        if (aggressive || (now - m_liquidScratchLastUsed) >= IDLE_VRAM_TRIM_DELAY)
            releaseLiquidScratchFBs(*this);
        else
            anyRemaining = true;
    }

    if (anyRemaining && !aggressive)
        scheduleIdleVramTrim();
}

std::vector<SDRMFormat> CHyprOpenGLImpl::getDRMFormats() {
    return m_drmFormats;
}

void SRenderModifData::applyToBox(CBox& box) {
    if (!enabled)
        return;

    for (auto const& [type, val] : modifs) {
        try {
            switch (type) {
                case RMOD_TYPE_SCALE: box.scale(std::any_cast<float>(val)); break;
                case RMOD_TYPE_SCALECENTER: box.scaleFromCenter(std::any_cast<float>(val)); break;
                case RMOD_TYPE_TRANSLATE: box.translate(std::any_cast<Vector2D>(val)); break;
                case RMOD_TYPE_ROTATE: box.rot += std::any_cast<float>(val); break;
                case RMOD_TYPE_ROTATECENTER: {
                    const auto   THETA = std::any_cast<float>(val);
                    const double COS   = std::cos(THETA);
                    const double SIN   = std::sin(THETA);
                    box.rot += THETA;
                    const auto OLDPOS = box.pos();
                    box.x             = OLDPOS.x * COS - OLDPOS.y * SIN;
                    box.y             = OLDPOS.y * COS + OLDPOS.x * SIN;
                }
            }
        } catch (std::bad_any_cast& e) { LOG(Log::ERR, "BUG THIS OR PLUGIN ERROR: caught a bad_any_cast in SRenderModifData::applyToBox!"); }
    }
}

void SRenderModifData::applyToRegion(CRegion& rg) {
    if (!enabled)
        return;

    for (auto const& [type, val] : modifs) {
        try {
            switch (type) {
                case RMOD_TYPE_SCALE: rg.scale(std::any_cast<float>(val)); break;
                case RMOD_TYPE_SCALECENTER: rg.scale(std::any_cast<float>(val)); break;
                case RMOD_TYPE_TRANSLATE: rg.translate(std::any_cast<Vector2D>(val)); break;
                case RMOD_TYPE_ROTATE: /* TODO */
                case RMOD_TYPE_ROTATECENTER: break;
            }
        } catch (std::bad_any_cast& e) { LOG(Log::ERR, "BUG THIS OR PLUGIN ERROR: caught a bad_any_cast in SRenderModifData::applyToRegion!"); }
    }
}

float SRenderModifData::combinedScale() {
    if (!enabled)
        return 1;

    float scale = 1.f;
    for (auto const& [type, val] : modifs) {
        try {
            switch (type) {
                case RMOD_TYPE_SCALE: scale *= std::any_cast<float>(val); break;
                case RMOD_TYPE_SCALECENTER:
                case RMOD_TYPE_TRANSLATE:
                case RMOD_TYPE_ROTATE:
                case RMOD_TYPE_ROTATECENTER: break;
            }
        } catch (std::bad_any_cast& e) { LOG(Log::ERR, "BUG THIS OR PLUGIN ERROR: caught a bad_any_cast in SRenderModifData::combinedScale!"); }
    }
    return scale;
}

UP<CEGLSync> CEGLSync::create() {
    RASSERT(Render::GL::gl()->m_exts.EGL_ANDROID_native_fence_sync_ext, "Tried to create an EGL sync when syncs are not supported on the gpu");

    EGLSyncKHR sync = Render::GL::gl()->m_proc.eglCreateSyncKHR(Render::GL::gl()->m_eglDisplay, EGL_SYNC_NATIVE_FENCE_ANDROID, nullptr);

    if UNLIKELY (sync == EGL_NO_SYNC_KHR) {
        LOG(Log::ERR, "eglCreateSyncKHR failed");
        return nullptr;
    }

    // we need to flush otherwise we might not get a valid fd
    glFlush();

    int fd = Render::GL::gl()->m_proc.eglDupNativeFenceFDANDROID(Render::GL::gl()->m_eglDisplay, sync);
    if UNLIKELY (fd == EGL_NO_NATIVE_FENCE_FD_ANDROID) {
        const auto ERR = eglGetError();
        LOG(Log::ERR, "eglDupNativeFenceFDANDROID failed: 0x{:x}", sc<int>(ERR));

        if (Render::GL::gl()->m_proc.eglDestroySyncKHR(Render::GL::gl()->m_eglDisplay, sync) != EGL_TRUE)
            LOG(Log::ERR, "eglDestroySyncKHR failed after eglDupNativeFenceFDANDROID failure");

        return nullptr;
    }

    UP<CEGLSync> eglSync(new CEGLSync);
    eglSync->m_fd    = CFileDescriptor(fd);
    eglSync->m_sync  = sync;
    eglSync->m_valid = true;

    return eglSync;
}

CEGLSync::~CEGLSync() {
    if UNLIKELY (m_sync == EGL_NO_SYNC_KHR)
        return;

    if UNLIKELY (Render::GL::gl() && Render::GL::gl()->m_proc.eglDestroySyncKHR(Render::GL::gl()->m_eglDisplay, m_sync) != EGL_TRUE)
        LOG(Log::ERR, "eglDestroySyncKHR failed");
}

bool CEGLSync::isValid() {
    return m_valid && m_sync != EGL_NO_SYNC_KHR && m_fd.isValid();
}
