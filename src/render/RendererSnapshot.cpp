#include "Renderer.hpp"
#include "RendererInternal.hpp"
#include "../Compositor.hpp"
#include "../helpers/math/Math.hpp"
#include <algorithm>
#include <aquamarine/backend/DRM.hpp>
#include <aquamarine/output/Output.hpp>
#include <cerrno>
#include <cmath>
#include <cstring>
#include <drm_mode.h>
#include "../config/ConfigValue.hpp"
#include "../config/ConfigManager.hpp"
#include "../screenshare/ScreenshareManager.hpp"
#include "../desktop/view/window/Window.hpp"
#include "../desktop/view/window/WindowEffectsController.hpp"
#include "../desktop/view/window/WindowPresentation.hpp"
#include "../desktop/view/LayerSurface.hpp"
#include "../desktop/state/FadingOutState.hpp"
#include "../protocols/LayerShell.hpp"
#include "../protocols/core/Compositor.hpp"
#include "../layout/algorithm/Algorithm.hpp"
#include "../layout/algorithm/FloatingAlgorithm.hpp"
#include "../layout/space/Space.hpp"
#include "../desktop/DesktopTypes.hpp"
#include "../output/Monitor.hpp"
#include "macros.hpp"
#include "pass/TexPassElement.hpp"
#include "pass/ClearPassElement.hpp"
#include "pass/RectPassElement.hpp"
#include "pass/RendererHintsPassElement.hpp"
#include "pass/SurfacePassElement.hpp"
#include "scene/SceneSelection.hpp"
#include "SceneResources.hpp"
#include "../debug/log/Logger.hpp"
#include "../protocols/ColorManagement.hpp"
#include "ElementRenderer.hpp"
#include "Framebuffer.hpp"
#include "gl/GLFramebuffer.hpp"
#include "OpenGL.hpp"
#include "Texture.hpp"
#include "../protocols/types/SurfaceState.hpp"
#include "types.hpp"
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

static DRMFormat snapshotFormat(PHLMONITOR monitor) {
    return monitor->useFP16() ? DRM_FORMAT_ABGR16161616F : DRM_FORMAT_ABGR8888;
}

SWindowSnapshotGeometry Render::computeWindowSnapshotGeometry(const CBox& windowBoxMonitorLocal, const Vector2D& monitorLogicalSize, const Vector2D& monitorPixelSize,
                                                              double monitorScale, bool allowDownscale) {
    const double scale = monitorScale > 0.0 ? monitorScale : 1.0;
    const int    monW  = std::max(1, sc<int>(std::round(monitorPixelSize.x)));
    const int    monH  = std::max(1, sc<int>(std::round(monitorPixelSize.y)));

    auto         fullMonitor = [&]() -> SWindowSnapshotGeometry {
        const bool     downscale = allowDownscale && std::max(monW, monH) > 2560;
        const float    snapScale = downscale ? 0.5F : 1.F;
        const Vector2D fbSize = downscale ? Vector2D{std::max(1.0, std::round(monW * 0.5)), std::max(1.0, std::round(monH * 0.5))} : Vector2D{sc<double>(monW), sc<double>(monH)};
        return {
            .pixelBox   = {0.0, 0.0, sc<double>(monW), sc<double>(monH)},
            .logicalBox = {0.0, 0.0, monitorLogicalSize.x > 0.0 ? monitorLogicalSize.x : (monW / scale), monitorLogicalSize.y > 0.0 ? monitorLogicalSize.y : (monH / scale)},
            .fbSize     = fbSize,
            .snapScale  = snapScale,
            .tight      = false,
        };
    };

    if (windowBoxMonitorLocal.w <= 0.0 || windowBoxMonitorLocal.h <= 0.0)
        return fullMonitor();

    const CBox expanded = windowBoxMonitorLocal.copy().expand(4.0);
    const int  px0      = std::clamp(sc<int>(std::floor(expanded.x * scale)), 0, monW);
    const int  py0      = std::clamp(sc<int>(std::floor(expanded.y * scale)), 0, monH);
    const int  px1      = std::clamp(sc<int>(std::ceil((expanded.x + expanded.w) * scale)), 0, monW);
    const int  py1      = std::clamp(sc<int>(std::ceil((expanded.y + expanded.h) * scale)), 0, monH);

    if (px1 <= px0 || py1 <= py0)
        return fullMonitor();

    const int  pw    = px1 - px0;
    const int  ph    = py1 - py0;
    const bool tight = !(px0 == 0 && py0 == 0 && pw == monW && ph == monH);
    if (!tight)
        return fullMonitor();

    const bool     downscale = allowDownscale && std::max(pw, ph) > 2560;
    const float    snapScale = downscale ? 0.5F : 1.F;
    const Vector2D fbSize    = downscale ? Vector2D{std::max(1.0, std::round(pw * 0.5)), std::max(1.0, std::round(ph * 0.5))} : Vector2D{sc<double>(pw), sc<double>(ph)};

    return {
        .pixelBox   = {sc<double>(px0), sc<double>(py0), sc<double>(pw), sc<double>(ph)},
        .logicalBox = {sc<double>(px0) / scale, sc<double>(py0) / scale, sc<double>(pw) / scale, sc<double>(ph) / scale},
        .fbSize     = fbSize,
        .snapScale  = snapScale,
        .tight      = true,
    };
}

