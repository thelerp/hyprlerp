#include "Renderer.hpp"
#include "RendererInternal.hpp"
#include "../output/Damage.hpp"
#include "../Compositor.hpp"
#include "../helpers/math/Math.hpp"
#include <algorithm>
#include <aquamarine/backend/DRM.hpp>
#include <aquamarine/output/Output.hpp>
#include <cerrno>
#include <charconv>
#include <cmath>
#include <cstring>
#include <drm_mode.h>
#include <fcntl.h>
#include <unistd.h>
#include <xf86drmMode.h>
extern "C" {
#include <xf86drm.h>
}
#include <filesystem>
#include "../config/ConfigValue.hpp"
#include "../config/ConfigManager.hpp"
#include "../pointer/cursor/CursorManager.hpp"
#include "../pointer/PointerManager.hpp"
#include "../eventLoop/EventLoopManager.hpp"
#include "../protocols/core/DataDevice.hpp"
#include "../debug/Overlay.hpp"
#include "../notification/NotificationOverlay.hpp"
#include "../helpers/CursorShapes.hpp"
#include "../overview/MissionControl.hpp"
#include "../animation/AnimationManager.hpp"
#include "../fullscreen/FullscreenController.hpp"
#include "../screenshare/ScreenshareManager.hpp"
#include "../desktop/view/window/Window.hpp"
#include "../desktop/view/window/WindowEffectsController.hpp"
#include "../desktop/view/window/WindowPresentation.hpp"
#include "../desktop/state/FocusState.hpp"
#include "../desktop/state/FadingOutState.hpp"
#include "../desktop/state/WindowState.hpp"
#include "../protocols/LayerShell.hpp"
#include "../protocols/core/Compositor.hpp"
#include "../protocols/InputCapture.hpp"
#include "../protocols/DRMSyncobj.hpp"
#include "../protocols/LinuxDMABUF.hpp"
#include "../errorOverlay/Overlay.hpp"
#include "../layout/LayoutManager.hpp"
#include "../layout/algorithm/Algorithm.hpp"
#include "../layout/supplementary/DragController.hpp"
#include "../layout/space/Space.hpp"
#include "../desktop/DesktopTypes.hpp"
#include "../event/EventBus.hpp"
#include "../helpers/MainLoopExecutor.hpp"
#include "../output/Monitor.hpp"
#include "../output/OutputCommitCoordinator.hpp"
#include "../output/MonitorWindowTransaction.hpp"
#include "../state/MonitorState.hpp"
#include "macros.hpp"
#include "pass/TexPassElement.hpp"
#include "pass/ClearPassElement.hpp"
#include "pass/RectPassElement.hpp"
#include "pass/RendererHintsPassElement.hpp"
#include "pass/SurfacePassElement.hpp"
#include "pass/BackdropScopePassElement.hpp"
#include "scene/MonitorScene.hpp"
#include "SceneResources.hpp"
#include "../debug/log/Logger.hpp"
#include "../protocols/ColorManagement.hpp"
#include "../protocols/types/ContentType.hpp"
#include "AsyncResourceGatherer.hpp"
#include "ElementRenderer.hpp"
#include "Framebuffer.hpp"
#include "gl/GLFramebuffer.hpp"
#include "OpenGL.hpp"
#include "Texture.hpp"
#include "../protocols/types/SurfaceState.hpp"
#include "types.hpp"
#include "../output/MonitorColorController.hpp"
#include "../pointer/cursor/CursorVisibilityController.hpp"
#include <hyprgraphics/color/Color.hpp>
#include <hyprutils/math/Mat3x3.hpp>
#include <hyprutils/math/Region.hpp>
#include <hyprutils/math/Vector2D.hpp>
#include <hyprutils/memory/SharedPtr.hpp>
#include <hyprutils/memory/UniquePtr.hpp>
#include <optional>
#include <type_traits>
#include <unordered_map>

#include <hyprutils/utils/ScopeGuard.hpp>
using namespace Hyprutils::Utils;
using namespace Hyprutils::OS;
using namespace NColorManagement;
using namespace Desktop::View;
using namespace Render;

UP<IHyprRenderer>& Render::renderer() {
    static UP<IHyprRenderer> p;
    return p;
}

void IHyprRenderer::setSurfaceScanoutMode(SP<CWLSurfaceResource> surface, PHLMONITOR monitor) {
    if (!PROTO::linuxDma)
        return;

    PROTO::linuxDma->updateScanoutTranche(surface, monitor);
}

IHyprRenderer::IHyprRenderer() {
    m_globalTimer.reset();

    if (Core::compositor()->m_aqBackend->hasSession()) {
        size_t drmDevices = 0;
        for (auto const& dev : Core::compositor()->m_aqBackend->session->sessionDevices) {
            const auto DRMV = drmGetVersion(dev->fd);
            if (!DRMV)
                continue;
            drmDevices++;
            std::string name = std::string{DRMV->name, DRMV->name_len};
            std::ranges::transform(name, name.begin(), tolower);

            if (name.contains("nvidia"))
                m_nvidia = true;
            else if (name.contains("i915"))
                m_intel = true;

            LOG(Log::DEBUG, "DRM driver information: {} v{}.{}.{} from {} description {}", name, DRMV->version_major, DRMV->version_minor, DRMV->version_patchlevel,
                std::string{DRMV->date, DRMV->date_len}, std::string{DRMV->desc, DRMV->desc_len});

            drmFreeVersion(DRMV);
        }
        m_mgpu = drmDevices > 1;
    } else {
        LOG(Log::DEBUG, "Aq backend has no session, omitting full DRM node checks");

        const auto DRMV = drmGetVersion(Core::compositor()->m_drm.fd);

        if (DRMV) {
            std::string name = std::string{DRMV->name, DRMV->name_len};
            std::ranges::transform(name, name.begin(), tolower);

            if (name.contains("nvidia"))
                m_nvidia = true;
            else if (name.contains("i915"))
                m_intel = true;

            LOG(Log::DEBUG, "Primary DRM driver information: {} v{}.{}.{} from {} description {}", name, DRMV->version_major, DRMV->version_minor, DRMV->version_patchlevel,
                std::string{DRMV->date, DRMV->date_len}, std::string{DRMV->desc, DRMV->desc_len});
        } else {
            LOG(Log::DEBUG, "No primary DRM driver information found");
        }

        drmFreeVersion(DRMV);
    }

    if (m_nvidia)
        LOG(Log::WARN, "NVIDIA detected, please remember to follow nvidia instructions on the wiki");

    if (const char* seamlessWall = getenv("GREETD_SEAMLESS_WALLPAPER"); seamlessWall && *seamlessWall) {
        static constexpr uintmax_t MAX_SEAMLESS_WALLPAPER_BYTES = 64ULL * 1024ULL * 1024ULL;
        std::error_code            ec;
        if (std::filesystem::is_regular_file(seamlessWall, ec) && !ec) {
            const auto sz = std::filesystem::file_size(seamlessWall, ec);
            if (!ec && sz > 0 && sz <= MAX_SEAMLESS_WALLPAPER_BYTES) {
                m_seamlessWallpaper     = true;
                m_seamlessWallpaperPath = seamlessWall;
                requestBackgroundResource();
            }
        }
        unsetenv("GREETD_SEAMLESS_WALLPAPER");
    }

    if (const char* readyFdEnv = getenv("GREETD_SEAMLESS_READY_FD"); readyFdEnv && *readyFdEnv) {
        const std::string_view sv{readyFdEnv};
        int                    parsedFd = -1;
        const auto [ptr, ec]            = std::from_chars(sv.data(), sv.data() + sv.size(), parsedFd);
        if (ec == std::errc{} && ptr == sv.data() + sv.size() && parsedFd >= 3) {
            const int flags = ::fcntl(parsedFd, F_GETFD);
            if (flags != -1) {
                (void)::fcntl(parsedFd, F_SETFD, flags | FD_CLOEXEC);
                m_seamlessReadyFD = parsedFd;
            }
        }
        unsetenv("GREETD_SEAMLESS_READY_FD");
    }

    m_listeners.windowUpdateRules = Event::bus()->m_events.window.updateRules.listen([this](PHLWINDOW window) {
        if (window->m_ruleApplicator->renderUnfocused().valueOrDefault())
            addWindowToRenderUnfocused(window);
    });

    m_renderUnfocusedTimer = makeShared<EventLoop::CEventLoopTimer>(
        std::nullopt,
        [this](SP<EventLoop::CEventLoopTimer> self, void* data) {
            static auto PFPS = CConfigValue<Config::INTEGER>("misc:render_unfocused_fps");

            if (m_renderUnfocused.empty())
                return;

            bool dirty = false;
            for (auto& w : m_renderUnfocused) {
                if (!w) {
                    dirty = true;
                    continue;
                }

                // windows can be visible and still be skipped at alpha 0 (e.g. inactive group members)
                if (!w->wlSurface() || !w->wlSurface()->resource() || (w->presentation().visible() && w->presentation().renderPresentation().alphaVisible))
                    continue;

                w->wlSurface()->resource()->breadthfirst(
                    [](SP<CWLSurfaceResource> surf, const Vector2D& offset, void* data) {
                        surf->m_stateQueue.unlockFirst(LOCK_REASON_FENCE | LOCK_REASON_FIFO | LOCK_REASON_TIMER);
                        surf->presentFeedback(Time::steadyNow(), Desktop::focusState()->monitor(), true);
                    },
                    nullptr);
            }

            if (dirty)
                std::erase_if(m_renderUnfocused, [](const auto& e) { return !e || !e->m_ruleApplicator->renderUnfocused().valueOr(false); });

            if (!m_renderUnfocused.empty())
                m_renderUnfocusedTimer->updateTimeout(std::chrono::milliseconds(1000 / *PFPS));
        },
        nullptr);

    if (m_seamlessWallpaper && EventLoop::mgr()) {
        m_seamlessBgReleaseTimer = makeShared<EventLoop::CEventLoopTimer>(
            std::chrono::seconds(10),
            [this](SP<EventLoop::CEventLoopTimer>, void*) {
                m_backgroundResource.reset();
                m_seamlessWallpaperPath.clear();
                m_seamlessBgReleased = true;
                m_seamlessBgReleaseTimer.reset();
            },
            nullptr);
        EventLoop::mgr()->addTimer(m_seamlessBgReleaseTimer);
    }

    EventLoop::mgr()->addTimer(m_renderUnfocusedTimer);
}

