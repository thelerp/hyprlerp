#include "GLRenderer.hpp"
#include "BlurPolicy.hpp"
#include "decorations/CHyprInnerGlowDecoration.hpp"
#include <aquamarine/output/Output.hpp>
#include "../config/ConfigValue.hpp"
#include "../pointer/cursor/CursorManager.hpp"
#include "../pointer/PointerManager.hpp"
#include "../protocols/SessionLock.hpp"
#include "../protocols/LayerShell.hpp"
#include "../protocols/PresentationTime.hpp"
#include "../protocols/core/DataDevice.hpp"
#include "../protocols/core/Compositor.hpp"
#include "../debug/Overlay.hpp"
#include "../desktop/state/WindowState.hpp"
#include "../desktop/view/window/Window.hpp"
#include "../desktop/view/window/WindowPresentation.hpp"
#include "../event/EventBus.hpp"
#include "../output/Monitor.hpp"
#include "../output/MonitorFrameScheduler.hpp"
#include "pass/TexPassElement.hpp"
#include "pass/SurfacePassElement.hpp"
#include "../debug/log/Logger.hpp"
#include "../protocols/types/ContentType.hpp"
#include "../state/MonitorState.hpp"
#include "../helpers/string/StringUtils.hpp"
#include "OpenGL.hpp"
#include "Renderer.hpp"
#include "WindowRenderPresentation.hpp"
#include "./gl/GLElementRenderer.hpp"
#include "./gl/GLFramebuffer.hpp"
#include "./gl/GLTexture.hpp"
#include "./gl/blur/Factory.hpp"
#include "./gl/blur/Provider.hpp"
#include "../output/Damage.hpp"

#include <cstdint>
#include <ranges>
#include <hyprutils/memory/SharedPtr.hpp>
#include <linux/sync_file.h>
#include <sys/ioctl.h>
#include <hyprutils/memory/UniquePtr.hpp>
#include <hyprutils/utils/ScopeGuard.hpp>
using namespace Hyprutils::Utils;
using namespace Hyprutils::OS;
using enum NContentType::eContentType;
using namespace NColorManagement;
using namespace Render;
using namespace Render::GL;

extern "C" {
#include <xf86drm.h>
}

namespace {
    constexpr auto RESET_STATUS_CHECK_INTERVAL = std::chrono::seconds(2);

    void           maybeCheckResetStatus(bool force) {
        static Time::steady_tp lastCheck{};
        const auto             now = Time::steadyNow();
        if (!force && lastCheck != Time::steady_tp{} && (now - lastCheck) < RESET_STATUS_CHECK_INTERVAL)
            return;

        lastCheck = now;
        Render::GL::gl()->checkResetStatus();
    }
}

CHyprGLRenderer::CHyprGLRenderer() : IHyprRenderer(), m_elementRenderer(makeUnique<CGLElementRenderer>()) {
    // KMS can be display-only; classify the active GL renderer instead of the DRM driver.
    Render::GL::gl()->makeEGLCurrent();
    if (const auto* renderer = rc<const char*>(glGetString(GL_RENDERER))) {
        const std::string_view name{renderer};
        m_software = StringUtils::containsCaseInsensitive(name, "llvmpipe") || StringUtils::containsCaseInsensitive(name, "softpipe") ||
            StringUtils::containsCaseInsensitive(name, "Software Rasterizer");
    }

    refreshBlurProvider();
    m_preRenderListener = Event::bus()->m_events.render.pre.listen([this](PHLMONITOR monitor) { preRender(monitor); });
}

CHyprGLRenderer::~CHyprGLRenderer() {
    // The renderer is destroyed before OpenGL. Complete even submissions whose
    // readable callbacks will only be discarded during event-loop teardown.
    Render::GL::gl()->makeEGLCurrent();
    glFinish();
    m_context.m_usedAsyncBuffers.clear();
    m_pendingBufferUses.clear();
}

IHyprRenderer::eType CHyprGLRenderer::type() {
    return RT_GL;
}

void CHyprGLRenderer::initRender() {
    Render::GL::gl()->makeEGLCurrent();
}