SP<IFramebuffer> IHyprRenderer::acquireSnapshotFB(const Vector2D& size, DRMFormat fmt, const char* name, bool usePool) {
    if (usePool) {
        for (auto& pooled : m_snapshotFBPool) {
            if (pooled && pooled.strongRef() == 1 && pooled->isAllocated() && pooled->m_size == size && pooled->m_drmFormat == fmt) {
                if (const auto tex = pooled->getTexture(); tex && tex->minFilter != GL_LINEAR) {
                    tex->bind();
                    tex->setTexParameter(GL_TEXTURE_MAX_LEVEL, 1000);
                    tex->minFilter = GL_LINEAR;
                }
                pooled->m_snapshotLogicalBox.reset();
                return pooled;
            }
        }
    }
    auto fb = createFB(name);
    if (!fb->alloc(size.x, size.y, fmt))
        return nullptr;
    fb->m_snapshotLogicalBox.reset();
    if (usePool) {
        std::erase_if(m_snapshotFBPool, [](const auto& e) { return !e; });
        while (m_snapshotFBPool.size() >= 6) {
            auto it = std::ranges::find_if(m_snapshotFBPool, [&](const auto& e) { return e.strongRef() == 1 && (e->m_size != size || e->m_drmFormat != fmt); });
            if (it == m_snapshotFBPool.end())
                break;
            m_snapshotFBPool.erase(it);
        }
        if (m_snapshotFBPool.size() < 6)
            m_snapshotFBPool.push_back(fb);
    }
    return fb;
}

SP<IFramebuffer> IHyprRenderer::makeSnapshotFB(PHLWINDOW pWindow) {
    return makeSnapshotFB(pWindow, eSceneMode::MONITOR, true);
}

static bool windowNeedsSnapshotBlur(const PHLWINDOW& pWindow, const Render::SWindowRenderPresentation& presentation) {
    if (!pWindow || !pWindow->wlSurface() || !pWindow->wlSurface()->resource())
        return false;
    if (pWindow->shouldBlur(presentation))
        return true;

    static auto PBLUR = CConfigValue<Config::BOOL>("decoration:blur:enabled");
    if (!*PBLUR || pWindow->m_ruleApplicator->noBlur().valueOrDefault() || pWindow->m_ruleApplicator->RGBX().valueOrDefault())
        return false;

    bool hasSubsurfaceBackdrop = false;
    pWindow->wlSurface()->resource()->breadthfirst(
        [&](SP<CWLSurfaceResource> s, const Vector2D&, void*) {
            if (hasSubsurfaceBackdrop || !s || s == pWindow->wlSurface()->resource())
                return;
            const auto hlSurf = Desktop::View::CWLSurface::fromResource(s);
            if (!hlSurf || !hlSurf->m_backdrop.active || hlSurf->m_backdrop.disabled)
                return;
            if (hlSurf->m_backdrop.mode == Render::eBlurMode::BLUR_MODE_SHAPES && hlSurf->m_backdrop.shapes.empty())
                return;
            hasSubsurfaceBackdrop = true;
        },
        nullptr);
    return hasSubsurfaceBackdrop;
}