void Render::Detail::cancelLoopTimer(SP<EventLoop::CEventLoopTimer>& timer) {
    if (timer && EventLoop::mgr())
        EventLoop::mgr()->removeTimer(timer);
    timer.reset();
}

IHyprRenderer::~IHyprRenderer() {
    Render::Detail::cancelLoopTimer(m_seamlessReadyFallbackTimer);
    Render::Detail::cancelLoopTimer(m_seamlessBgReleaseTimer);
    if (m_seamlessReadyFD >= 0) {
        ::close(m_seamlessReadyFD);
        m_seamlessReadyFD = -1;
    }
}

void IHyprRenderer::notifySeamlessReady(std::optional<MONITORID> monitorId) {
    if (m_seamlessReadyFD < 0) {
        Render::Detail::cancelLoopTimer(m_seamlessReadyFallbackTimer);
        m_seamlessReadyMonitors.clear();
        return;
    }

    if (monitorId.has_value()) {
        if (!std::ranges::contains(m_seamlessReadyMonitors, *monitorId))
            m_seamlessReadyMonitors.push_back(*monitorId);

        if (const auto& monState = State::monitorState()) {
            for (const auto& m : monState->monitors()) {
                if (!m || !m->m_enabled || m->m_isUnsafeFallback || !m->m_dpmsStatus)
                    continue;
                if (!std::ranges::contains(m_seamlessReadyMonitors, m->m_id))
                    return;
            }
        }
    }

    Render::Detail::cancelLoopTimer(m_seamlessReadyFallbackTimer);
    m_seamlessReadyMonitors.clear();

    const int  fd   = std::exchange(m_seamlessReadyFD, -1);
    const char byte = '1';
    ssize_t    ret  = 0;
    do {
        ret = ::write(fd, &byte, 1);
    } while (ret < 0 && errno == EINTR);
    ::close(fd);
    LOG(Log::DEBUG, "Seamless handover: signalled GREETD_SEAMLESS_READY_FD (fd={})", fd);
}

void IHyprRenderer::scheduleSeamlessReadyFallback() {
    if (m_seamlessReadyFD < 0 || m_seamlessReadyFallbackTimer || !EventLoop::mgr())
        return;

    m_seamlessReadyFallbackTimer =
        makeShared<EventLoop::CEventLoopTimer>(std::chrono::milliseconds(250), [this](SP<EventLoop::CEventLoopTimer>, void*) { notifySeamlessReady(); }, nullptr);
    EventLoop::mgr()->addTimer(m_seamlessReadyFallbackTimer);
}

WP<Render::GL::CHyprOpenGLImpl> IHyprRenderer::glBackend() {
    return Render::GL::gl();
}

void IHyprRenderer::draw(CRenderContext& ctx, WP<IPassElement> element, const CRegion& damage) {
    ASSERT(element);
    if (!element)
        return;

    elementRenderer()->drawElement(ctx, element, damage);
}

void IHyprRenderer::draw(CRenderContext& ctx, const CBorderPassElement::SBorderData& data, const CRegion& damage) {
    elementRenderer()->drawElement(ctx, makeUnique<CBorderPassElement>(data), damage);
}

void IHyprRenderer::draw(CRenderContext& ctx, const CClearPassElement::SClearData& data, const CRegion& damage) {
    elementRenderer()->drawElement(ctx, makeUnique<CClearPassElement>(data), damage);
}

void IHyprRenderer::draw(CRenderContext& ctx, const CFramebufferElement::SFramebufferElementData& data, const CRegion& damage) {
    elementRenderer()->drawElement(ctx, makeUnique<CFramebufferElement>(data), damage);
}

void IHyprRenderer::draw(CRenderContext& ctx, const CRectPassElement::SRectData& data, const CRegion& damage) {
    elementRenderer()->drawElement(ctx, makeUnique<CRectPassElement>(data), damage);
}

void IHyprRenderer::draw(CRenderContext& ctx, const CRendererHintsPassElement::SData& data, const CRegion& damage) {
    elementRenderer()->drawElement(ctx, makeUnique<CRendererHintsPassElement>(data), damage);
}

void IHyprRenderer::draw(CRenderContext& ctx, const CShadowPassElement::SShadowData& data, const CRegion& damage) {
    elementRenderer()->drawElement(ctx, makeUnique<CShadowPassElement>(data), damage);
}

void IHyprRenderer::draw(CRenderContext& ctx, const CSurfacePassElement::SRenderData& data, const CRegion& damage) {
    elementRenderer()->drawElement(ctx, makeUnique<CSurfacePassElement>(data), damage);
}

void IHyprRenderer::draw(CRenderContext& ctx, const CTexPassElement::SRenderData& data, const CRegion& damage) {
    elementRenderer()->drawElement(ctx, makeUnique<CTexPassElement>(data), damage);
}

void IHyprRenderer::draw(CRenderContext& ctx, const CTextureMatteElement::STextureMatteData& data, const CRegion& damage) {
    elementRenderer()->drawElement(ctx, makeUnique<CTextureMatteElement>(data), damage);
}

void IHyprRenderer::bindFB(CRenderContext& ctx, SP<IFramebuffer> fb) {
    fb->bind();
    ctx.m_data.currentFB = fb;
}

CTempFramebufferScope IHyprRenderer::bindTempFB(CRenderContext& ctx, SP<IFramebuffer> fb) {
    return CTempFramebufferScope{*this, ctx, std::move(fb)};
}

CTempFramebufferScope::CTempFramebufferScope(IHyprRenderer& renderer, CRenderContext& ctx, SP<IFramebuffer> fb) :
    m_renderer(renderer), m_ctx(ctx), m_oldFB(ctx.m_data.currentFB), m_hasBackend(!!renderer.glBackend()), m_bindings(renderer.glBackend()) {
    m_renderer.bindFB(m_ctx, std::move(fb));
}

CTempFramebufferScope::~CTempFramebufferScope() {
    m_ctx.m_data.currentFB = std::move(m_oldFB);
    if (!m_hasBackend && m_ctx.m_data.currentFB)
        m_renderer.bindFB(m_ctx, m_ctx.m_data.currentFB);
}

bool IHyprRenderer::preBlurQueued(PHLMONITORREF pMonitor) {
    static auto PBLURNEWOPTIMIZE = CConfigValue<Config::BOOL>("decoration:blur:new_optimizations");
    static auto PBLUR            = CConfigValue<Config::BOOL>("decoration:blur:enabled");

    if (!pMonitor)
        return false;
    return pMonitor->m_blurFBDirty && *PBLURNEWOPTIMIZE && *PBLUR && pMonitor->m_blurFBShouldRender;
}

bool IHyprRenderer::preBlurQueued(CRenderContext& ctx) {
    if (!ctx.readOnlyEffects())
        return preBlurQueued(ctx.m_data.pMonitor);

    static auto PBLUR     = CConfigValue<Config::BOOL>("decoration:blur:enabled");
    const auto& resources = ctx.sceneResources();
    // Insert a conditional marker before windows. Pass analysis determines demand.
    return *PBLUR && resources->blurDirty() && resources->canPrecomputeBlur();
}

SP<ITexture> IHyprRenderer::createTexture(const SP<Aquamarine::IBuffer> buffer, bool keepDataCopy) {
    if (!buffer)
        return createTexture();

    auto attrs = buffer->dmabuf();

    if (!attrs.success) {
        // attempt shm
        auto shm = buffer->shm();

        if (!shm.success) {
            LOG(Log::ERR, "Cannot create a texture: buffer has no dmabuf or shm");
            return createTexture(buffer->opaque);
        }

        auto [pixelData, fmt, bufLen] = buffer->beginDataPtr(0);

        return createTexture(fmt, pixelData, bufLen, shm.size, keepDataCopy, buffer->opaque);
    }

    auto tex = createTexture(attrs, buffer->opaque);

    if (!tex) {
        LOG(Log::ERR, "Cannot create a texture: failed to create an Image");
        return createTexture(buffer->opaque);
    }

    return tex;
}