bool CHyprGLRenderer::initRenderBuffer(CRenderContext& ctx, SP<Aquamarine::IBuffer> buffer, uint32_t fmt) {
    try {
        ctx.m_currentRenderbuffer = getOrCreateRenderbuffer(buffer, fmt);
    } catch (std::exception& e) {
        LOG(Log::ERR, "getOrCreateRenderbuffer failed for {}", NFormatUtils::drmFormatName(fmt));
        return false;
    }

    return !!ctx.m_currentRenderbuffer;
}

bool CHyprGLRenderer::beginFullFakeRenderInternal(CRenderContext& ctx, PHLMONITOR pMonitor, CRegion& damage, SP<IFramebuffer> fb, bool simple) {
    initRender();

    RASSERT(fb, "Cannot render FULL_FAKE without a provided fb!");
    bindFB(ctx, fb);
    if (simple)
        Render::GL::gl()->beginSimple(ctx, pMonitor, damage, nullptr, fb);
    else
        return Render::GL::gl()->begin(ctx, pMonitor, damage, fb);
    return true;
}

bool CHyprGLRenderer::beginRenderInternal(CRenderContext& ctx, PHLMONITOR pMonitor, CRegion& damage, bool simple) {

    ctx.m_currentRenderbuffer->bind();
    ctx.m_data.currentFB = ctx.m_currentRenderbuffer->getFB();
    if (simple)
        Render::GL::gl()->beginSimple(ctx, pMonitor, damage, ctx.m_currentRenderbuffer);
    else
        return Render::GL::gl()->begin(ctx, pMonitor, damage);

    return true;
}

SRenderResult CHyprGLRenderer::endRender(const std::function<void()>& renderingDoneCallback) {
    if (!m_context.active()) {
        LOG(Log::ERR, "Cannot end rendering without an active render context");
        return {};
    }

    bool              finished = false;
    const CScopeGuard cleanup([&] {
        if (!finished)
            abortRender();
    });

    const auto        PMONITOR = m_context.m_data.pMonitor;
    const auto        mode     = m_context.m_mode;

    m_context.m_data.damage = m_context.m_pass.render(m_context, m_context.m_data.damage);

    if (mode != RENDER_MODE_TO_BUFFER_READ_ONLY)
        Render::GL::gl()->end(m_context);

    SRenderResult result{
        .finalDamage = m_context.m_data.damage,
    };

    if (mode == RENDER_MODE_NORMAL)
        PMONITOR->m_output->state->setBuffer(m_context.m_currentBuffer);

    // All draws use the same EGL context, so this submission also covers earlier
    // snapshots and aborted draws. Detach their locks before resetting the session.
    mergeSurfaceBufferUses(m_pendingBufferUses, m_context.m_usedAsyncBuffers);
    auto completedBuffers = mode == RENDER_MODE_FULL_FAKE ? std::vector<SSurfaceBufferUse>{} : std::exchange(m_pendingBufferUses, {});

    // Callbacks may begin another render. Release this session before invoking them.
    finishRender();
    finished = true;

    if (mode == RENDER_MODE_FULL_FAKE)
        return result;

    submitBufferUses(std::move(completedBuffers), mode == RENDER_MODE_NORMAL ? PMONITOR.lock() : PHLMONITOR{}, renderingDoneCallback);

    return result;
}

void CHyprGLRenderer::syncPendingBufferUses() {
    if (m_context.active() || m_pendingBufferUses.empty())
        return;

    initRender();
    submitBufferUses(std::exchange(m_pendingBufferUses, {}), nullptr, {});
}