SP<IFramebuffer> IHyprRenderer::makeSnapshotFB(PHLWINDOW pWindow, eSceneMode mode, bool withDecorations) {
    if (m_context.active())
        return nullptr;

    const bool WORKSPACE = mode != eSceneMode::MONITOR;
    if (WORKSPACE && (!Screenshare::mgr() || !Screenshare::mgr()->needsWorkspaceCaptureSnapshot(pWindow)))
        return nullptr;

    // we trust the window is valid.
    const auto PMONITOR = pWindow->presentation().monitor();

    if (!PMONITOR || !PMONITOR->m_output || PMONITOR->m_pixelSize.x <= 0 || PMONITOR->m_pixelSize.y <= 0)
        return nullptr;

    if (!WORKSPACE && !(pWindow)->presentation().visible())
        return nullptr; // ignore, window is not being rendered

    LOG(Log::DEBUG, "renderer: making a snapshot of {:x}", rc<uintptr_t>(pWindow.get()));

    const auto      PRESENTATION = resolveWindowSnapshotPresentation(pWindow->presentation().renderPresentation(mode));
    const auto      NOW          = Time::steadyNow();
    const bool      WANT_BLUR    = withDecorations && !WORKSPACE && windowNeedsSnapshotBlur(pWindow, PRESENTATION);

    const CBox      RAW_WIN_LOCAL = pWindow->effects()
                                        .transformBoxForDamage(pWindow->getFullWindowBoundingBox().translate(PRESENTATION.floatingOffset + PRESENTATION.workspaceOffset))
                                        .translate(-PMONITOR->m_position);
    const auto      SNAP_GEOM     = computeWindowSnapshotGeometry(RAW_WIN_LOCAL, PMONITOR->m_size, PMONITOR->m_transformedSize, PMONITOR->m_scale, !WORKSPACE && !WANT_BLUR);

    const DRMFormat fmt     = WORKSPACE ? DRM_FORMAT_ARGB8888 : snapshotFormat(PMONITOR);
    const auto      imgDesc = WORKSPACE ? DEFAULT_SRGB_IMAGE_DESCRIPTION : PMONITOR->workBufferImageDescription();

    // Blurred snapshots render at 1:1 monitor coordinates so blurUV/blurShapes align with backdropFB,
    // then blit only the tight window rectangle into a compact framebuffer.
    const bool       BLUR_TIGHT_BLIT = WANT_BLUR && SNAP_GEOM.tight && glBackend() != nullptr;
    SP<IFramebuffer> renderTarget;
    SP<IFramebuffer> PFRAMEBUFFER;
    if (BLUR_TIGHT_BLIT) {
        renderTarget = PMONITOR->resources()->getUnusedWorkBuffer(fmt, imgDesc);
    }
    const bool USE_BLUR_BLIT = BLUR_TIGHT_BLIT && renderTarget != nullptr;

    if (!USE_BLUR_BLIT) {
        const Vector2D allocSize = WANT_BLUR ? PMONITOR->m_transformedSize : SNAP_GEOM.fbSize;
        PFRAMEBUFFER             = acquireSnapshotFB(allocSize, fmt, WORKSPACE ? "workspace window snapshot" : "window snapshot", !WORKSPACE);
        if (!PFRAMEBUFFER)
            return nullptr;
        PFRAMEBUFFER->setImageDescription(imgDesc);
        renderTarget = PFRAMEBUFFER;
    }

    const bool USE_DIRECT_TIGHT = !WANT_BLUR && (SNAP_GEOM.tight || SNAP_GEOM.snapScale != 1.F);
    CRegion    fakeDamage       = USE_BLUR_BLIT ? CRegion{SNAP_GEOM.pixelBox} :
                                                  (WANT_BLUR ? CRegion{0, 0, sc<int>(PMONITOR->m_transformedSize.x), sc<int>(PMONITOR->m_transformedSize.y)} :
                                                               CRegion{0, 0, sc<int>(SNAP_GEOM.fbSize.x), sc<int>(SNAP_GEOM.fbSize.y)});

    // Bake the backdrop behind blurred windows into a scratch buffer so translucent/frosted
    // regions stay blurred instead of turning clear during minimize/restore snapshots.
    SP<IFramebuffer> backdropFB;
    if (WANT_BLUR) {
        CRegion backdropDamage{SNAP_GEOM.pixelBox};
        expandBlurDamage(backdropDamage, 1.5F);
        backdropDamage.expand(16.F);
        backdropDamage.intersect(CBox{{}, PMONITOR->m_transformedSize});

        if (!backdropDamage.empty()) {
            backdropFB = PMONITOR->resources()->getUnusedWorkBuffer();
            if (backdropFB && beginRender(PMONITOR, backdropDamage, RENDER_MODE_FULL_FAKE, nullptr, backdropFB, true)) {
                bool              backdropFinishing = false;
                const CScopeGuard backdropCleanup([&] {
                    if (!backdropFinishing) {
                        abortRender();
                        backdropFB.reset();
                    }
                });

                m_context.m_blockSurfaceFeedback = true;
                draw(m_context, CClearPassElement::SClearData{CHyprColor(0, 0, 0, 1)});
                startRenderPass(m_context);

                renderMonitorBackground(m_context, PMONITOR, NOW, nullptr, eSceneMode::MONITOR);
                for (auto const& ls : PMONITOR->m_layerSurfaceLayers[ZWLR_LAYER_SHELL_V1_LAYER_BOTTOM])
                    renderLayer(m_context, ls.lock(), PMONITOR, NOW);

                if (const auto PWORKSPACE = pWindow->presentation().workspace()) {
                    const bool SPECIAL     = PWORKSPACE->type() == Workspace::eWorkspaceType::SPECIAL;
                    auto       renderBelow = [&](const PHLWINDOW& w, eRenderPassMode passMode) {
                        if (!w || w == pWindow || w->isHidden() || !w->mapped())
                            return;
                        if (!shouldRenderWindowInScene(w, PMONITOR, PWORKSPACE, eSceneMode::MONITOR))
                            return;
                        const auto WWS            = w->presentation().workspace();
                        const bool IGNORE_SPECIAL = w->presentation().movingFromMonitor() && (WWS && !WWS->visible());
                        if (!IGNORE_SPECIAL && SPECIAL != w->presentation().onSpecialWorkspace())
                            return;
                        if (w->isFloating() && ((w->m_state & WINDOW_STATE_PINNED) || (SPECIAL && w->presentation().monitor() != PWORKSPACE->m_monitor)))
                            return;
                        renderWindow(m_context, w, PMONITOR, w->presentation().renderPresentation(eSceneMode::MONITOR), NOW, true, passMode);
                    };

                    const auto& allWindows = Desktop::windowState()->windows();
                    if (Desktop::CWindowState::tiledAboveFloating(allWindows, PWORKSPACE)) {
                        for (auto const& w : allWindows) {
                            if (w == pWindow)
                                break;
                            renderBelow(w, RENDER_PASS_ALL);
                        }
                    } else if (pWindow->isFloating()) {
                        for (auto const& w : allWindows) {
                            if (!w->isFloating())
                                renderBelow(w, RENDER_PASS_ALL);
                        }
                        for (auto const& w : allWindows) {
                            if (w == pWindow)
                                break;
                            if (w->isFloating())
                                renderBelow(w, RENDER_PASS_ALL);
                        }
                    } else {
                        for (auto const& w : allWindows) {
                            if (w == pWindow)
                                break;
                            if (!w->isFloating())
                                renderBelow(w, RENDER_PASS_MAIN);
                        }
                    }
                }

                backdropFinishing = true;
                endRender();
            } else {
                backdropFB.reset();
            }
        }
    }

    SRenderOptions options;
    if (WORKSPACE)
        options.sceneResources = makeShared<CSceneResources>(createFB("workspace snapshot blur"),
                                                             SSceneBufferDescription{.format = DRM_FORMAT_ARGB8888, .imageDescription = DEFAULT_SRGB_IMAGE_DESCRIPTION});

    if (!beginRender(PMONITOR, fakeDamage, RENDER_MODE_FULL_FAKE, nullptr, renderTarget, true, options))
        return nullptr;
    bool              finishing = false;
    const CScopeGuard cleanup([&] {
        if (!finishing)
            abortRender();
    });

    m_context.m_renderingSnapshot    = true;
    m_context.m_renderingCapture     = WORKSPACE;
    m_context.m_blockSurfaceFeedback = WORKSPACE;
    if (backdropFB)
        m_context.m_backdropCaptures.emplace_back(CRenderContext::SBackdropCapture{.scope = nullptr, .framebuffer = backdropFB});
    if (USE_DIRECT_TIGHT)
        m_context.m_data.noSimplify = true;

    draw(m_context, CClearPassElement::SClearData{CHyprColor(0, 0, 0, 0)});
    startRenderPass(m_context);

    if (USE_DIRECT_TIGHT) {
        SRenderModifData snapModif;
        if (SNAP_GEOM.pixelBox.x != 0.0 || SNAP_GEOM.pixelBox.y != 0.0)
            snapModif.modifs.emplace_back(SRenderModifData::RMOD_TYPE_TRANSLATE, Vector2D{-SNAP_GEOM.pixelBox.x, -SNAP_GEOM.pixelBox.y});
        if (SNAP_GEOM.snapScale != 1.F)
            snapModif.modifs.emplace_back(SRenderModifData::RMOD_TYPE_SCALE, SNAP_GEOM.snapScale);
        currentPass(m_context).add(makeUnique<CRendererHintsPassElement>(CRendererHintsPassElement::SData{snapModif}));
    }

    LOG(Log::DEBUG, "renderer: cleared a snapshot of {:x}", rc<uintptr_t>(pWindow.get()));

    renderWindow(m_context, pWindow, PMONITOR, PRESENTATION, NOW, withDecorations && !pWindow->backend().traits().suggestsNoBorder,
                 withDecorations ? RENDER_PASS_ALL : RENDER_PASS_MAIN);

    if (USE_DIRECT_TIGHT)
        currentPass(m_context).add(makeUnique<CRendererHintsPassElement>(CRendererHintsPassElement::SData{SRenderModifData{}}));

    LOG(Log::DEBUG, "renderer: rendered a snapshot of {:x}", rc<uintptr_t>(pWindow.get()));

    finishing = true;
    endRender();

    if (USE_BLUR_BLIT) {
        PFRAMEBUFFER = acquireSnapshotFB(SNAP_GEOM.fbSize, fmt, "window snapshot", true);
        if (!PFRAMEBUFFER)
            return nullptr;
        PFRAMEBUFFER->setImageDescription(imgDesc);

        const auto backend = glBackend();
        const auto srcGL   = dynamicPointerCast<Render::GL::CGLFramebuffer>(renderTarget);
        const auto dstGL   = dynamicPointerCast<Render::GL::CGLFramebuffer>(PFRAMEBUFFER);
        if (backend && srcGL && dstGL && srcGL->getFBID() != 0 && dstGL->getFBID() != 0) {
            Render::GL::CFramebufferBindingGuard fbGuard{backend};
            backend->disableScissor();
            backend->bindFramebuffer(GL_READ_FRAMEBUFFER, srcGL->getFBID());
            backend->bindFramebuffer(GL_DRAW_FRAMEBUFFER, dstGL->getFBID());
            dstGL->clearAfterInvalidation();
            const GLint sx0 = sc<GLint>(SNAP_GEOM.pixelBox.x);
            const GLint sy0 = sc<GLint>(SNAP_GEOM.pixelBox.y);
            const GLint sw  = sc<GLint>(SNAP_GEOM.pixelBox.w);
            const GLint sh  = sc<GLint>(SNAP_GEOM.pixelBox.h);
            glBlitFramebuffer(sx0, sy0, sx0 + sw, sy0 + sh, 0, 0, sw, sh, GL_COLOR_BUFFER_BIT, GL_NEAREST);
            PFRAMEBUFFER->m_snapshotLogicalBox = SNAP_GEOM.logicalBox;
        } else {
            return nullptr;
        }

        if (srcGL && srcGL->isAllocated()) {
            Render::GL::CFramebufferBindingGuard fbGuard{backend};
            srcGL->bind();
            srcGL->invalidate({GL_COLOR_ATTACHMENT0});
        }
    } else if (SNAP_GEOM.tight && !WANT_BLUR) {
        PFRAMEBUFFER->m_snapshotLogicalBox = SNAP_GEOM.logicalBox;
    } else {
        PFRAMEBUFFER->m_snapshotLogicalBox.reset();
    }

    if (const auto GL_BACKDROP = dynamicPointerCast<Render::GL::CGLFramebuffer>(backdropFB); GL_BACKDROP && GL_BACKDROP->isAllocated()) {
        Render::GL::CFramebufferBindingGuard fbGuard{glBackend()};
        GL_BACKDROP->bind();
        GL_BACKDROP->invalidate({GL_COLOR_ATTACHMENT0});
    }

    LOG(Log::DEBUG, "renderer: made a snapshot of {:x}", rc<uintptr_t>(pWindow.get()));

    return PFRAMEBUFFER;
}