bool IHyprRenderer::beginRender(PHLMONITOR pMonitor, CRegion& damage, eRenderMode mode, SP<IHLBuffer> buffer, SP<IFramebuffer> fb, bool simple, const SRenderOptions& options,
                                std::optional<Monitor::CDamageRing::CTransaction>* damageTransaction) {
    if (m_context.active()) {
        LOG(Log::ERR, "Cannot begin rendering while a render context is active");
        return false;
    }

    const auto RESOURCES = pMonitor->resources();
    if (!m_context.begin(options.sceneResources ? options.sceneResources : RESOURCES->sceneResources()))
        return false;

    bool              started = false;
    const CScopeGuard cleanup([&] {
        if (!started)
            abortRender();
    });

    if (m_context.readOnlyEffects()) {
        if (mode == RENDER_MODE_NORMAL || (mode == RENDER_MODE_FULL_FAKE ? !fb : !buffer)) {
            LOG(Log::ERR, "Isolated scene resources require an offscreen destination");
            return false;
        }
        initRender();
        if (!RESOURCES->prepareSceneResources(*m_context.sceneResources()))
            return false;
    }

    m_context.m_mode                    = mode;
    m_context.m_data.pMonitor           = pMonitor;
    m_context.m_data.mouseZoomFactor    = options.mouseZoomFactor;
    m_context.m_data.mouseZoomUseMouse  = options.mouseZoomUseMouse;
    m_context.m_data.useNearestNeighbor = options.useNearestNeighbor;

    if (simple) {
        m_context.m_data.fbSize = fb ? fb->m_size : buffer->m_texture->m_size;
        setProjectionType(m_context, RPT_EXPORT);
    } else
        setProjectionType(m_context, RPT_MONITOR);

    if (m_context.readOnlyEffects())
        damage = CRegion{CBox{{}, simple ? m_context.m_data.fbSize : pMonitor->m_transformedSize}};

    const bool HAS_MIRROR_FB = RESOURCES->hasMirrorFB();

    if (!m_context.readOnlyEffects() && HAS_MIRROR_FB && !RESOURCES->shouldKeepMirrorFB())
        RESOURCES->releaseMirrorFB();

    if (m_context.m_mode == RENDER_MODE_FULL_FAKE) {
        started = beginFullFakeRenderInternal(m_context, pMonitor, damage, fb, simple);
        return started;
    }

    int bufferAge = 0;

    if (!buffer) {
        m_context.m_currentBuffer = pMonitor->m_output->swapchain->next(&bufferAge);
        if (!m_context.m_currentBuffer) {
            LOG(Log::ERR, "Failed to acquire swapchain buffer for {}", pMonitor->m_name);
            return false;
        }
        m_context.m_swapchainAcquired = true;
    } else
        m_context.m_currentBuffer = buffer;

    initRender();

    if (!initRenderBuffer(m_context, m_context.m_currentBuffer, pMonitor->m_output->state->state().drmFormat)) {
        LOG(Log::ERR, "failed to start a render pass for output {}, no RBO could be obtained", pMonitor->m_name);
        return false;
    }

    std::optional<Monitor::CDamageRing::CTransaction> transaction;
    if (m_context.m_mode == RENDER_MODE_NORMAL) {
        transaction.emplace(pMonitor->m_damage.beginTransaction());
        damage = transaction->getBufferDamage(bufferAge);

        if (pMonitor->needsACopyFB())
            damage.add(pMonitor->resources()->pendingMirrorFBDamage());
    }

    const auto res = beginRenderInternal(m_context, pMonitor, damage, simple);
    if (!res)
        return false;

    static bool initial = true;
    if (initial) {
        initAssets();
        initial = false;
    }

    if (transaction) {
        if (damageTransaction)
            *damageTransaction = std::move(transaction);
        else
            transaction->commit();
    }

    started = true;
    return true;
}

void IHyprRenderer::abortRender() {
    if (!m_context.active())
        return;

    if (m_context.m_swapchainAcquired)
        m_context.m_data.pMonitor->m_output->swapchain->rollback();

    finishRender();
}

void IHyprRenderer::syncPendingBufferUses() {
    ;
}

void IHyprRenderer::finishRender() {
    if (m_context.m_currentRenderbuffer)
        m_context.m_currentRenderbuffer->unbind();
    m_context.reset();
}

CRenderContext& IHyprRenderer::context() {
    return m_context;
}

void IHyprRenderer::setDamage(CRenderContext& ctx, const CRegion& damage_, std::optional<CRegion> finalDamage) {
    ctx.m_data.damage.set(damage_);
    ctx.m_data.finalDamage.set(finalDamage.value_or(damage_));
}

static Mat3x3 getFBProjection(PHLMONITORREF pMonitor, const Vector2D& size) {
    if (pMonitor->m_transform == WL_OUTPUT_TRANSFORM_NORMAL)
        return Mat3x3::identity();

    const Vector2D tfmd = pMonitor->m_transform % 2 == 1 ? Vector2D{size.y, size.x} : size;
    return Mat3x3::identity().translate(size / 2.0).transform(Math::wlTransformToHyprutils(pMonitor->m_transform)).translate(-tfmd / 2.0);
}

void IHyprRenderer::setProjectionType(CRenderContext& ctx, const Vector2D& fbSize) {
    ctx.m_data.fbSize = fbSize;
    setProjectionType(ctx, RPT_FB);
}

void IHyprRenderer::setProjectionType(CRenderContext& ctx, eRenderProjectionType projectionType) {
    ctx.m_data.projectionType = projectionType;
    switch (projectionType) {
        case RPT_MONITOR:
        case RPT_EXPORT: ctx.m_data.targetProjection = Mat3x3::identity(); break;
        case RPT_OUTPUT: ctx.m_data.targetProjection = ctx.m_data.pMonitor->getTransformMatrix(); break;
        case RPT_FB: ctx.m_data.targetProjection = getFBProjection(ctx.m_data.pMonitor, ctx.m_data.fbSize); break;
        default: UNREACHABLE();
    }
}

void IHyprRenderer::prepareOffscreenRenderContext(CRenderContext& ctx, const Vector2D& size, bool setExportProjection) {
    ctx.m_data.fbSize = size;
    if (setExportProjection)
        setProjectionType(ctx, RPT_EXPORT);
    ctx.m_data.transformDamage = false;
    setViewport(0, 0, sc<int>(size.x), sc<int>(size.y));
}

Mat3x3 IHyprRenderer::getBoxProjection(CRenderContext& ctx, const CBox& box, std::optional<eTransform> transform) {
    return ctx.m_data.targetProjection.projectBox(box, transform.value_or(HYPRUTILS_TRANSFORM_NORMAL), box.rot);
}

Mat3x3 IHyprRenderer::projectBoxToTarget(CRenderContext& ctx, const CBox& box, std::optional<eTransform> transform) {
    const auto TARGET_SIZE = ctx.m_data.projectionType == RPT_MONITOR ? ctx.m_data.pMonitor->m_transformedSize : ctx.m_data.fbSize;
    const auto OUTPUT_PROJECTION =
        ctx.m_data.projectionType == RPT_OUTPUT ? ctx.m_data.pMonitor->getScaleMatrix() : Mat3x3::outputProjection(TARGET_SIZE, HYPRUTILS_TRANSFORM_NORMAL);

    return OUTPUT_PROJECTION.copy().multiply(getBoxProjection(ctx, box, transform));
}

SP<IFramebuffer> IHyprRenderer::blurMainFramebuffer(CRenderContext& ctx, float strength, const CRegion& originalDamage, const SBlurContext& context) {
    const auto renderTarget = ctx.m_data.currentFB;
    const auto blurSource   = !ctx.m_backdropCaptures.empty() && ctx.m_backdropCaptures.back().framebuffer ? ctx.m_backdropCaptures.back().framebuffer : renderTarget;

    if (!blurSource || !blurSource->getTexture()) {
        LOG(Log::ERR, "BUG THIS: null fb texture while attempting to blur main fb?! (introspection off?!)");
        if (ctx.sceneResources())
            return ctx.sceneResources()->blurTexture() ? ctx.sceneResources()->blurFramebuffer() : nullptr;
        const auto blurFB = ctx.m_data.pMonitor->resources()->m_blurFB;
        return (blurFB && blurFB->isAllocated()) ? blurFB : nullptr;
    }

    auto guard = bindTempFB(ctx, renderTarget); // blurFramebuffer messes with FB bindings
    return blurFramebuffer(ctx, blurSource, strength, originalDamage, context);
}

void IHyprRenderer::copyFramebufferRegion(CRenderContext& ctx, const SP<IFramebuffer>& src, const SP<IFramebuffer>& dst, const CRegion& region) {
    if (!src || !dst || !src->getTexture() || region.empty())
        return;

    const auto                   backend    = glBackend();
    const auto                   savedBlend = backend && backend->blendEnabled();
    GL::CFramebufferBindingGuard bindings{backend};
    auto                         state = ctx.saveDrawState();
    CScopeGuard                  restoreBlend{[this, savedBlend] { blend(savedBlend); }};

    const auto                   srcGL = dynamicPointerCast<GL::CGLFramebuffer>(src);
    const auto                   dstGL = dynamicPointerCast<GL::CGLFramebuffer>(dst);
    if (backend && srcGL && dstGL && srcGL->getFBID() != 0 && dstGL->getFBID() != 0 && srcGL->m_size == dstGL->m_size && srcGL->m_drmFormat == dstGL->m_drmFormat) {
        backend->disableScissor();
        backend->bindFramebuffer(GL_READ_FRAMEBUFFER, srcGL->getFBID());
        backend->bindFramebuffer(GL_DRAW_FRAMEBUFFER, dstGL->getFBID());
        region.forEachRect(
            [](const auto& RECT) { glBlitFramebuffer(RECT.x1, RECT.y1, RECT.x2, RECT.y2, RECT.x1, RECT.y1, RECT.x2, RECT.y2, GL_COLOR_BUFFER_BIT, GL_NEAREST); });
    } else {
        bindFB(ctx, dst);
        ctx.m_data.damage             = region;
        ctx.m_data.renderModif        = {};
        ctx.m_data.useNearestNeighbor = true;
        blend(false);
        renderOffToMain(ctx, src);
    }
}