void CHyprGLRenderer::submitBufferUses(std::vector<SSurfaceBufferUse> uses, PHLMONITOR inFenceMonitor, const std::function<void()>& renderingDoneCallback) {
    if (!explicitSyncSupported()) {
        LOG(Log::TRACE, "renderer: Explicit sync unsupported, falling back to implicit in endRender");

        submitImplicitSync();
        maybeCheckResetStatus(false);

        uses.clear(); // release all buffer refs and hope implicit sync works
        if (renderingDoneCallback)
            renderingDoneCallback();

        return;
    }

    auto eglSync = createSyncFDManager();

    if LIKELY (eglSync && eglSync->isValid()) {
        maybeCheckResetStatus(false);
        const bool                     asyncReleaseReady = attachSurfaceBufferReleaseFences(uses, eglSync->fd());
        const bool                     notifyScheduler   = inFenceMonitor && inFenceMonitor->m_frameScheduler && inFenceMonitor->m_frameScheduler->usesFenceTiming();
        const bool                     needsAsyncRelease = !uses.empty() || static_cast<bool>(renderingDoneCallback) || notifyScheduler;
        Hyprutils::OS::CFileDescriptor completionFD;
        if (asyncReleaseReady && needsAsyncRelease)
            completionFD = eglSync->fd().duplicate();
        if (inFenceMonitor) {
            inFenceMonitor->m_inFence = eglSync->takeFd();
#ifdef SYNC_IOC_SET_DEADLINE
            if (inFenceMonitor->m_inFence.isValid() && inFenceMonitor->m_refreshRate > 0.F) {
                const auto        now        = Time::steadyNow();
                const auto        target     = (inFenceMonitor->m_frameScheduler && inFenceMonitor->m_frameScheduler->targetVBlank().has_value()) ?
                    *inFenceMonitor->m_frameScheduler->targetVBlank() :
                    inFenceMonitor->predictNextPresentTime(now);
                const auto        interval   = inFenceMonitor->refreshInterval();
                const auto        lead       = std::clamp(interval / 4, std::chrono::nanoseconds(1'500'000), std::chrono::nanoseconds(3'500'000));
                const auto        deadline   = std::max(now, target - lead);
                const int64_t     deadlineNs = std::max<int64_t>(0, std::chrono::duration_cast<std::chrono::nanoseconds>(deadline.time_since_epoch()).count());
                sync_set_deadline args{.deadline_ns = sc<uint64_t>(deadlineNs), .pad = 0};
                ioctl(inFenceMonitor->m_inFence.get(), SYNC_IOC_SET_DEADLINE, &args);
            }
#endif
            inFenceMonitor->m_output->state->setExplicitInFence(inFenceMonitor->m_inFence.get());
        }

        // This may run inline. Finish all monitor bookkeeping before handing off.
        eglSync.reset();
        if (!asyncReleaseReady || (needsAsyncRelease && !completionFD.isValid())) {
            LOG(Log::ERR, "renderer: Failed to prepare release fences, waiting for GPU completion");
            // A missing completion FD or release fence cannot protect explicit-sync clients.
            glFinish();
            uses.clear();
            if (renderingDoneCallback)
                renderingDoneCallback();
            return;
        }

        if (needsAsyncRelease) {
            if (notifyScheduler) {
                static uint64_t s_inFenceToken = 0;
                const uint64_t  token          = ++s_inFenceToken;
                inFenceMonitor->m_frameScheduler->armInFenceWatch(token);
                PHLMONITORREF monRef = inFenceMonitor;
                releaseSurfaceBuffersOnReadable(std::move(completionFD), std::move(uses), [monRef, token, cb = renderingDoneCallback]() {
                    if (cb)
                        cb();
                    if (const auto m = monRef.lock(); m && m->m_frameScheduler)
                        m->m_frameScheduler->onInFenceWatchFired(token);
                });
            } else {
                releaseSurfaceBuffersOnReadable(std::move(completionFD), std::move(uses), renderingDoneCallback);
            }
        }
    } else {
        LOG(Log::ERR, "renderer: Explicit sync failed, waiting for GPU completion");
        maybeCheckResetStatus(true);

        // Without a fence, explicit-sync clients need GPU completion before release.
        glFinish();

        if (inFenceMonitor) {
            inFenceMonitor->m_inFence.reset();
            inFenceMonitor->m_output->state->resetExplicitFences();
        }

        eglSync.reset();
        uses.clear();
        if (renderingDoneCallback)
            renderingDoneCallback();
    }
}

void CHyprGLRenderer::submitImplicitSync() {
    static auto PNVIDIAANTIFLICKER = CConfigValue<Config::BOOL>("opengl:nvidia_anti_flicker");

    // nvidia doesn't have implicit sync, so we have to explicitly wait here, llvmpipe and other software renderer seems to bug out as well.
    if ((isNvidia() && *PNVIDIAANTIFLICKER) || isSoftware())
        glFinish();
    else
        glFlush(); // mark an implicit sync point
}