SP<IFramebuffer> IHyprRenderer::makeSnapshotFB(PHLLS pLayer) {
    if (m_context.active())
        return nullptr;

    // we trust the window is valid.
    const auto PMONITOR = pLayer->m_monitor.lock();

    if (!PMONITOR || !PMONITOR->m_output || PMONITOR->m_pixelSize.x <= 0 || PMONITOR->m_pixelSize.y <= 0)
        return nullptr;

    LOG(Log::DEBUG, "renderer: making a snapshot of layer {:x}", rc<uintptr_t>(pLayer.get()));

    // we need to "damage" the entire monitor
    // so that we render the entire window
    // this is temporary, doesn't mess with the actual damage
    CRegion    fakeDamage{0, 0, sc<int>(PMONITOR->m_transformedSize.x), sc<int>(PMONITOR->m_transformedSize.y)};

    const auto PFRAMEBUFFER = acquireSnapshotFB(PMONITOR->m_transformedSize, snapshotFormat(PMONITOR), "layer snapshot", true);
    if (!PFRAMEBUFFER)
        return nullptr;
    PFRAMEBUFFER->setImageDescription(PMONITOR->workBufferImageDescription());

    if (!beginFullFakeRender(PMONITOR, fakeDamage, PFRAMEBUFFER))
        return nullptr;
    bool              finishing = false;
    const CScopeGuard cleanup([&] {
        if (!finishing)
            abortRender();
    });

    m_context.m_renderingSnapshot = true;

    draw(m_context, CClearPassElement::SClearData{CHyprColor(0, 0, 0, 0)});
    startRenderPass(m_context);

    LOG(Log::DEBUG, "renderer: cleared a snapshot of layer {:x}", rc<uintptr_t>(pLayer.get()));

    // draw the layer
    renderLayer(m_context, pLayer, PMONITOR, Time::steadyNow());

    LOG(Log::DEBUG, "renderer: rendered a snapshot of layer {:x}", rc<uintptr_t>(pLayer.get()));

    finishing = true;
    endRender();

    LOG(Log::DEBUG, "renderer: made a snapshot of layer {:x}", rc<uintptr_t>(pLayer.get()));

    return PFRAMEBUFFER;
}