void IHyprRenderer::beginBackdropScope(CRenderContext& ctx, SP<SBackdropScope> scope) {
    RASSERT(scope, "Cannot begin a null backdrop scope");

    if (ctx.m_renderingSnapshot && !ctx.m_backdropCaptures.empty() && ctx.m_backdropCaptures.back().framebuffer) {
        ctx.m_backdropCaptures.emplace_back(CRenderContext::SBackdropCapture{.scope = std::move(scope), .framebuffer = ctx.m_backdropCaptures.back().framebuffer});
        return;
    }

    SP<IFramebuffer> backdrop;
    if (scope->required && !scope->damage.empty() && ctx.m_data.currentFB && ctx.m_data.currentFB->getTexture()) {
        CRegion copyDamage;
        if (scope->usesDefaultBlurVariant || scope->blurVariantMask != 0) {
            if (scope->usesDefaultBlurVariant) {
                CRegion exp = scope->damage.copy();
                expandBlurDamage(ctx, std::nullopt, exp);
                copyDamage.add(exp);
            }
            for (uint32_t i = 0; i < sc<uint32_t>(eBlurType::BLUR_TYPE_COUNT); ++i) {
                if (scope->blurVariantMask & (1U << i)) {
                    CRegion exp = scope->damage.copy();
                    expandBlurDamage(ctx, sc<eBlurType>(i), exp);
                    copyDamage.add(exp);
                }
            }
        } else {
            copyDamage = scope->damage.copy();
            expandBlurDamage(ctx, copyDamage);
        }
        copyDamage.expand(12.F);
        copyDamage.intersect(CBox{{}, ctx.m_data.pMonitor->m_transformedSize});

        if (!copyDamage.empty()) {
            backdrop = getWorkBuffer(ctx);
            if (backdrop) {
                copyFramebufferRegion(ctx, ctx.m_data.currentFB, backdrop, copyDamage);
            } else {
                static bool warned = false;
                if (!warned) {
                    warned = true;
                    LOG(Log::WARN, "Failed to allocate a clean backdrop buffer; live blur will include the current window's rendered content");
                }
            }
        }
    }

    ctx.m_backdropCaptures.emplace_back(CRenderContext::SBackdropCapture{.scope = std::move(scope), .framebuffer = std::move(backdrop)});
}

void IHyprRenderer::endBackdropScope(CRenderContext& ctx, SP<SBackdropScope> scope) {
    RASSERT(!ctx.m_backdropCaptures.empty() && ctx.m_backdropCaptures.back().scope == scope, "Unbalanced runtime backdrop scope");
    ctx.m_backdropCaptures.pop_back();
}

void IHyprRenderer::scheduleFrameForAnimatedBlur(CRenderContext& ctx, const CRegion& damage, bool usesPrecomputedBlur) {
    const auto monitor = ctx.m_data.pMonitor;
    if (ctx.readOnlyEffects() || ctx.m_mode != RENDER_MODE_NORMAL || !monitor || monitor->isMirror() || damage.empty())
        return;

    if (usesPrecomputedBlur)
        monitor->m_blurFBDirty = true;

    monitor->addDamage(damage);
}

void IHyprRenderer::preBlurForCurrentMonitor(CRenderContext& ctx, const CRegion& fakeDamage) {
    const auto blurredFB   = blurMainFramebuffer(ctx, 1, fakeDamage);
    const auto blurredTex  = blurredFB ? blurredFB->getTexture() : nullptr;
    const auto resources   = ctx.sceneResources();
    const auto destination = (resources && resources->isolated()) ? resources->blurFramebuffer() :
        (ctx.m_data.pMonitor ? ctx.m_data.pMonitor->resources()->ensureBlurFB() : nullptr);
    if (!blurredTex || !destination || !destination->isAllocated())
        return;

    const Vector2D monSize = ctx.m_data.pMonitor->m_transformedSize;
    const Vector2D dstSize = destination->m_size;
    CRegion        dstDamage{fakeDamage};
    if (monSize.x > 0.0 && monSize.y > 0.0 && dstSize != monSize) {
        dstDamage.scale({dstSize.x / monSize.x, dstSize.y / monSize.y});
        dstDamage.expand(1.0);
        dstDamage.intersect(CBox{0.0, 0.0, dstSize.x, dstSize.y});
    }

    // render onto blurFB at destination resolution (half-res for monitor m_blurFB)
    if (!dstDamage.empty()) {
        const auto backend = glBackend();
        const auto srcGL   = dynamicPointerCast<GL::CGLFramebuffer>(blurredFB);
        const auto dstGL   = dynamicPointerCast<GL::CGLFramebuffer>(destination);

        if (backend && srcGL && dstGL && srcGL->getFBID() != 0 && dstGL->getFBID() != 0 && srcGL->m_size == dstGL->m_size && srcGL->m_drmFormat == dstGL->m_drmFormat) {
            GL::CFramebufferBindingGuard bindings{backend};
            backend->disableScissor();
            backend->bindFramebuffer(GL_READ_FRAMEBUFFER, srcGL->getFBID());
            backend->bindFramebuffer(GL_DRAW_FRAMEBUFFER, dstGL->getFBID());
            dstGL->clearAfterInvalidation();
            dstDamage.forEachRect(
                [](const auto& rect) { glBlitFramebuffer(rect.x1, rect.y1, rect.x2, rect.y2, rect.x1, rect.y1, rect.x2, rect.y2, GL_COLOR_BUFFER_BIT, GL_NEAREST); });
        } else {
            auto              guard      = bindTempFB(ctx, destination);
            auto              state      = ctx.saveDrawState();
            const bool        savedBlend = backend && backend->blendEnabled();
            const CScopeGuard restoreBlend([this, savedBlend] { blend(savedBlend); });
            blend(false);

            ctx.m_data.fbSize          = dstSize;
            setProjectionType(ctx, RPT_EXPORT);
            ctx.m_data.transformDamage = false;

            draw(ctx,
                 CTexPassElement::SRenderData{
                     .tex    = blurredTex,
                     .box    = CBox{0, 0, dstSize.x, dstSize.y},
                     .damage = dstDamage,
                 },
                 dstDamage);
        }
    }

    if (resources)
        resources->completePreBlur();
    else {
        ctx.m_data.pMonitor->m_blurFBDirty        = false;
        ctx.m_data.pMonitor->m_blurFBShouldRender = false;
    }
}

static bool isSDR2HDR(CRenderContext& ctx, const NColorManagement::SImageDescription& imageDescription, const NColorManagement::SImageDescription& targetImageDescription) {
    // might be too strict
    return (imageDescription.transferFunction == NColorManagement::CM_TRANSFER_FUNCTION_SRGB ||
            imageDescription.transferFunction == NColorManagement::CM_TRANSFER_FUNCTION_GAMMA22) &&
        (targetImageDescription.transferFunction == NColorManagement::CM_TRANSFER_FUNCTION_ST2084_PQ ||
         targetImageDescription.transferFunction == NColorManagement::CM_TRANSFER_FUNCTION_HLG ||
         (targetImageDescription.transferFunction == NColorManagement::CM_TRANSFER_FUNCTION_EXT_LINEAR &&
          ctx.m_data.pMonitor->m_imageDescription->value().transferFunction == NColorManagement::CM_TRANSFER_FUNCTION_ST2084_PQ));
}