void CHyprGLRenderer::abortRender() {
    // Immediate draws may already have sampled these buffers. A later submission
    // (or shutdown) must synchronize them, without reporting a completed frame.
    mergeSurfaceBufferUses(m_pendingBufferUses, m_context.m_usedAsyncBuffers);
    IHyprRenderer::abortRender();
}

void CHyprGLRenderer::renderOffToMain(CRenderContext& ctx, SP<IFramebuffer> off) {
    Render::GL::gl()->renderOffToMain(ctx, off);
}

SP<IRenderbuffer> CHyprGLRenderer::getOrCreateRenderbufferInternal(SP<Aquamarine::IBuffer> buffer, uint32_t fmt) {
    Render::GL::gl()->makeEGLCurrent();
    return makeShared<CGLRenderbuffer>(buffer, fmt);
}

UP<ISyncFDManager> CHyprGLRenderer::createSyncFDManager() {
    return CEGLSync::create();
}

SP<ITexture> CHyprGLRenderer::createStencilTexture(const int width, const int height) {
    // Allocate the GL_DEPTH24_STENCIL8 backing store lazily on first stencil draw
    // (CGLFramebuffer::ensureStencilAttached) to save 8-32 MiB VRAM per monitor when
    // single-pass shader blur blending is active.
    auto tex    = makeShared<CGLTexture>();
    tex->m_size = {sc<double>(width), sc<double>(height)};
    return tex;
}

SP<ITexture> CHyprGLRenderer::createTexture(bool opaque) {
    Render::GL::gl()->makeEGLCurrent();
    return makeShared<CGLTexture>(opaque);
}

SP<ITexture> CHyprGLRenderer::createTexture(uint32_t drmFormat, uint8_t* pixels, uint32_t stride, const Vector2D& size, bool keepDataCopy, bool opaque) {
    Render::GL::gl()->makeEGLCurrent();
    return makeShared<CGLTexture>(drmFormat, pixels, stride, size, keepDataCopy, opaque);
}

SP<ITexture> CHyprGLRenderer::createTexture(const Aquamarine::SDMABUFAttrs& attrs, bool opaque, const NColorManagement::SColorRepresentation& representation) {
    Render::GL::gl()->makeEGLCurrent();
    const auto image = Render::GL::gl()->createEGLImage(attrs, representation);
    if (!image)
        return nullptr;
    return makeShared<CGLTexture>(attrs, image, opaque);
}