SP<IFramebuffer> IHyprRenderer::makeSnapshotFB(WP<Desktop::View::CPopup> popup) {
    return makeSnapshotFB(popup, eSceneMode::MONITOR);
}

SP<IFramebuffer> IHyprRenderer::makeSnapshotFB(WP<Desktop::View::CPopup> popup, eSceneMode mode) {
    if (m_context.active())
        return nullptr;

    const bool WORKSPACE = mode != eSceneMode::MONITOR;
    const auto WINDOW    = popup->windowOwner();
    if (WORKSPACE && (!Screenshare::mgr() || !Screenshare::mgr()->needsWorkspaceCaptureSnapshot(WINDOW) || !Render::Detail::shouldRenderPopup(popup, true)))
        return nullptr;

    // we trust the window is valid.
    const auto PMONITOR = WINDOW ? WINDOW->presentation().monitor() : popup->getMonitor();

    if (!PMONITOR || !PMONITOR->m_output || PMONITOR->m_pixelSize.x <= 0 || PMONITOR->m_pixelSize.y <= 0)
        return nullptr;

    if (!WORKSPACE && (!popup->mapped() || !Render::Detail::popupInputAllowsRendering(popup) || !popup->alphaNonZero()))
        return nullptr;

    LOG(Log::DEBUG, "renderer: making a snapshot of {:x}", rc<uintptr_t>(popup.get()));

    CRegion    fakeDamage{0, 0, PMONITOR->m_transformedSize.x, PMONITOR->m_transformedSize.y};

    const auto PFRAMEBUFFER = acquireSnapshotFB(PMONITOR->m_transformedSize, WORKSPACE ? DRM_FORMAT_ARGB8888 : snapshotFormat(PMONITOR),
                                                WORKSPACE ? "workspace popup snapshot" : "popup snapshot", !WORKSPACE);
    if (!PFRAMEBUFFER)
        return nullptr;
    PFRAMEBUFFER->setImageDescription(WORKSPACE ? DEFAULT_SRGB_IMAGE_DESCRIPTION : PMONITOR->workBufferImageDescription());

    SRenderOptions options;
    if (WORKSPACE)
        options.sceneResources = makeShared<CSceneResources>(createFB("workspace snapshot blur"),
                                                             SSceneBufferDescription{.format = DRM_FORMAT_ARGB8888, .imageDescription = DEFAULT_SRGB_IMAGE_DESCRIPTION});

    if (!beginRender(PMONITOR, fakeDamage, RENDER_MODE_FULL_FAKE, nullptr, PFRAMEBUFFER, true, options))
        return nullptr;
    bool              finishing = false;
    const CScopeGuard cleanup([&] {
        if (!finishing)
            abortRender();
    });

    m_context.m_renderingSnapshot    = true;
    m_context.m_renderingCapture     = WORKSPACE;
    m_context.m_blockSurfaceFeedback = WORKSPACE;

    auto& ctx = m_context;
    draw(ctx, CClearPassElement::SClearData{CHyprColor(0, 0, 0, 0)});

    CSurfacePassElement::SRenderData renderdata;
    renderdata.pos             = popup->coordsGlobal();
    renderdata.alpha           = 1.F;
    renderdata.dontRound       = true; // don't round popups
    renderdata.pMonitor        = PMONITOR;
    renderdata.squishOversized = false; // don't squish popups
    renderdata.popup           = true;
    renderdata.blur            = false;

    if (WORKSPACE) {
        renderdata.workspacePresentation = WINDOW->presentation().renderPresentation(mode);
        // coordsGlobal() contains the raw window position, without workspace offsets.
        renderdata.pos += renderdata.workspacePresentation.floatingOffset;
        renderdata.alpha              = WINDOW->m_ruleApplicator->opaque().valueOrDefault() ? 1.F : renderdata.workspacePresentation.alpha;
        renderdata.fadeAlpha          = renderdata.workspacePresentation.fadeAlpha;
        renderdata.pWindow            = WINDOW;
        renderdata.useNearestNeighbor = WINDOW->m_ruleApplicator->nearestNeighbor().valueOrDefault();
    }

    popup->wlSurface()->resource()->breadthfirst(
        [this, &ctx, &renderdata](SP<CWLSurfaceResource> s, const Vector2D& offset, void* data) {
            if (!s->m_current.texture)
                return;

            if (s->m_current.size.x < 1 || s->m_current.size.y < 1)
                return;

            renderdata.localPos    = offset;
            renderdata.texture     = s->m_current.texture;
            renderdata.surface     = s;
            renderdata.mainSurface = false;
            addPassElement(ctx, makeUnique<CSurfacePassElement>(renderdata));
            renderdata.surfaceCounter++;
        },
        nullptr);

    finishing = true;
    endRender();

    return PFRAMEBUFFER;
}