SCMSettings IHyprRenderer::getCMSettings(CRenderContext& ctx, const NColorManagement::PImageDescription imageDescription,
                                         const NColorManagement::PImageDescription targetImageDescription, SP<CWLSurfaceResource> surface, bool modifySDR, float sdrMinLuminance,
                                         int sdrMaxLuminance, bool shouldUseSurface) {
    const auto srcId = imageDescription->id();
    const auto dstId = targetImageDescription->id();
    void*      sPtr  = shouldUseSurface ? ctx.m_data.surface.get() : nullptr;

    for (auto const& entry : ctx.m_cmSettingsCache) {
        if (entry.srcDescId == srcId && entry.dstDescId == dstId && entry.surfacePtr == sPtr && entry.modifySDR == modifySDR && entry.sdrMinLuminance == sdrMinLuminance &&
            entry.sdrMaxLuminance == sdrMaxLuminance)
            return entry.settings;
    }

    const auto                          sdrEOTF = NTransferFunction::fromConfig();
    NColorManagement::eTransferFunction srcTF;

    int                                 tonemapMode = shouldUseSurface && ctx.m_data.currentWindow ? ctx.m_data.currentWindow->m_ruleApplicator->tonemap().valueOr(1) : 1;
    if (ctx.m_captureTonemap)
        tonemapMode = 1;

    if (shouldUseSurface && ctx.m_data.surface.valid() &&
        (imageDescription->value().transferFunction == CM_TRANSFER_FUNCTION_GAMMA22 || imageDescription->value().transferFunction == CM_TRANSFER_FUNCTION_SRGB)) {
        if (ctx.m_data.surface->m_colorManagement.valid()) {
            if (sdrEOTF == NTransferFunction::TF_FORCED_GAMMA22 && imageDescription->value().transferFunction == NColorManagement::eTransferFunction::CM_TRANSFER_FUNCTION_SRGB)
                srcTF = NColorManagement::eTransferFunction::CM_TRANSFER_FUNCTION_GAMMA22;
            else
                srcTF = imageDescription->value().transferFunction;
        } else if (sdrEOTF == NTransferFunction::TF_SRGB)
            srcTF = NColorManagement::eTransferFunction::CM_TRANSFER_FUNCTION_SRGB;
        else if (sdrEOTF == NTransferFunction::TF_GAMMA22 || sdrEOTF == NTransferFunction::TF_FORCED_GAMMA22)
            srcTF = NColorManagement::eTransferFunction::CM_TRANSFER_FUNCTION_GAMMA22;
        else
            srcTF = imageDescription->value().transferFunction;
    } else
        srcTF = imageDescription->value().transferFunction;

    const bool  needsSDRmod     = modifySDR && isSDR2HDR(ctx, imageDescription->value(), targetImageDescription->value());
    const float maxLuminance    = imageDescription->value().getContentMaxLuminance(imageDescription->value().luminances.max > 0 ? imageDescription->value().luminances.max :
                                                                                                                                  imageDescription->value().luminances.reference);
    const auto  dstMaxLuminance = targetImageDescription->value().luminances.max > 0 ? targetImageDescription->value().luminances.max : 10000;

    auto        matrix = imageDescription->getPrimaries()->convertMatrix(targetImageDescription->getPrimaries());
    auto        toXYZ  = targetImageDescription->getPrimaries()->value().toXYZ();

    const bool  needsMod = needsSDRmod &&
        ((ctx.m_data.pMonitor->m_sdrSaturation > 0 && ctx.m_data.pMonitor->m_sdrSaturation != 1.0f) ||
         (ctx.m_data.pMonitor->m_sdrBrightness > 0 && ctx.m_data.pMonitor->m_sdrBrightness != 1.0f));

    const float srcTFMin = imageDescription->value().getTFMinLuminance(needsSDRmod ? sdrMinLuminance : -1);
    const float srcTFMax = imageDescription->value().getTFMaxLuminance(needsSDRmod ? sdrMaxLuminance : -1);

    // in HDR, we need to map the sources reference white onto the target by scaling srcTFRange
    const bool SRC_IS_HDR = srcTF == NColorManagement::CM_TRANSFER_FUNCTION_ST2084_PQ || srcTF == NColorManagement::CM_TRANSFER_FUNCTION_HLG ||
        srcTF == NColorManagement::CM_TRANSFER_FUNCTION_EXT_LINEAR;
    const float SRC_REF = SRC_IS_HDR ? sc<float>(std::max(1U, imageDescription->value().luminances.reference)) : imageDescription->value().getTFRefLuminance();

    // HDR -> SDR captures of an HDR output: map the output's SDR black and white to the capture's, like the mirror copy
    const auto& MON_DESC   = ctx.m_data.pMonitor->m_imageDescription->value();
    const auto  DST_TF     = targetImageDescription->value().transferFunction;
    const bool  ANCHOR_SDR = ctx.m_captureTonemap && SRC_IS_HDR && MON_DESC.transferFunction == NColorManagement::CM_TRANSFER_FUNCTION_ST2084_PQ &&
        (DST_TF == NColorManagement::CM_TRANSFER_FUNCTION_SRGB || DST_TF == NColorManagement::CM_TRANSFER_FUNCTION_GAMMA22);
    const float SDR_WHITE          = sc<float>(std::max(1, sdrMaxLuminance));
    const float DST_REF            = sc<float>(targetImageDescription->value().luminances.reference);
    const float REF_SCALE          = needsSDRmod ? 1.F : ANCHOR_SDR ? sc<float>(std::max(1U, MON_DESC.luminances.reference)) / SRC_REF * DST_REF / SDR_WHITE : DST_REF / SRC_REF;
    const float SRC_MAX            = SRC_IS_HDR ? maxLuminance : srcTFMax;
    const float scaledMaxLuminance = SRC_MAX * REF_SCALE;

    const bool  needsTonemap = scaledMaxLuminance >= dstMaxLuminance * 1.01;

    // map black and reference white to the output. Linear work buffers start at 0, use the black level of the final output there
    const bool  IS_BT1886  = srcTF == NColorManagement::CM_TRANSFER_FUNCTION_BT1886;
    const bool  MAP_BLACK  = !needsSDRmod && (IS_BT1886 || srcTF == NColorManagement::CM_TRANSFER_FUNCTION_SRGB || srcTF == NColorManagement::CM_TRANSFER_FUNCTION_GAMMA22);
    const auto  BLACK_DESC = MAP_BLACK && targetImageDescription->value().transferFunction == NColorManagement::CM_TRANSFER_FUNCTION_EXT_LINEAR ?
        ctx.m_data.pMonitor->m_imageDescription :
        targetImageDescription;
    const float SRC_MIN    = MAP_BLACK ? BLACK_DESC->value().getTFMinLuminance() : srcTFMin * REF_SCALE;
    const float SRC_MAX_NITS =
        MAP_BLACK ? NColorManagement::mapBlackAndRefWhite(srcTFMin, srcTFMax, SRC_REF, SRC_MIN, targetImageDescription->value().luminances.reference) : srcTFMax * REF_SCALE;
    const auto MIRROR_TEX = ctx.m_data.mainFB ? ctx.m_data.mainFB->getMirrorTexture() : nullptr;

    auto       result = SCMSettings{
        .sourceTF        = srcTF,
        .targetTF        = targetImageDescription->value().transferFunction,
        .mirrorTF        = MIRROR_TEX && MIRROR_TEX->m_imageDescription ? MIRROR_TEX->m_imageDescription->value().transferFunction : NColorManagement::CM_TRANSFER_FUNCTION_SRGB,
        .srcTFRange      = {.min = SRC_MIN, .max = SRC_MAX_NITS},
        .dstTFRange      = {.min = ANCHOR_SDR ? std::max(0.F, sdrMinLuminance) * DST_REF / SDR_WHITE :
                                                targetImageDescription->value().getTFMinLuminance(needsSDRmod ? sdrMinLuminance : -1),
                            .max = targetImageDescription->value().getTFMaxLuminance(needsSDRmod ? sdrMaxLuminance : -1)},
        .bt1886Black     = IS_BT1886 ? std::pow(srcTFMin / srcTFMax, 1.F / 2.4F) : 0.F,
        .dstRefLuminance = targetImageDescription->value().luminances.reference,
        .convertMatrix   = matrix.mat(),

        .needsTonemap            = tonemapMode != 0 && needsTonemap,
        .tonemapMode             = tonemapMode,
        .maxLuminance            = needsTonemap && tonemapMode == 2 ? dstMaxLuminance : scaledMaxLuminance,
        .dstMaxLuminance         = dstMaxLuminance,
        .dstPrimaries2XYZ        = toXYZ.mat(),
        .needsSDRmod             = needsMod,
        .sdrSaturation           = needsSDRmod && ctx.m_data.pMonitor->m_sdrSaturation > 0 ? ctx.m_data.pMonitor->m_sdrSaturation : 1.0f,
        .sdrBrightnessMultiplier = needsSDRmod && ctx.m_data.pMonitor->m_sdrBrightness > 0 ? ctx.m_data.pMonitor->m_sdrBrightness : 1.0f,
    };

    ctx.m_cmSettingsCache.push_back({
        .srcDescId       = srcId,
        .dstDescId       = dstId,
        .surfacePtr      = sPtr,
        .modifySDR       = modifySDR,
        .sdrMinLuminance = sdrMinLuminance,
        .sdrMaxLuminance = sdrMaxLuminance,
        .settings        = result,
    });

    return result;
}

void IHyprRenderer::renderMirrored(CRenderContext& ctx) {
    auto monitor  = ctx.m_data.pMonitor;
    auto mirrored = monitor->m_mirrorOf;

    // saveBufferForMirror should create it
    if (!mirrored->resources()->hasMirrorFB())
        return;

    const double scale  = std::min(monitor->m_transformedSize.x / mirrored->m_transformedSize.x, monitor->m_transformedSize.y / mirrored->m_transformedSize.y);
    CBox         monbox = {0, 0, mirrored->m_transformedSize.x * scale, mirrored->m_transformedSize.y * scale};

    monbox.x = (monitor->m_transformedSize.x - monbox.w) / 2;
    monbox.y = (monitor->m_transformedSize.y - monbox.h) / 2;

    const auto MIRROR_TEX = mirrored->resources()->getMirrorTexture();

    addPassElement(ctx, makeUnique<CClearPassElement>(CClearPassElement::SClearData{CHyprColor(0, 0, 0, 0)}));

    CTexPassElement::SRenderData data;
    data.tex = MIRROR_TEX;
    data.box = monbox;

    addPassElement(ctx, makeUnique<CTexPassElement>(std::move(data)));
}

bool Render::canUseCursorOnlyFastPath(const SCursorOnlyCommitInput& in) {
    if (!in.commit || !in.drmBackend || !in.hasOutputBuffer || in.pendingPageFlip)
        return false;

    if (in.hasDamage || in.forceFullFrames > 0 || in.deferInitialCommit || in.softwareCursorLocked || in.shouldTear || in.directScanoutActive || in.pendingFrame ||
        in.hasActiveAnimation || in.outputCaptured || in.isMirror || in.hasMirrors || in.needsReconfig || in.stateUpdatesPending)
        return false;

    if ((in.committedProperties & CURSOR_ONLY_OUTPUT_PROPS) == 0)
        return false;

    if ((in.committedProperties & ~CURSOR_ONLY_OUTPUT_PROPS) != 0)
        return false;

    return true;
}

bool Render::canUseDamageLessFastPath(const SCursorOnlyCommitInput& in) {
    if (in.committedProperties != 0)
        return false;

    if (in.hasDamage || in.forceFullFrames > 0 || in.deferInitialCommit || in.shouldTear || in.directScanoutActive || in.pendingFrame || in.hasActiveAnimation ||
        in.outputCaptured || in.isMirror || in.hasMirrors || in.needsReconfig || in.stateUpdatesPending)
        return false;

    return true;
}