SP<ITexture> CHyprGLRenderer::createTexture(const int width, const int height, unsigned char* const data) {
    Render::GL::gl()->makeEGLCurrent();
    SP<ITexture> tex = makeShared<CGLTexture>();

    tex->allocate({width, height}, DRM_FORMAT_ARGB8888); // FIXME assume DRM_FORMAT_ARGB8888

    tex->m_size = {width, height};
    // copy the data to an OpenGL texture we have
    const GLint glFormat = GL_RGBA;
    const GLint glType   = GL_UNSIGNED_BYTE;

    tex->bind();
    tex->setTexParameter(GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    tex->setTexParameter(GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    tex->setTexParameter(GL_TEXTURE_SWIZZLE_R, GL_BLUE);
    tex->setTexParameter(GL_TEXTURE_SWIZZLE_B, GL_RED);

    glTexImage2D(GL_TEXTURE_2D, 0, glFormat, tex->m_size.x, tex->m_size.y, 0, glFormat, glType, data);
    tex->unbind();

    return tex;
}

SP<ITexture> CHyprGLRenderer::createTexture(cairo_surface_t* cairo) {
    Render::GL::gl()->makeEGLCurrent();
    const auto CAIROFORMAT = cairo_image_surface_get_format(cairo);
    auto       tex         = makeShared<CGLTexture>();

    tex->allocate({cairo_image_surface_get_width(cairo), cairo_image_surface_get_height(cairo)});

    const GLint glIFormat = CAIROFORMAT == CAIRO_FORMAT_RGB96F ? GL_RGB32F : GL_RGBA;
    const GLint glFormat  = CAIROFORMAT == CAIRO_FORMAT_RGB96F ? GL_RGB : GL_RGBA;
    const GLint glType    = CAIROFORMAT == CAIRO_FORMAT_RGB96F ? GL_FLOAT : GL_UNSIGNED_BYTE;

    const auto  DATA = cairo_image_surface_get_data(cairo);
    tex->bind();
    tex->setTexParameter(GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    tex->setTexParameter(GL_TEXTURE_MIN_FILTER, GL_LINEAR);

    if (CAIROFORMAT != CAIRO_FORMAT_RGB96F) {
        tex->setTexParameter(GL_TEXTURE_SWIZZLE_R, GL_BLUE);
        tex->setTexParameter(GL_TEXTURE_SWIZZLE_B, GL_RED);
        tex->m_drmFormat = DRM_FORMAT_ARGB8888;
    }

    glTexImage2D(GL_TEXTURE_2D, 0, glIFormat, tex->m_size.x, tex->m_size.y, 0, glFormat, glType, DATA);

    return tex;
}

SP<ITexture> CHyprGLRenderer::createTexture(std::span<const float> lut3D, size_t N) {
    Render::GL::gl()->makeEGLCurrent();
    return makeShared<CGLTexture>(lut3D, N);
}

bool CHyprGLRenderer::explicitSyncSupported() {
    return Render::GL::gl() && Render::GL::gl()->explicitSyncSupported();
}

bool CHyprGLRenderer::fp16Supported() {
    return Render::GL::gl() && Render::GL::gl()->fp16Supported();
}

void CHyprGLRenderer::makeContextCurrent() {
    if (Render::GL::gl())
        Render::GL::gl()->makeEGLCurrent();
}

void CHyprGLRenderer::destroyMonitorResources(PHLMONITORREF monitor) {
    if (Render::GL::gl())
        Render::GL::gl()->destroyMonitorResources(monitor);
}

std::string CHyprGLRenderer::backendVersionString() const {
    if (!Render::GL::gl())
        return "";

    return Render::GL::gl()->m_eglContextVersion == CHyprOpenGLImpl::EGL_CONTEXT_GLES_3_2 ? "3.2" : "3.0";
}

std::vector<SDRMFormat> CHyprGLRenderer::getDRMFormats() {
    return Render::GL::gl()->getDRMFormats();
}

std::vector<uint64_t> CHyprGLRenderer::getDRMFormatModifiers(DRMFormat format) {
    return Render::GL::gl()->getDRMFormatModifiers(format);
}

SP<IFramebuffer> CHyprGLRenderer::createFB(const std::string& name) {
    Render::GL::gl()->makeEGLCurrent();
    return makeShared<CGLFramebuffer>(name);
}

void CHyprGLRenderer::disableScissor() {
    Render::GL::gl()->disableScissor();
}

void CHyprGLRenderer::blend(bool enabled) {
    Render::GL::gl()->blend(enabled);
}

void CHyprGLRenderer::drawShadow(CRenderContext& ctx, const CBox& box, Math::SCornerRadii round, float roundingPower, int range, const Config::CGradientValueData& color, float a,
                                 const Render::SWindowRenderPresentation& presentation) {
    Render::GL::gl()->renderRoundedShadow(ctx, box, round, roundingPower, range, color, a, presentation);
}

void CHyprGLRenderer::drawShadow(CRenderContext& ctx, const CBox& box, Math::SCornerRadii round, float roundingPower, int range, const Config::CGradientValueData& grad1,
                                 const Config::CGradientValueData& grad2, float lerp, float a, const Render::SWindowRenderPresentation& presentation) {
    Render::GL::gl()->renderRoundedShadow(ctx, box, round, roundingPower, range, grad1, grad2, lerp, a, presentation);
}

void CHyprGLRenderer::drawGlow(CRenderContext& ctx, const CBox& box, Math::SCornerRadii round, float roundingPower, int range, const Config::CGradientValueData& color,
                               int glowPower, float a) {
    Render::GL::gl()->renderInnerGlow(ctx, box, round, roundingPower, range, color, glowPower, a);
}

void CHyprGLRenderer::drawGlow(CRenderContext& ctx, const CBox& box, Math::SCornerRadii round, float roundingPower, int range, const Config::CGradientValueData& grad1,
                               const Config::CGradientValueData& grad2, float lerp, int glowPower, float a) {
    Render::GL::gl()->renderInnerGlow(ctx, box, round, roundingPower, range, grad1, grad2, lerp, glowPower, a);
}

IGLBlurProvider* CHyprGLRenderer::getVariantProvider(Render::eBlurType type) {
    const auto idx = sc<size_t>(type);
    if (idx >= m_variantProviders.size())
        return m_blur.get();

    if (!m_variantProviders[idx])
        m_variantProviders[idx] = createBlurProvider(type, *Render::GL::gl());

    return m_variantProviders[idx].get();
}

SP<IFramebuffer> CHyprGLRenderer::blurFramebuffer(CRenderContext& ctx, SP<IFramebuffer> source, float strength, const CRegion& originalDamage, const SBlurContext& context) {
    const auto variant = BlurPolicy::resolveVariant(context.blurVariant, context.liquid);
    if (variant.has_value()) {
        if (auto* provider = getVariantProvider(*variant))
            return provider->blur(ctx, source, strength, originalDamage, context);
    }

    RASSERT(m_blur, "Cannot blur without a blur provider");
    return m_blur->blur(ctx, source, strength, originalDamage, context);
}

void CHyprGLRenderer::refreshBlurProvider() {
    static auto PBLURTYPE = CConfigValue<Config::INTEGER>("decoration:blur:variant");

    const auto  type = sc<eBlurType>(*PBLURTYPE);
    if (m_blur && m_blur->type() == type)
        return;

    m_blur = createBlurProvider(type, *Render::GL::gl());
}

void CHyprGLRenderer::expandBlurDamage(CRegion& damage, float multiplier) const {
    RASSERT(m_blur, "Cannot expand blur damage without a blur provider");
    CRegion baseDamage = damage.copy();
    m_blur->expandDamage(damage, multiplier);
    for (const auto& provider : m_variantProviders) {
        if (!provider)
            continue;
        CRegion variantDamage = baseDamage.copy();
        provider->expandDamage(variantDamage, multiplier);
        damage.add(variantDamage);
    }
}

void CHyprGLRenderer::expandBlurDamage(const CRenderContext& ctx, CRegion& damage, float multiplier) const {
    RASSERT(m_blur, "Cannot expand blur damage without a blur provider");
    CRegion baseDamage = damage.copy();
    m_blur->expandDamage(ctx, damage, multiplier);
    for (const auto& provider : m_variantProviders) {
        if (!provider)
            continue;
        CRegion variantDamage = baseDamage.copy();
        provider->expandDamage(ctx, variantDamage, multiplier);
        damage.add(variantDamage);
    }
}

void CHyprGLRenderer::expandBlurDamage(const CRenderContext& ctx, std::optional<eBlurType> variant, CRegion& damage, float multiplier) const {
    RASSERT(m_blur, "Cannot expand blur damage without a blur provider");
    if (variant.has_value()) {
        const auto idx = sc<size_t>(*variant);
        if (idx < m_variantProviders.size() && m_variantProviders[idx]) {
            m_variantProviders[idx]->expandDamage(ctx, damage, multiplier);
            return;
        }
    }
    m_blur->expandDamage(ctx, damage, multiplier);
}

bool CHyprGLRenderer::hasCachedBlurBackdrop(const CRenderContext& ctx, std::optional<eBlurType> variant, uint64_t backdropHash, float strength, const CRegion& region) const {
    if (backdropHash == 0 || region.empty())
        return false;
    if (variant.has_value()) {
        const auto idx = sc<size_t>(*variant);
        if (idx < m_variantProviders.size()) {
            const auto* provider = m_variantProviders[idx].get();
            return provider && provider->hasCachedBackdrop(ctx, backdropHash, strength, region);
        }
    }
    return m_blur && m_blur->hasCachedBackdrop(ctx, backdropHash, strength, region);
}

bool CHyprGLRenderer::blurProviderIsAnimated(CRenderContext& ctx) const {
    if (m_blur && m_blur->isAnimated(ctx))
        return true;
    for (const auto& provider : m_variantProviders) {
        if (provider && provider->isAnimated(ctx))
            return true;
    }
    return false;
}

bool CHyprGLRenderer::blurProviderRequiresLiveBlur() const {
    return m_blur && m_blur->requiresLiveBlur();
}

void CHyprGLRenderer::preRender(PHLMONITOR pMonitor) {
    static auto PBLURNEWOPTIMIZE = CConfigValue<Config::BOOL>("decoration:blur:new_optimizations");
    static auto PBLURXRAY        = CConfigValue<Config::BOOL>("decoration:blur:xray");
    static auto PBLUR            = CConfigValue<Config::BOOL>("decoration:blur:enabled");

    // Resource changes can invalidate the blur framebuffer, so resolve them before checking its state.
    (void)pMonitor->resources();

    if (!*PBLURNEWOPTIMIZE || !pMonitor->m_blurFBDirty || !*PBLUR || blurProviderRequiresLiveBlur())
        return;

    if (!pMonitor->m_solitaryClient.expired())
        return;

    bool hasWindows = false;
    for (const auto& w : Desktop::windowState()->windows()) {
        const auto& XRAY_RULE             = w->m_ruleApplicator->xray();
        const bool  XRAY                  = XRAY_RULE.hasValue() ? XRAY_RULE.valueOrDefault() : *PBLURXRAY;
        const auto  PWORKSPACE            = w->presentation().workspace();
        const bool  ON_ACTIVE_WORKSPACE   = PWORKSPACE && (PWORKSPACE == pMonitor->m_activeWorkspace || PWORKSPACE == pMonitor->m_activeSpecialWorkspace);
        const bool  FLOATING_USES_PREBLUR = w->isFloating() && !w->presentation().onSpecialWorkspace() && !XRAY_RULE.hasValue() && floatingWindowHasBackdropOnly(pMonitor, w);
        if (!ON_ACTIVE_WORKSPACE || !w->mapped() || w->isHidden() || !w->presentation().renderPresentation().alphaVisible || !w->presentation().visibleOn(pMonitor) ||
            ((w->isFloating() || w->presentation().onSpecialWorkspace()) && !XRAY && !FLOATING_USES_PREBLUR) || !w->shouldBlur())
            continue;

        hasWindows = true;
        break;
    }

    if (!hasWindows) {
        for (const auto& layer : pMonitor->m_layerSurfaceLayers) {
            if (std::ranges::any_of(layer, [](const auto& ls) { return ls->m_layerSurface && ls->m_ruleApplicator->xray().valueOrDefault() == 1; })) {
                hasWindows = true;
                break;
            }
        }
    }

    if (!hasWindows)
        return;

    Monitor::Damage::monitor(pMonitor);
    pMonitor->m_blurFBShouldRender = true;
}

void CHyprGLRenderer::setViewport(int x, int y, int width, int height) {
    Render::GL::gl()->setViewport(x, y, width, height);
}

bool CHyprGLRenderer::reloadShaders(const std::string& path) {
    return Render::GL::gl() && Render::GL::gl()->initShaders(path);
}

void CHyprGLRenderer::trimIdleVram(const PHLMONITOR& monitor, bool aggressive) {
    if (!Render::GL::gl())
        return;

    const auto now     = std::chrono::steady_clock::now();
    const auto maxIdle = std::chrono::seconds(120);

    Render::GL::gl()->makeEGLCurrent();
    bool anyRemaining = false;

    if (m_blur)
        anyRemaining |= m_blur->trimIdle(monitor, now, maxIdle, aggressive);
    for (auto& provider : m_variantProviders) {
        if (provider)
            anyRemaining |= provider->trimIdle(monitor, now, maxIdle, aggressive);
    }

    Render::GL::gl()->trimIdleCaches(monitor, aggressive);

    if (anyRemaining && !aggressive)
        Render::GL::gl()->scheduleIdleVramTrim();
}

SP<ITexture> CHyprGLRenderer::getBlurTexture(PHLMONITORREF pMonitor) {
    return pMonitor->resources()->m_blurFB->getTexture();
}

void CHyprGLRenderer::unsetEGL() {
    if (!Render::GL::gl())
        return;

    eglMakeCurrent(Render::GL::gl()->m_eglDisplay, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
}

WP<IElementRenderer> CHyprGLRenderer::elementRenderer() {
    return m_elementRenderer;
}