void IHyprRenderer::renderFadeouts(CRenderContext& ctx, PHLMONITOR monitor, Desktop::eFadeoutPlane plane, PHLWORKSPACE workspace) {
    renderFadeouts(ctx, monitor, plane, workspace, eSceneMode::MONITOR);
}

void IHyprRenderer::renderFadeouts(CRenderContext& ctx, PHLMONITOR monitor, Desktop::eFadeoutPlane plane, PHLWORKSPACE workspace, eSceneMode mode, eFadeoutFilter filter) {
    if (!monitor)
        return;

    if (mode != eSceneMode::MONITOR && !workspace)
        return;

    std::vector<SP<Desktop::IFadeout>> fadeouts;
    for (auto const& fadeout : Desktop::fadingOutState()->fadeouts()) {
        if (!fadeout || fadeout->monitor() != monitor || fadeout->done())
            continue;

        const auto SOURCE = fadeout->source();
        if (!ctx.shouldRenderContent(SOURCE.noScreenShare))
            continue;

        if (sceneFadeoutPlane(mode, fadeout->plane(), SOURCE.pinned) != plane)
            continue;

        const bool IS_WS_FS_FADEOUT = Render::Detail::isWorkspaceFullscreenWindow(fadeout->followedWindow());
        if (filter == eFadeoutFilter::EXCLUDE_WORKSPACE_FS && IS_WS_FS_FADEOUT)
            continue;
        if (filter == eFadeoutFilter::ONLY_WORKSPACE_FS && !IS_WS_FS_FADEOUT)
            continue;

        if (mode == eSceneMode::MONITOR) {
            if (fadeout->workspace() && fadeout->workspace() != workspace)
                continue;
        } else {
            if (!sceneSelectsFadeout(mode, SOURCE.type, SOURCE.workspace && SOURCE.workspace == workspace, SOURCE.pinned))
                continue;
        }

        fadeouts.emplace_back(fadeout);
    }

    std::ranges::sort(fadeouts, {}, [](const auto& fadeout) { return fadeout->zIndex(); });

    CRegion fakeDamage{0, 0, monitor->m_transformedSize.x, monitor->m_transformedSize.y};
    for (auto const& fadeout : fadeouts) {
        const auto FB = fadeout->framebuffer(mode);
        if (!FB || !FB->getTexture())
            continue;

        const auto EFFECTS = fadeout->effects();

        if (EFFECTS.dimAroundAlpha > 0.F) {
            CRectPassElement::SRectData data;
            data.box   = {0, 0, monitor->m_transformedSize.x, monitor->m_transformedSize.y};
            data.color = CHyprColor(0, 0, 0, EFFECTS.dimAroundAlpha);
            addPassElement(ctx, makeUnique<CRectPassElement>(data));
        }

        if (const auto WIN = fadeout->followedWindow(); WIN && WIN->isSizeChangePending() && WIN->sizeChangeSurfaceMatchesOld())
            continue;

        const float FADEOUT_ALPHA = fadeout->alpha();
        if (FADEOUT_ALPHA < 0.004F)
            continue;

        if (EFFECTS.preBlur) {
            CRectPassElement::SRectData data;
            data.box           = EFFECTS.preBlur->box;
            data.color         = CHyprColor(0, 0, 0, 0);
            data.blur          = true;
            data.blurA         = EFFECTS.preBlur->alpha;
            data.round         = EFFECTS.preBlur->round;
            data.roundingPower = EFFECTS.preBlur->roundingPower;
            data.xray          = EFFECTS.preBlur->xray;
            addPassElement(ctx, makeUnique<CRectPassElement>(data));
        }

        CTexPassElement::SRenderData data;
        data.tex                   = FB->getTexture();
        data.box                   = fadeout->renderBox(mode);
        data.a                     = FADEOUT_ALPHA;
        data.damage                = fakeDamage;
        data.blur                  = EFFECTS.textureBlur.enabled;
        data.blurA                 = EFFECTS.textureBlur.alpha;
        data.forceBlurBlend        = EFFECTS.textureBlur.forceBlend;
        data.blurMask              = EFFECTS.textureBlur.blurMask;
        data.blurStrength          = EFFECTS.textureBlur.blurStrength;
        data.blurVariant           = EFFECTS.textureBlur.blurVariant;
        data.blurShapeInvalid      = true;
        data.ignoreAlpha           = EFFECTS.textureBlur.ignoreAlpha;
        data.blockBlurOptimization = EFFECTS.textureBlur.blockBlurOptimization;
        if (EFFECTS.clipBox)
            data.clipRegion = CRegion{*EFFECTS.clipBox};

        addPassElement(ctx, makeUnique<CTexPassElement>(std::move(data)));
    }
}