static bool computeMonitorBlurMotionActive(const PHLMONITOR& pMonitor) {
    static auto PADAPTIVE = CConfigValue<Config::BOOL>("decoration:blur:adaptive_motion");
    if (!*PADAPTIVE || !pMonitor)
        return false;

    if (Layout::mgr() && Layout::mgr()->dragController() && Layout::mgr()->dragController()->target()) {
        if (const auto target = Layout::mgr()->dragController()->target(); target->window() && target->window()->m_monitor == pMonitor)
            return true;
    }

    if (const auto ws = pMonitor->m_activeWorkspace; ws && (ws->m_renderOffset->isBeingAnimated() || ws->m_alpha->isBeingAnimated()))
        return true;

    if (Desktop::windowState()) {
        for (const auto& w : Desktop::windowState()->windows()) {
            if (!w || !w->mapped() || w->isHidden() || w->m_monitor != pMonitor)
                continue;
            if (!w->presentation().visibleOn(pMonitor))
                continue;
            if (w->positionAnimation()->isBeingAnimated() || w->sizeAnimation()->isBeingAnimated() || w->effects().hasActiveTransformers())
                return true;
        }
    }

    return false;
}

void IHyprRenderer::renderMonitor(PHLMONITOR pMonitor, bool commit) {
    if (m_renderingMonitor || m_context.active() || !pMonitor)
        return;

    // Hooks outside a render session must not re-enter monitor orchestration.
    m_renderingMonitor = true;
    const CScopeGuard                            monitorRenderGuard([this] { m_renderingMonitor = false; });

    static std::chrono::steady_clock::time_point renderStart        = std::chrono::steady_clock::now();
    static std::chrono::steady_clock::time_point renderStartOverlay = std::chrono::steady_clock::now();
    static std::chrono::steady_clock::time_point endRenderOverlay   = std::chrono::steady_clock::now();

    static auto                                  PDEBUGOVERLAY       = CConfigValue<Config::BOOL>("debug:overlay");
    static auto                                  PDAMAGETRACKINGMODE = CConfigValue<Config::INTEGER>("debug:damage_tracking");
    static auto                                  PDAMAGEBLINK        = CConfigValue<Config::BOOL>("debug:damage_blink");
    static auto                                  PSOLDAMAGE          = CConfigValue<Config::BOOL>("debug:render_solitary_wo_damage");
    static auto                                  PVFR                = CConfigValue<Config::BOOL>("debug:vfr");

    static int                                   damageBlinkCleanup = 0; // because double-buffered

    if (pMonitor->m_pixelSize.x < 1 || pMonitor->m_pixelSize.y < 1) {
        LOG(Log::ERR, "Refusing to render a monitor because of an invalid pixel size: {}", pMonitor->m_pixelSize);
        return;
    }

    if (!*PDAMAGEBLINK)
        damageBlinkCleanup = 0;

    if (*PDEBUGOVERLAY == 1)
        renderStart = std::chrono::steady_clock::now();

    if (!Core::compositor()->m_sessionActive)
        return;

    Event::bus()->m_events.render.preChecks.emit(pMonitor);

    if (Animation::mgr())
        Animation::mgr()->frameTick(pMonitor);

    {
        static bool once = true;
        if (once) {
            Event::bus()->m_events.start.emit();
            once = false;
        }
    }

    pMonitor->flushDirty();

    const auto TRANSACTION = WP<Monitor::CMonitorWindowTransaction>(pMonitor->m_windowTransaction);
    if (TRANSACTION)
        TRANSACTION->onPreRender();
    const CScopeGuard transactionGuard([TRANSACTION] {
        if (TRANSACTION)
            TRANSACTION->onPostRender();
    });

    // needsFrame can be cleared by commits that didnt consume our damage like a
    // commit while a pageflip was in flight, so pending damage must keep the frame alive.
    if (!pMonitor->m_output->needsFrame && pMonitor->m_forceFullFrames == 0 && !pMonitor->m_damage.hasChanged())
        return;

    if (!pMonitor->m_commitCoordinator->canBeginFrame()) {
        pMonitor->m_pendingFrame = true;
        return;
    }

    if (*PDEBUGOVERLAY == 1)
        Debug::overlay()->frameData(pMonitor);

    // tearing and DS first
    const bool MISSION_ACTIVE          = g_pMissionControl && g_pMissionControl->shouldRender(pMonitor);
    bool       shouldTear              = !MISSION_ACTIVE && pMonitor->updateTearing();
    const bool canAttemptDirectScanout = !MISSION_ACTIVE && !pMonitor->m_deferInitialCommit && pMonitor->canAttemptDirectScanoutFast();
    const auto presentationMode =
        shouldTear ? Aquamarine::eOutputPresentationMode::AQ_OUTPUT_PRESENTATION_IMMEDIATE : Aquamarine::eOutputPresentationMode::AQ_OUTPUT_PRESENTATION_VSYNC;
    if (pMonitor->m_output->state->state().presentationMode != presentationMode)
        pMonitor->m_output->state->setPresentationMode(presentationMode);

    if (canAttemptDirectScanout) {
        pMonitor->m_colorController->apply();
        if (pMonitor->attemptDirectScanout()) {
            return;
        } else if (!pMonitor->m_lastScanout.expired() || pMonitor->m_directScanoutIsActive)
            pMonitor->handleDSleave();
    }

#ifdef AQUAMARINE_HAS_PLANE_BOXES
    if (pMonitor->m_output && pMonitor->m_output->state && !pMonitor->m_directScanoutIsActive)
        pMonitor->m_output->state->clearPrimaryBox();
#endif

    const auto NOW = Time::steadyNow();

    if (!shouldRenderMonitor(pMonitor) && damageBlinkCleanup == 0)
        return;

    const auto& OUTPUT_STATE     = pMonitor->m_output->state->state();
    const bool  OUTPUT_CAPTURED  = Screenshare::mgr() && Screenshare::mgr()->isOutputBeingCaptured(pMonitor);
    const bool  HAS_ACTIVE_ANIM  = Animation::mgr() && Animation::mgr()->hasActiveAnimationFor(pMonitor, MISSION_ACTIVE);
    const bool  ZOOM_ACTIVE      = pMonitor->m_cursorZoom->value() != 1.F || pMonitor->m_zoomAnimProgress->value() != 1.F || pMonitor->m_zoomController.m_softwareCursorLocked ||
        pMonitor->m_zoomAnimFrameCounter < 5;
    const bool  DPMS_ANIM_ACTIVE = pMonitor->m_dpmsBlackOpacity->value() != 0.F || pMonitor->m_pendingDpmsAnimation;
    const bool  DEBUG_OR_FULL    = *PDEBUGOVERLAY == 1 || *PDAMAGEBLINK || damageBlinkCleanup > 0 || *PVFR == 0 || *PDAMAGETRACKINGMODE == DAMAGE_TRACKING_NONE ||
        *PDAMAGETRACKINGMODE == DAMAGE_TRACKING_MONITOR || (pMonitor->m_solitaryClient && *PSOLDAMAGE);
    const bool  STATE_PENDING    = (pMonitor->m_colorController && pMonitor->m_colorController->hasPendingUpdates()) || preBlurQueued(pMonitor) ||
        (ErrorOverlay::overlay() && ErrorOverlay::overlay()->active()) || ZOOM_ACTIVE || DPMS_ANIM_ACTIVE || DEBUG_OR_FULL || MISSION_ACTIVE
#ifdef AQUAMARINE_HAS_OVERLAY_PLANES
        || pMonitor->hasActiveOverlay()
#endif
        ;

    const SCursorOnlyCommitInput fastPathInput{
        .committedProperties  = OUTPUT_STATE.committed,
        .hasDamage            = pMonitor->m_damage.hasChanged(),
        .forceFullFrames      = pMonitor->m_forceFullFrames,
        .deferInitialCommit   = pMonitor->m_deferInitialCommit,
        .softwareCursorLocked = Pointer::mgr() && (Pointer::mgr()->softwareLockedFor(pMonitor) || Pointer::mgr()->needsSoftwareCursorOn(pMonitor)),
        .shouldTear           = shouldTear,
        .directScanoutActive  = pMonitor->m_directScanoutIsActive || !pMonitor->m_lastScanout.expired(),
        .pendingFrame         = pMonitor->m_pendingFrame,
        .hasActiveAnimation   = HAS_ACTIVE_ANIM,
        .outputCaptured       = OUTPUT_CAPTURED,
        .isMirror             = pMonitor->isMirror(),
        .hasMirrors           = !pMonitor->m_mirrors.empty(),
        .commit               = commit,
        .hasOutputBuffer      = OUTPUT_STATE.buffer != nullptr,
        .pendingPageFlip      = pMonitor->m_output->pendingPageFlip(),
        .drmBackend           = pMonitor->m_output->getBackend() && pMonitor->m_output->getBackend()->type() == Aquamarine::AQ_BACKEND_DRM,
        .needsReconfig        = pMonitor->m_output->state->needsReconfig(),
        .stateUpdatesPending  = STATE_PENDING,
    };

    if (canUseCursorOnlyFastPath(fastPathInput)) {
        if (pMonitor->m_output->commit()) {
            answerNoDamageFrameCallbacks(pMonitor, NOW);
            return;
        }
        LOG(Log::TRACE, "renderMonitor: cursor-only commit failed on {}, falling back to normal render", pMonitor->m_name);
    } else if (canUseDamageLessFastPath(fastPathInput)) {
        pMonitor->m_output->needsFrame = false;
        answerNoDamageFrameCallbacks(pMonitor, NOW);
        return;
    }

    if (!canAttemptDirectScanout)
        pMonitor->noteScanoutFeedbackMiss();

    pMonitor->clearNoDamageFrameTimer();

    Event::bus()->m_events.render.pre.emit(pMonitor);

    if (*PDAMAGETRACKINGMODE == -1) {
        LOG(Log::CRIT, "Damage tracking mode -1 ????");
        return;
    }

    Event::bus()->m_events.render.stage.emit({RENDER_PRE, pMonitor, std::nullopt});

    pMonitor->m_renderingActive = true;
    CScopeGuard renderingGuard([pMonitor] { pMonitor->m_renderingActive = false; });

    // Most frames have no fading-out windows or layers for this monitor.
    if (!Desktop::fadingOutState()->fadeouts().empty())
        Desktop::fadingOutState()->cleanupForMonitor(pMonitor);

    // TODO: this is getting called with extents being 0,0,0,0 should it be?
    // potentially can save on resources.

    TRACY_GPU_ZONE("Render");

    // read after frameTick(), which can change the zoom
    const float ZOOMFACTOR = pMonitor->m_cursorZoom->value();

    auto&       zoomLocked = pMonitor->m_zoomController.m_softwareCursorLocked;
    if (zoomLocked && ZOOMFACTOR == 1.f) {
        Pointer::mgr()->unlockSoftwareForMonitor(pMonitor);
        zoomLocked = false;
    } else if (!zoomLocked && ZOOMFACTOR != 1.f) {
        Pointer::mgr()->lockSoftwareForMonitor(pMonitor);
        zoomLocked = true;
    }

    SRenderOptions renderOptions;
    renderOptions.mouseZoomFactor = Monitor::CMonitorZoomController::zoomFactor(ZOOMFACTOR, pMonitor->m_zoomAnimProgress->value(),
                                                                                pMonitor == State::monitorState()->query().vec(Pointer::mgr()->untransformedPosition()).run());

    if (pMonitor->m_zoomAnimProgress->value() != 1) {
        renderOptions.mouseZoomUseMouse  = false;
        renderOptions.useNearestNeighbor = false;
    }

    // has to go through the damage ring, otherwise older buffers will keep the previous zoom
    if (pMonitor->m_zoomController.shouldDamageEntire(renderOptions.mouseZoomFactor))
        pMonitor->m_damage.damageEntire();

    const bool adaptiveMotion = computeMonitorBlurMotionActive(pMonitor);
    if (pMonitor->m_blurAdaptiveMotion && !adaptiveMotion) {
        if (!pMonitor->m_lastMotionBlurRegion.empty()) {
            pMonitor->m_damage.damage(pMonitor->m_lastMotionBlurRegion);
            pMonitor->m_lastMotionBlurRegion.clear();
        }
    } else if (!adaptiveMotion) {
        pMonitor->m_lastMotionBlurRegion.clear();
    }
    pMonitor->m_blurAdaptiveMotion = adaptiveMotion;

#ifdef AQUAMARINE_HAS_OVERLAY_PLANES
    Monitor::selectOverlayCandidate(*pMonitor);
#endif

    CRegion                                           damage, finalDamage;
    std::optional<Monitor::CDamageRing::CTransaction> damageTransaction;
    if (!beginRender(pMonitor, damage, RENDER_MODE_NORMAL, {}, nullptr, false, renderOptions, &damageTransaction)) {
        LOG(Log::ERR, "renderer: couldn't beginRender()!");
#ifdef AQUAMARINE_HAS_OVERLAY_PLANES
        pMonitor->clearActiveOverlay(false);
#endif
        if (pMonitor->m_deferInitialCommit) {
            pMonitor->m_deferInitialCommit = false;
            pMonitor->m_state.commit();
        }
        return;
    }
    bool              finishing = false;
    const CScopeGuard cleanup([&] {
        if (!finishing) {
#ifdef AQUAMARINE_HAS_OVERLAY_PLANES
            pMonitor->clearActiveOverlay(false);
#endif
            abortRender();
        }
    });

    // if we have no tracking or full tracking, invalidate the entire monitor
    if (*PDAMAGETRACKINGMODE == DAMAGE_TRACKING_NONE || *PDAMAGETRACKINGMODE == DAMAGE_TRACKING_MONITOR || pMonitor->m_forceFullFrames > 0 || damageBlinkCleanup > 0)
        damage = {0, 0, sc<int>(pMonitor->m_transformedSize.x) * 10, sc<int>(pMonitor->m_transformedSize.y) * 10};

    finalDamage = damage;

    auto& ctx                = m_context;
    ctx.m_blurAdaptiveMotion = adaptiveMotion;
    // update damage in renderdata as we modified it
    setDamage(ctx, damage, finalDamage);

    if (pMonitor->m_forceFullFrames > 0) {
        pMonitor->m_forceFullFrames -= 1;
        if (pMonitor->m_forceFullFrames > 10)
            pMonitor->m_forceFullFrames = 0;
    }

    Event::bus()->m_events.render.stage.emit({RENDER_BEGIN, pMonitor, ctx});

    bool renderCursor = true;

    if (!MISSION_ACTIVE && pMonitor->m_solitaryClient && (!finalDamage.empty() || *PSOLDAMAGE)) {
        if (g_pMissionControl)
            g_pMissionControl->clearRenderedFrame(pMonitor);
        renderWindow(ctx, pMonitor->m_solitaryClient.lock(), pMonitor, pMonitor->m_solitaryClient->presentation().renderPresentation(), NOW, false,
                     RENDER_PASS_MAIN /* solitary = no popups */);
    } else if (!finalDamage.empty()) {
        const bool    IS_MIRROR = pMonitor->isMirror();
        CMonitorScene scene(pMonitor);
        scene.draw(ctx, NOW);

        if (IS_MIRROR)
            renderCursor = false;
        else {
            if (pMonitor == Desktop::focusState()->monitor()) {
                Notification::overlay()->draw(ctx, pMonitor);
                ErrorOverlay::overlay()->draw(ctx);
            }

            // for drawing the debug overlay
            if (!State::monitorState()->monitors().empty() && pMonitor == State::monitorState()->monitors().front() && *PDEBUGOVERLAY == 1) {
                renderStartOverlay = std::chrono::steady_clock::now();
                Debug::overlay()->draw(ctx);
                endRenderOverlay = std::chrono::steady_clock::now();
            }

            if (*PDAMAGEBLINK && damageBlinkCleanup == 0) {
                CRectPassElement::SRectData data;
                data.box   = {0, 0, pMonitor->m_transformedSize.x, pMonitor->m_transformedSize.y};
                data.color = CHyprColor(1.0, 0.0, 1.0, 100.0 / 255.0);
                ctx.m_pass.add(makeUnique<CRectPassElement>(data));
                damageBlinkCleanup = 1;
            } else if (*PDAMAGEBLINK) {
                damageBlinkCleanup++;
                if (damageBlinkCleanup > 3)
                    damageBlinkCleanup = 0;
            }
        }
    } else if (!pMonitor->isMirror()) {
        sendFrameEventsToMonitor(pMonitor, NOW);
    }

    renderCursor = renderCursor && Pointer::Cursor::visibility()->shouldRender();

    if (renderCursor) {
        TRACY_GPU_ZONE("RenderCursor");
        Pointer::mgr()->renderSoftwareCursorsFor(ctx, pMonitor->m_self.lock(), NOW, ctx.m_data.damage);
    }

    if (pMonitor->m_dpmsBlackOpacity->value() != 0.F) {
        // render the DPMS black if we are animating
        CRectPassElement::SRectData data;
        data.box   = {0, 0, pMonitor->m_transformedSize.x, pMonitor->m_transformedSize.y};
        data.color = Colors::BLACK.modifyA(pMonitor->m_dpmsBlackOpacity->value());
        ctx.m_pass.add(makeUnique<CRectPassElement>(data));
    }

    Event::bus()->m_events.render.stage.emit({RENDER_LAST_MOMENT, pMonitor, ctx});

    finishing               = true;
    const auto renderResult = endRender();

    TRACY_GPU_COLLECT;

    CRegion    frameDamage{renderResult.finalDamage};

    const auto TRANSFORM = Math::invertTransform(pMonitor->m_transform);
    frameDamage.transform(Math::wlTransformToHyprutils(TRANSFORM), pMonitor->m_transformedSize.x, pMonitor->m_transformedSize.y);

    if (*PDAMAGETRACKINGMODE == DAMAGE_TRACKING_NONE || *PDAMAGETRACKINGMODE == DAMAGE_TRACKING_MONITOR)
        frameDamage.add(0, 0, sc<int>(pMonitor->m_transformedSize.x), sc<int>(pMonitor->m_transformedSize.y));

    if (*PDAMAGEBLINK)
        frameDamage.add(damage);

    Event::bus()->m_events.render.stage.emit({RENDER_POST, pMonitor, std::nullopt});

    pMonitor->m_output->state->addDamage(frameDamage);
    if (damageTransaction) {
        // Record only newly expanded damage (e.g. uncached blur expansion) beyond the
        // buffer-age input damage; never feed previous-frame age damage back into m_current.
        CRegion extraDamage = renderResult.finalDamage.copy().subtract(damage);
        if (!extraDamage.empty())
            damageTransaction->addDamage(extraDamage);
    }
    bool submitted = true;
    if (commit)
        submitted = commitPendingAndDoExplicitSync(pMonitor, std::move(damageTransaction), renderResult.finalDamage);
    else {
        if (damageTransaction)
            damageTransaction->commit();
        pMonitor->m_commitCoordinator->stageRenderedDamage(renderResult.finalDamage, pMonitor->needsACopyFB());
    }

    if (shouldTear && submitted)
        pMonitor->m_tearingState.busy = true;

    if (*PDAMAGEBLINK || *PVFR == 0 || pMonitor->m_pendingFrame || (Animation::mgr() && Animation::mgr()->hasActiveAnimationFor(pMonitor, MISSION_ACTIVE)))
        pMonitor->scheduleFrame(Aquamarine::IOutput::AQ_SCHEDULE_RENDER_MONITOR);

    pMonitor->m_pendingFrame = false;

    if (*PDEBUGOVERLAY == 1) {
        const float durationUs = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - renderStart).count() / 1000.f;
        Debug::overlay()->renderData(pMonitor, durationUs);

        if (pMonitor == State::monitorState()->monitors().front()) {
            const float noOverlayUs = durationUs - std::chrono::duration_cast<std::chrono::nanoseconds>(endRenderOverlay - renderStartOverlay).count() / 1000.f;
            Debug::overlay()->renderDataNoOverlay(pMonitor, noOverlayUs);
        } else
            Debug::overlay()->renderDataNoOverlay(pMonitor, durationUs);
    }
}

bool IHyprRenderer::commitPendingAndDoExplicitSync(PHLMONITOR pMonitor, std::optional<Monitor::CDamageRing::CTransaction> damage, const CRegion& renderedDamage) {
    pMonitor->m_colorController->apply();

    const auto                                staged = renderedDamage.empty() ? pMonitor->m_commitCoordinator->takeStagedRender() : std::nullopt;

    Monitor::COutputCommitCoordinator::SFrame frame{
        .kind              = Monitor::COutputCommitCoordinator::FRAME_COMPOSED,
        .damage            = std::move(damage),
        .renderedDamage    = staged ? staged->damage : renderedDamage,
#ifdef AQUAMARINE_HAS_OVERLAY_PLANES
        .overlayBuffer     = pMonitor->takePendingOverlayBuffer(),
#endif
        .rollbackSwapchain = true,
        .tearing           = pMonitor->m_output->state->state().presentationMode == Aquamarine::AQ_OUTPUT_PRESENTATION_IMMEDIATE,
        .vrr               = pMonitor->m_vrrActive,
        .copyFBPrepared    = staged ? staged->copyFBPrepared : pMonitor->needsACopyFB(),
    };

    const auto result = pMonitor->m_commitCoordinator->submit(std::move(frame));
    const bool ok     = result != Monitor::COutputCommitCoordinator::SUBMIT_FAILED;
    if (!ok)
        LOG(Log::TRACE, "Monitor state commit failed");

    return ok;
}

void IHyprRenderer::renderDragIcon(CRenderContext& ctx, PHLMONITOR pMonitor, const Time::steady_tp& time) {
    PROTO::data->renderDND(ctx, pMonitor, time);
}

SP<ITexture> IHyprRenderer::screencopyDeniedTexture() const {
    return m_screencopyDeniedTexture;
}

uint IHyprRenderer::failedAssetsCount() const {
    return m_failedAssetsNo;
}

void IHyprRenderer::requestScreenShaderReload() {
    m_reloadScreenShader = true;
}

bool IHyprRenderer::consumeScreenShaderReload() {
    return std::exchange(m_reloadScreenShader, false);
}

static int handleCrashLoop(void* data) {

    Notification::overlay()->addNotification(std::format("Hyprland will crash in {}s.", 10 - sc<int>(Render::renderer()->m_crashingDistort * 2.f)), CHyprColor(0), 5000, ICON_INFO);

    Render::renderer()->m_crashingDistort += 0.5f;

    if (Render::renderer()->m_crashingDistort >= 5.5f)
        raise(SIGABRT);

    wl_event_source_timer_update(Render::renderer()->m_crashingLoop, 1000);

    return 1;
}

void IHyprRenderer::initiateManualCrash() {
    Notification::overlay()->addNotification("Manual crash initiated. Farewell...", CHyprColor(0), 5000, ICON_INFO);

    m_crashingLoop = wl_event_loop_add_timer(Core::compositor()->m_wlEventLoop, handleCrashLoop, nullptr);
    wl_event_source_timer_update(m_crashingLoop, 1000);

    m_crashingInProgress = true;
    m_crashingDistort    = 0.5;

    m_globalTimer.reset();

    **rc<Config::INTEGER* const*>(Config::mgr()->getConfigValue("debug:damage_tracking").dataptr) = 0;
}

SP<IRenderbuffer> IHyprRenderer::getOrCreateRenderbuffer(SP<Aquamarine::IBuffer> buffer, uint32_t fmt) {
    auto it = std::ranges::find_if(m_renderbuffers, [&](const auto& other) { return other->m_hlBuffer == buffer; });

    if (it != m_renderbuffers.end())
        return *it;

    auto buf = getOrCreateRenderbufferInternal(buffer, fmt);

    if (!buf->good())
        return nullptr;

    m_renderbuffers.emplace_back(buf);
    return buf;
}

bool IHyprRenderer::beginFullFakeRender(PHLMONITOR pMonitor, CRegion& damage, SP<IFramebuffer> fb) {
    return beginRender(pMonitor, damage, RENDER_MODE_FULL_FAKE, nullptr, fb, true);
}

bool IHyprRenderer::beginRenderToBuffer(PHLMONITOR pMonitor, CRegion& damage, SP<IHLBuffer> buffer, bool simple) {
    return beginRender(pMonitor, damage, RENDER_MODE_TO_BUFFER, buffer, nullptr, simple);
}

void IHyprRenderer::onRenderbufferDestroy(IRenderbuffer* rb) {
    std::erase_if(m_renderbuffers, [&](const auto& rbo) { return rbo.get() == rb; });
}

bool IHyprRenderer::isNvidia() {
    return m_nvidia;
}

bool IHyprRenderer::isIntel() {
    return m_intel;
}

bool IHyprRenderer::isSoftware() {
    return m_software;
}

bool IHyprRenderer::isMgpu() {
    return m_mgpu;
}

void IHyprRenderer::addWindowToRenderUnfocused(PHLWINDOW window) {
    static auto PFPS = CConfigValue<Config::INTEGER>("misc:render_unfocused_fps");

    if (*PFPS <= 0)
        return;

    if (std::ranges::find(m_renderUnfocused, window) != m_renderUnfocused.end())
        return;

    m_renderUnfocused.emplace_back(window);

    if (!m_renderUnfocusedTimer->armed())
        m_renderUnfocusedTimer->updateTimeout(std::chrono::milliseconds(1000 / *PFPS));
}

NColorManagement::PImageDescription IHyprRenderer::workBufferImageDescription(const CRenderContext& ctx) {
    if (ctx.sceneResources() && ctx.sceneResources()->bufferDescription())
        return ctx.sceneResources()->bufferDescription()->imageDescription;

    if (!ctx.m_data.pMonitor)
        return LINEAR_IMAGE_DESCRIPTION;

    return ctx.m_data.pMonitor->workBufferImageDescription();
}

// color, target description, SDR min and max luminance, saturation, brightness
using ColorConversionKey = std::tuple<float, float, float, float, uint64_t, float, int, float, float>;

struct SColorConversionKeyHash {
    size_t operator()(const ColorConversionKey& key) const {
        size_t hash = 0;

        // fold each tuple element to a order sensitive hash the constant is
        // the 64-bit golden-ratio value used to
        // distribute bits and reduce collisions between adjacent fields.
        const auto hashCombine = [&hash](const auto& value) { hash ^= std::hash<std::decay_t<decltype(value)>>{}(value) + 0x9e3779b97f4a7c15ULL + (hash << 6) + (hash >> 2); };

        std::apply([&hashCombine](const auto&... values) { (hashCombine(values), ...); }, key);

        return hash;
    }
};

constexpr const size_t MAX_COLOR_CONVERSION_CACHE_SIZE = 4096;

static auto            colorConversionCache = []() {
    std::unordered_map<ColorConversionKey, CHyprColor, SColorConversionKeyHash> cache;
    cache.reserve(MAX_COLOR_CONVERSION_CACHE_SIZE);
    return cache;
}();

//
CHyprColor IHyprRenderer::getConvertedColor(CRenderContext& ctx, const CHyprColor& color) {
    const auto DESCR = ctx.m_data.currentFB ? ctx.m_data.currentFB->imageDescription() : workBufferImageDescription(ctx);

    if (!DESCR) {
        LOG(Log::ERR, "getConvertedColor: failed to get image description");
        return color;
    }

    if (colorConversionCache.size() >= MAX_COLOR_CONVERSION_CACHE_SIZE)
        colorConversionCache.clear();

    const auto               PMONITOR        = ctx.m_data.pMonitor;
    const float              SDRMINLUMINANCE = PMONITOR ? PMONITOR->m_sdrMinLuminance : -1.F;
    const int                SDRMAXLUMINANCE = PMONITOR ? PMONITOR->m_sdrMaxLuminance : -1;
    const ColorConversionKey key             = {
        color.r, color.g, color.b, color.a, DESCR->id(), SDRMINLUMINANCE, SDRMAXLUMINANCE, PMONITOR ? PMONITOR->m_sdrSaturation : 1.F, PMONITOR ? PMONITOR->m_sdrBrightness : 1.F,
    };

    if (const auto IT = colorConversionCache.find(key); IT != colorConversionCache.end())
        return IT->second;

    const auto settings  = getCMSettings(ctx, DEFAULT_SRGB_IMAGE_DESCRIPTION, DESCR, nullptr, true, SDRMINLUMINANCE, SDRMAXLUMINANCE);
    const auto converted = convertColor(color, DEFAULT_SRGB_IMAGE_DESCRIPTION, DESCR, settings);
    colorConversionCache.emplace(key, converted);

    return converted;
}
