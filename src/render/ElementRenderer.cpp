#include "ElementRenderer.hpp"
#include "BackdropHash.hpp"
#include "OcclusionCull.hpp"
#include "../desktop/rule/BlurRuleEffects.hpp"
#include "SceneResources.hpp"
#include "Renderer.hpp"
#include "../layout/LayoutManager.hpp"
#include "../desktop/state/FocusState.hpp"
#include "../desktop/view/LayerSurface.hpp"
#include "../desktop/rule/layerRule/LayerRuleApplicator.hpp"
#include "../desktop/view/window/Window.hpp"
#include "../desktop/view/window/WindowEffectsController.hpp"
#include "../desktop/view/window/WindowMetadata.hpp"
#include "../desktop/view/window/WindowPresentation.hpp"
#include "../fullscreen/FullscreenController.hpp"
#include "../overview/MissionControl.hpp"
#include "decorations/CHyprBorderDecoration.hpp"
#include "decorations/CHyprDropShadowDecoration.hpp"
#include "decorations/CHyprInnerGlowDecoration.hpp"
#include "decorations/CHyprToolkitDecoration.hpp"
#include "render/pass/ClearPassElement.hpp"
#include "render/transformer/TransformerList.hpp"
#include "gl/SelfFramedProbe.hpp"
#include "gl/LayerAlphaMask.hpp"
#include "gl/WindowOpaqueProbe.hpp"
#include <hyprutils/memory/SharedPtr.hpp>
#include <hyprutils/memory/UniquePtr.hpp>
#include <hyprutils/utils/ScopeGuard.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string_view>

using namespace Render;

void IElementRenderer::drawElement(CRenderContext& ctx, WP<IPassElement> element, const CRegion& damage) {
    if (!element)
        return;

    switch (element->type()) {
        case EK_BORDER: draw(ctx, dynamicPointerCast<CBorderPassElement>(element), damage); break;
        case EK_CLEAR: drawClear(ctx, dynamicPointerCast<CClearPassElement>(element), damage); break;
        case EK_FRAMEBUFFER: draw(ctx, dynamicPointerCast<CFramebufferElement>(element), damage); break;
        case EK_PRE_BLUR: drawPreBlur(ctx, dynamicPointerCast<CPreBlurElement>(element), damage); break;
        case EK_RECT: drawRect(ctx, dynamicPointerCast<CRectPassElement>(element), damage); break;
        case EK_HINTS: drawHints(ctx, dynamicPointerCast<CRendererHintsPassElement>(element), damage); break;
        case EK_SHADOW: draw(ctx, dynamicPointerCast<CShadowPassElement>(element), damage); break;
        case EK_INNER_GLOW: draw(ctx, dynamicPointerCast<CInnerGlowPassElement>(element), damage); break;
        case EK_SURFACE: preDrawSurface(ctx, dynamicPointerCast<CSurfacePassElement>(element), damage); break;
        case EK_TEXTURE: drawTex(ctx, dynamicPointerCast<CTexPassElement>(element), damage); break;
        case EK_TEXTURE_MATTE: drawTexMatte(ctx, dynamicPointerCast<CTextureMatteElement>(element), damage); break;
        case EK_TRANSFORMED_WINDOW: drawTransformedWindow(ctx, dynamicPointerCast<CTransformedWindowPassElement>(element), damage); break;
        case EK_BACKDROP_SCOPE: drawCustom(ctx, element, damage); break;
        case EK_CUSTOM: drawCustom(ctx, element, damage); break;
        default: LOG(Log::WARN, "Unimplimented draw for {}", element->passName());
    }
}

static std::optional<Vector2D> getSurfaceExpectedSize(PHLWINDOW pWindow, SP<CWLSurfaceResource> pSurface, PHLMONITOR pMonitor, bool main) {
    const auto CAN_USE_WINDOW       = pWindow && main;
    const auto WINDOW_SIZE_MISALIGN = CAN_USE_WINDOW && pWindow->backend().reportedSize() != pWindow->wlSurface()->resource()->m_current.size;

    if (pSurface->m_current.viewport.hasDestination)
        return (pSurface->m_current.viewport.destination * pMonitor->m_scale).round();

    if (pSurface->m_current.viewport.hasSource)
        return (pSurface->m_current.viewport.source.size() * pMonitor->m_scale).round();

    if (WINDOW_SIZE_MISALIGN)
        return (pSurface->m_current.size * pMonitor->m_scale).round();

    if (CAN_USE_WINDOW)
        return (pWindow->backend().reportedSize() * pMonitor->m_scale).round();

    return std::nullopt;
}

static bool isCompositorSizeAnimating(const PHLWINDOW& window) {
    if (!window || !window->shouldStretchSurfaceForSizeChange())
        return false;

    if (Layout::mgr() && Layout::mgr()->dragController() && Layout::mgr()->dragController()->target() && Layout::mgr()->dragController()->target()->window() == window &&
        Layout::mgr()->dragController()->mode() == MBIND_RESIZE)
        return false;

    return true;
}

static void applyGeometryCropUV(Vector2D& uvTL, Vector2D& uvBR, const CBox& crop, const SP<CWLSurfaceResource>& surface, const PHLMONITOR& monitor, const Vector2D& projSize,
                                bool allowPixelSnap) {
    const auto& BUFFER_SIZE = surface->m_current.bufferSize;
    const auto& SURF_SIZE   = surface->m_current.size;
    const auto  UV_SPAN     = uvBR - uvTL;

    const bool  CAN_SNAP = allowPixelSnap && surface->m_current.transform == WL_OUTPUT_TRANSFORM_NORMAL && BUFFER_SIZE.x >= 1 && BUFFER_SIZE.y >= 1 && SURF_SIZE.x >= 1 &&
        SURF_SIZE.y >= 1 && UV_SPAN.x > 0 && UV_SPAN.y > 0 && projSize.x >= 1 && projSize.y >= 1;

    if (CAN_SNAP) {
        const Vector2D DENSITY = (UV_SPAN * BUFFER_SIZE) / SURF_SIZE;
        const double   SCALE   = monitor->m_scale;

        if (std::abs(DENSITY.x - SCALE) <= 0.01 && std::abs(DENSITY.y - SCALE) <= 0.01 && std::abs(projSize.x - (crop.w * SCALE)) <= 2.0 &&
            std::abs(projSize.y - (crop.h * SCALE)) <= 2.0) {
            const Vector2D SRC_MIN = uvTL * BUFFER_SIZE;
            const Vector2D SRC_MAX = uvBR * BUFFER_SIZE;
            const Vector2D ORIGIN  = (SRC_MIN + crop.pos() * DENSITY).round();
            const Vector2D END     = ORIGIN + projSize;

            if (ORIGIN.x >= SRC_MIN.x - 0.5 && ORIGIN.y >= SRC_MIN.y - 0.5 && END.x <= SRC_MAX.x + 0.5 && END.y <= SRC_MAX.y + 0.5 && ORIGIN.x >= 0 && ORIGIN.y >= 0 &&
                END.x <= BUFFER_SIZE.x && END.y <= BUFFER_SIZE.y) {
                uvTL = ORIGIN / BUFFER_SIZE;
                uvBR = END / BUFFER_SIZE;
                return;
            }
        }
    }

    const Vector2D CROP_TL = crop.pos() / SURF_SIZE;
    const Vector2D CROP_BR = (crop.pos() + crop.size()) / SURF_SIZE;
    uvBR                   = uvTL + CROP_BR * UV_SPAN;
    uvTL                   = uvTL + CROP_TL * UV_SPAN;
}

void IElementRenderer::calculateUVForSurface(CRenderContext& ctx, PHLWINDOW pWindow, SP<CWLSurfaceResource> pSurface, PHLMONITOR pMonitor, bool main, const Vector2D& projSize,
                                             bool fixMisalignedFSV1) {
    auto& m_renderData = ctx.m_data;

    if (!pWindow || !pWindow->backend().isX11()) {
        static auto PEXPANDEDGES = CConfigValue<Config::BOOL>("render:expand_undersized_textures");

        Vector2D    uvTL;
        Vector2D    uvBR = Vector2D(1, 1);

        if (pSurface->m_current.viewport.hasSource) {
            // we stretch it to dest. if no dest, to 1,1
            Vector2D const& bufferSize   = pSurface->m_current.bufferSize;
            auto            bufferSource = pSurface->m_current.viewport.source;

            // Viewporter spec order: 1. transform, 2. scale, 3. viewport
            Vector2D const trc = pSurface->m_current.transform % 2 == 1 ? Vector2D{bufferSize.y, bufferSize.x} : bufferSize;
            bufferSource.scale(pSurface->m_current.scale);
            bufferSource.transform(Math::wlTransformToHyprutils(Math::invertTransform(pSurface->m_current.transform)), trc.x, trc.y);

            // calculate UV for the basic src_box. Assume dest == size. Scale to dest later
            uvTL = Vector2D(bufferSource.x / bufferSize.x, bufferSource.y / bufferSize.y);
            uvBR = Vector2D((bufferSource.x + bufferSource.width) / bufferSize.x, (bufferSource.y + bufferSource.height) / bufferSize.y);

            if (uvBR.x < 0.00001f || uvBR.y < 0.00001f) {
                uvTL = Vector2D();
                uvBR = Vector2D(1, 1);
            }
        }

        const bool COMPOSITOR_SIZE_ANIM = isCompositorSizeAnimating(pWindow);
        const auto CROP                 = (main && pWindow) ? pWindow->clientGeometryCrop() : std::nullopt;
        if (CROP.has_value())
            applyGeometryCropUV(uvTL, uvBR, *CROP, pSurface, pMonitor, projSize, !COMPOSITOR_SIZE_ANIM);
        else if (projSize != Vector2D{} && fixMisalignedFSV1) {
            // instead of nearest_neighbor (we will repeat / skip)
            // just cut off / expand surface
            const Vector2D PIXELASUV   = Vector2D{1, 1} / pSurface->m_current.bufferSize;
            const auto&    BUFFER_SIZE = pSurface->m_current.bufferSize;

            // compute MISALIGN from the adjusted UV coordinates.
            const Vector2D MISALIGNMENT = (uvBR - uvTL) * BUFFER_SIZE - projSize;

            if (MISALIGNMENT != Vector2D{})
                uvBR -= MISALIGNMENT * PIXELASUV;
        } else {
            // if the surface is smaller than our viewport, extend its edges.
            // this will break if later on xdg geometry is hit, but we really try
            // to let the apps know to NOT add CSD. Also if source is there.
            // there is no way to fix this if that's the case
            const auto MONITOR_WL_SCALE = std::ceil(pMonitor->m_scale);
            const bool SCALE_UNAWARE    = pMonitor->m_scale != 1.f && (MONITOR_WL_SCALE == pSurface->m_current.scale || !pSurface->m_current.viewport.hasDestination);
            const auto EXPECTED_SIZE    = getSurfaceExpectedSize(pWindow, pSurface, pMonitor, main).value_or((projSize * pMonitor->m_scale).round());

            const auto RATIO = projSize / EXPECTED_SIZE;
            if (!COMPOSITOR_SIZE_ANIM && (!SCALE_UNAWARE || MONITOR_WL_SCALE == 1)) {
                if (*PEXPANDEDGES && !SCALE_UNAWARE && (RATIO.x > 1 || RATIO.y > 1)) {
                    const auto FIX = RATIO.clamp(Vector2D{1, 1}, Vector2D{1000000, 1000000});
                    uvBR           = uvBR * FIX;
                }

                // FIXME: probably do this for in anims on all views...
                const auto SHOULD_SKIP = !pWindow || pWindow->presentation().animatingIn();
                if (!SHOULD_SKIP && (RATIO.x < 1 || RATIO.y < 1)) {
                    const auto FIX = RATIO.clamp(Vector2D{0.0001, 0.0001}, Vector2D{1, 1});
                    uvBR           = uvBR * FIX;
                }
            }
        }

        m_renderData.primarySurfaceUVTopLeft     = uvTL;
        m_renderData.primarySurfaceUVBottomRight = uvBR;

        if (m_renderData.primarySurfaceUVTopLeft == Vector2D() && m_renderData.primarySurfaceUVBottomRight == Vector2D(1, 1)) {
            // No special UV mods needed
            m_renderData.primarySurfaceUVTopLeft     = Vector2D(-1, -1);
            m_renderData.primarySurfaceUVBottomRight = Vector2D(-1, -1);
        }
    } else {
        m_renderData.primarySurfaceUVTopLeft     = Vector2D(-1, -1);
        m_renderData.primarySurfaceUVBottomRight = Vector2D(-1, -1);
    }
}

static CBox transformClipBox(Render::SRenderData& renderData, CBox clip) {
    if (!clip.empty() && !renderData.renderingTransformedSource && renderData.renderModif.enabled && !renderData.renderModif.modifs.empty()) {
        renderData.renderModif.applyToBox(clip);
        clip.round();
    }
    return clip;
}

static CRegion clipScreenDamageToBox(const Render::SRenderData& renderData, const CRegion& screenDamage, const CBox& localBox) {
    if (renderData.renderingTransformedSource)
        return screenDamage.copy();

    const bool hasModif = renderData.renderModif.enabled && !renderData.renderModif.modifs.empty();
    if (!hasModif)
        return screenDamage.copy().intersect(localBox);

    const bool hasRotate = std::ranges::any_of(renderData.renderModif.modifs, [](const auto& m) {
        return m.first == Render::SRenderModifData::RMOD_TYPE_ROTATE || m.first == Render::SRenderModifData::RMOD_TYPE_ROTATECENTER;
    });
    if (hasRotate)
        return screenDamage.copy();

    CBox transformedBox = localBox;
    auto modif          = renderData.renderModif;
    modif.applyToBox(transformedBox);
    transformedBox.expand(1.0);
    return screenDamage.copy().intersect(transformedBox);
}

void IElementRenderer::drawRect(CRenderContext& ctx, WP<CRectPassElement> element, const CRegion& damage) {
    auto& data         = element->m_data;
    auto& m_renderData = ctx.m_data;

    if (data.box.w <= 0 || data.box.h <= 0)
        return;

    if (!data.clipBox.empty())
        m_renderData.clipBox = transformClipBox(m_renderData, data.clipBox);

    data.modifiedBox = data.box;
    m_renderData.renderModif.applyToBox(data.modifiedBox);

    data.TOPLEFT[0]  = sc<float>(data.modifiedBox.x);
    data.TOPLEFT[1]  = sc<float>(data.modifiedBox.y);
    data.FULLSIZE[0] = sc<float>(data.modifiedBox.width);
    data.FULLSIZE[1] = sc<float>(data.modifiedBox.height);

    data.drawRegion = data.color.a == 1.F || !data.blur ? damage : m_renderData.damage;

    if (m_renderData.clipBox.width != 0 && m_renderData.clipBox.height != 0) {
        CRegion damageClip{m_renderData.clipBox.x, m_renderData.clipBox.y, m_renderData.clipBox.width, m_renderData.clipBox.height};
        data.drawRegion = damageClip.intersect(data.drawRegion);
    }

    draw(ctx, element, damage);

    m_renderData.clipBox = {};
}

void IElementRenderer::drawHints(CRenderContext& ctx, WP<CRendererHintsPassElement> element, const CRegion& damage) {
    const auto& m_data = element->m_data;
    if (m_data.renderModif.has_value())
        ctx.m_data.renderModif = *m_data.renderModif;
}

void IElementRenderer::drawPreBlur(CRenderContext& ctx, WP<CPreBlurElement> element, const CRegion& damage) {
    if (ctx.readOnlyEffects() && !ctx.sceneResources()->blurQueued())
        return;
    TRACY_GPU_ZONE("RenderPreBlurForCurrentMonitor");
    auto&             m_renderData = ctx.m_data;

    const auto        SAVEDRENDERMODIF = m_renderData.renderModif;
    const auto        SAVEDDAMAGE      = m_renderData.damage;
    const CScopeGuard restore([&] {
        m_renderData.renderModif = SAVEDRENDERMODIF;
        m_renderData.damage      = SAVEDDAMAGE;
    });
    m_renderData.renderModif = {}; // fix shit

    // make the fake dmg
    CRegion fakeDamage{0, 0, m_renderData.pMonitor->m_transformedSize.x, m_renderData.pMonitor->m_transformedSize.y};

    m_renderData.damage = fakeDamage; // the clear inside scissors to renderData.damage, it has to match the blit

    draw(ctx, element, fakeDamage);
}

void IElementRenderer::drawClear(CRenderContext& ctx, WP<CClearPassElement> element, const CRegion& damage) {
    element->m_data.color = Render::renderer()->getConvertedColor(ctx, element->m_data.color); // FIXME create element copy?
    draw(ctx, element, damage);
}

void IElementRenderer::drawSurface(CRenderContext& ctx, WP<CSurfacePassElement> element, const CRegion& damage) {
    const auto&                   m_data       = element->m_data;
    auto&                         m_renderData = ctx.m_data;

    Hyprutils::Utils::CScopeGuard x = {[&ctx]() {
        ctx.m_data.primarySurfaceUVTopLeft     = Vector2D(-1, -1);
        ctx.m_data.primarySurfaceUVBottomRight = Vector2D(-1, -1);
    }};

    if (!m_data.texture) {
        element->discard(ctx);
        return;
    }

    const auto& TEXTURE = m_data.texture;

    // this is bad, probably has been logged elsewhere. Means the texture failed
    // uploading to the GPU.
    if (!TEXTURE->ok()) {
        element->discard(ctx);
        return;
    }

#ifdef AQUAMARINE_HAS_OVERLAY_PLANES
    if (ctx.m_mode == RENDER_MODE_NORMAL && !ctx.m_renderingSnapshot && !ctx.readOnlyEffects() && m_data.pMonitor && m_data.pMonitor->isActiveOverlaySurface(m_data.surface)) {
        if (!ctx.m_blockSurfaceFeedback) {
            const auto mon = element->m_data.pMonitor->m_self.lock();
            PHLMONITOR primaryMon;
            if (element->m_data.pWindow)
                primaryMon = element->m_data.pWindow->m_monitor.lock();
            else if (element->m_data.pLS)
                primaryMon = element->m_data.pLS->m_monitor.lock();

            const bool isPrimaryOrFallback = !primaryMon || primaryMon == mon || !primaryMon->m_enabled || !primaryMon->m_dpmsStatus;
            if (isPrimaryOrFallback) {
                if (mon && mon->m_deferFrameCallbacks) {
                    element->m_data.surface->presentFeedback(element->m_data.when, mon, false, false);
                    element->m_data.surface->takeFrameCallbacks(mon->m_deferredFrameCallbacks);
                } else {
                    element->m_data.surface->presentFeedback(element->m_data.when, mon);
                }
            }
        }
        return;
    }
#endif

    if (m_data.mainSurface && m_data.pWindow && !m_data.popup && !ctx.readOnlyEffects() && !ctx.m_renderingSnapshot) {
        Render::GL::SelfFramedProbe::update(m_data.pWindow);
        Render::GL::WindowOpaqueProbe::update(m_data.pWindow, m_data.surface, TEXTURE);
    }

    if (m_data.mainSurface && m_data.pLS && !m_data.popup && !ctx.readOnlyEffects() && !ctx.m_renderingSnapshot)
        Render::GL::LayerAlphaMask::update(m_data.pLS, TEXTURE);

    const auto INTERACTIVERESIZEINPROGRESS = m_data.pWindow && Layout::mgr()->dragController()->target() && Layout::mgr()->dragController()->mode() == MBIND_RESIZE;
    TRACY_GPU_ZONE("RenderSurface");

    auto        PSURFACE = Desktop::View::CWLSurface::fromResource(m_data.surface);

    const float ALPHA         = m_data.alpha * m_data.fadeAlpha * (PSURFACE ? PSURFACE->m_alphaModifier : 1.F);
    const float OVERALL_ALPHA = PSURFACE ? PSURFACE->m_overallOpacity : 1.F;
    const bool  WINDOWOPAQUE =
        m_data.pWindow && m_data.pWindow->wlSurface()->resource() == m_data.surface ? m_data.pWindow->presentation().opaque(m_data.workspacePresentation) : false;
    const bool FORCE_RGBX = m_data.pWindow && !m_data.popup && m_data.mainSurface && m_data.pWindow->m_ruleApplicator->RGBX().valueOrDefault();
    bool       FULL_OPAQUE_REGION = false;
    if (!WINDOWOPAQUE && !TEXTURE->m_opaque && !FORCE_RGBX && m_data.surface && !m_data.surface->m_current.opaque.empty() && m_data.surface->m_current.size.x > 0 &&
        m_data.surface->m_current.size.y > 0) {
        const CBox surfBox = {{}, m_data.surface->m_current.size};
        FULL_OPAQUE_REGION = CRegion{surfBox}.subtract(m_data.surface->m_current.opaque).empty();
    }
    const bool SURFACE_OPAQUE  = WINDOWOPAQUE || TEXTURE->m_opaque || FORCE_RGBX || FULL_OPAQUE_REGION;
    const bool HAS_EXPLICIT_FX = m_data.liquid || m_data.useBlurShapes || m_data.blurMask > 0.F;
    const bool BLUR            = m_data.blur && (!SURFACE_OPAQUE || HAS_EXPLICIT_FX || ALPHA < 1.F || OVERALL_ALPHA < 1.F);

    auto       windowBox        = element->getTexBox();
    const auto PROJSIZEUNSCALED = windowBox.size();

    windowBox.scale(m_data.pMonitor->m_scale);
    windowBox.round();

    if (windowBox.width <= 1 || windowBox.height <= 1) {
        element->discard(ctx);
        return;
    }

    const bool HAS_RENDER_MODIF = m_renderData.renderModif.enabled && !m_renderData.renderModif.modifs.empty();
    const bool MISALIGNEDFSV1   = !HAS_RENDER_MODIF && std::floor(m_data.pMonitor->m_scale) != m_data.pMonitor->m_scale /* Fractional */ &&
        m_data.surface->m_current.scale == 1 /* fs protocol */ && windowBox.size() != m_data.surface->m_current.bufferSize /* misaligned */ &&
        DELTALESSTHAN(windowBox.width, m_data.surface->m_current.bufferSize.x, 3) &&
        DELTALESSTHAN(windowBox.height, m_data.surface->m_current.bufferSize.y, 3) /* off by one-or-two */ &&
        (!m_data.pWindow || (!m_data.pWindow->sizeAnimation()->isBeingAnimated() && !INTERACTIVERESIZEINPROGRESS)) /* not window or not animated/resizing */ &&
        (!m_data.pLS || (!m_data.pLS->sizeAnimation()->isBeingAnimated())); /* not LS or not animated */

    calculateUVForSurface(ctx, m_data.pWindow, m_data.surface, m_data.pMonitor->m_self.lock(), m_data.mainSurface, windowBox.size(), MISALIGNEDFSV1);

    auto    cancelRender = false;
    CRegion clipRegion;

    if (!m_renderData.renderingTransformedSource) {
        clipRegion = element->visibleRegion(ctx, cancelRender);
        if (cancelRender) {
            element->discard(ctx);
            return;
        }
    }

    std::optional<CRegion> sparseLayerRegion;
    if (m_data.mainSurface && m_data.pLS && !m_data.popup && !m_renderData.renderingTransformedSource && !HAS_RENDER_MODIF && ((!BLUR && !m_data.liquid) || m_data.useBlurShapes)) {
        sparseLayerRegion = Render::GL::LayerAlphaMask::nonEmptyRegion(m_data.pLS, TEXTURE, m_data.surface, windowBox);
        if (sparseLayerRegion.has_value()) {
            if (m_data.useBlurShapes && !m_data.blurShapes.empty() && m_data.surface && m_data.surface->m_current.size.x > 0 && m_data.surface->m_current.size.y > 0) {
                const Vector2D shapeScale = windowBox.size() / m_data.surface->m_current.size;
                for (const auto& sh : m_data.blurShapes) {
                    CBox b{
                        windowBox.x + sh.box.x * shapeScale.x,
                        windowBox.y + sh.box.y * shapeScale.y,
                        sh.box.width * shapeScale.x,
                        sh.box.height * shapeScale.y,
                    };
                    b.expand(2.0);
                    b = b.intersection(windowBox);
                    if (b.width >= 1.0 && b.height >= 1.0)
                        sparseLayerRegion->add(b);
                }
            }
            sparseLayerRegion->intersect(m_renderData.damage);
            if (sparseLayerRegion->empty()) {
                element->discard(ctx);
                return;
            }
        }
    }

    const auto surfaceDamage = [&m_renderData, &windowBox, &sparseLayerRegion] {
        if (m_renderData.renderingTransformedSource)
            return m_renderData.damage.copy();

        if (sparseLayerRegion.has_value())
            return sparseLayerRegion->copy();

        return clipScreenDamageToBox(m_renderData, m_renderData.damage, windowBox);
    };

    // Use nearest sampling for exact 1:1 untransformed pixel-aligned buffers (or misaligned FSV1).
    const bool EXACT_1TO1 = !HAS_RENDER_MODIF && m_data.surface->m_current.transform == WL_OUTPUT_TRANSFORM_NORMAL && !m_data.surface->m_current.viewport.hasSource &&
        windowBox.size() == m_data.surface->m_current.bufferSize && (!m_data.pWindow || (!m_data.pWindow->sizeAnimation()->isBeingAnimated() && !INTERACTIVERESIZEINPROGRESS)) &&
        (!m_data.pLS || !m_data.pLS->sizeAnimation()->isBeingAnimated());
    if (MISALIGNEDFSV1 || EXACT_1TO1)
        m_renderData.useNearestNeighbor = true;

    auto  rounding      = m_data.rounding;
    float roundingPower = m_data.roundingPower;

    if (m_data.pWindow && !m_data.popup && (m_data.mainSurface || m_data.roundingBox.has_value()) && m_data.pWindow->presentation().borderSize() > 0)
        rounding = rounding.inset(1.F); // to fix a border issue

    if (m_data.dontRound) {
        rounding      = 0;
        roundingPower = 2.0f;
    }

    const bool CANDISABLEBLEND = ALPHA >= 1.f && OVERALL_ALPHA >= 1.f && !rounding.isRounded() && SURFACE_OPAQUE;

    if (CANDISABLEBLEND)
        Render::renderer()->blend(false);
    else
        Render::renderer()->blend(true);

    // FIXME: This is wrong and will bug the blur out as shit if the first surface
    // is a subsurface that does NOT cover the entire frame. In such cases, we probably should fall back
    // to what we do for misaligned surfaces (blur the entire thing and then render shit without blur)
    if ((m_data.surfaceCounter == 0 || m_data.subsurfaceBlur) && !m_data.popup) {
        if (BLUR) {
            CBox blurPatternBox = {m_data.pos.x - m_data.pMonitor->m_position.x, m_data.pos.y - m_data.pMonitor->m_position.y, m_data.w, m_data.h};
            blurPatternBox.scale(m_data.pMonitor->m_scale).round();

            drawElement(ctx,
                        makeShared<CTexPassElement>(CTexPassElement::SRenderData{
                            .tex                   = TEXTURE,
                            .box                   = windowBox,
                            .a                     = ALPHA,
                            .blurA                 = m_data.fadeAlpha,
                            .overallA              = OVERALL_ALPHA,
                            .round                 = rounding,
                            .roundingPower         = roundingPower,
                            .roundingBox           = m_data.roundingBox,
                            .blur                  = true,
                            .blurPatternBox        = blurPatternBox,
                            .blockBlurOptimization = m_data.blockBlurOptimization,
                            .allowCustomUV         = true,
                            .surface               = m_data.surface,
                            .wrapX                 = m_data.wrapX,
                            .wrapY                 = m_data.wrapY,
                            .discardMode           = m_data.discardMode,
                            .discardOpacity        = m_data.discardOpacity,
                            .clipRegion            = clipRegion,
                            .currentLS             = m_data.pLS,
                            .blurOwner             = m_data.pWindow,
                            .liquid                = m_data.liquid,
                            .blurMask              = m_data.blurMask,
                            .blurStrength          = m_data.blurStrength,
                            .blurVariant           = m_data.blurVariant,
                            .liquidMaskCache       = m_data.liquidMaskCache,
                            .liquidIgnoreAlpha     = m_data.liquidIgnoreAlpha,
                            .liquidCommitRev       = m_data.liquidCommitRev,
                            .useBlurShapes         = m_data.useBlurShapes,
                            .blurShapes            = m_data.blurShapes,
                            .workspacePresentation = m_data.workspacePresentation,
                        }),

                        surfaceDamage());
        } else if (ALPHA >= 1.F && OVERALL_ALPHA >= 1.F && !m_renderData.renderingTransformedSource && !m_data.roundingBox.has_value() && m_data.surfaceCounter == 0 &&
                   ((SURFACE_OPAQUE && (rounding.isRounded() || (m_data.mainSurface && m_data.pWindow && m_data.pWindow->sizeChangeAnimationActive()))) ||
                    (!SURFACE_OPAQUE && !m_data.liquid && m_data.surface && !m_data.surface->m_current.opaque.empty())) &&
                   (!HAS_RENDER_MODIF || std::ranges::none_of(m_renderData.renderModif.modifs, [](const auto& m) {
                       return m.first == SRenderModifData::RMOD_TYPE_ROTATE || m.first == SRenderModifData::RMOD_TYPE_ROTATECENTER;
                   }))) {
            // Split opaque regions of rounded or partial-opaque (CSD) surfaces into an unblended
            // interior draw (no rounding/discard) and a blended remainder draw so the bulk of
            // window pixels avoid framebuffer DRAM reads, including axis-aligned scale+translate cards.
            const CRegion fullDmg = surfaceDamage();
            CBox          modBox  = windowBox;
            auto          modRnd  = rounding;
            if (HAS_RENDER_MODIF) {
                m_renderData.renderModif.applyToBox(modBox);
                modRnd = rounding * m_renderData.renderModif.combinedScale();
            }

            CRegion interior;
            if (SURFACE_OPAQUE) {
                interior = fullDmg.copy();
                if (HAS_RENDER_MODIF) {
                    const double ix1 = std::ceil(modBox.x) + 1.0;
                    const double iy1 = std::ceil(modBox.y) + 1.0;
                    const double ix2 = std::floor(modBox.x + modBox.width) - 1.0;
                    const double iy2 = std::floor(modBox.y + modBox.height) - 1.0;
                    if (ix2 > ix1 && iy2 > iy1)
                        interior.intersect(CBox{ix1, iy1, ix2 - ix1, iy2 - iy1});
                    else
                        interior.clear();
                }
            } else {
                std::optional<CBox> srcBox;
                if (m_data.mainSurface && m_data.pWindow) {
                    if (const auto CROP = m_data.pWindow->clientGeometryCrop(); CROP.has_value() && CROP->w > 0 && CROP->h > 0)
                        srcBox = *CROP;
                }
                if (!srcBox.has_value() && m_data.surface->m_current.size.x > 0 && m_data.surface->m_current.size.y > 0 &&
                    (m_data.surface->m_current.size == PROJSIZEUNSCALED || (m_data.mainSurface && m_data.pWindow && m_data.pWindow->shouldStretchSurfaceForSizeChange())))
                    srcBox = CBox{{}, m_data.surface->m_current.size};

                if (srcBox.has_value() && modBox.width > 2.0 && modBox.height > 2.0) {
                    const Vector2D scale = modBox.size() / srcBox->size();
                    const double   pad   = HAS_RENDER_MODIF ? 2.0 : 1.0;
                    auto           rects = m_data.surface->m_current.opaque.getRects();
                    size_t         count = 0;
                    for (const auto& rect : rects) {
                        auto box = CBox(rect.x1, rect.y1, rect.x2 - rect.x1, rect.y2 - rect.y1).intersection(*srcBox);
                        if (box.empty())
                            continue;

                        box.translate(-srcBox->pos()).scale(scale).translate(modBox.pos());
                        const double ix1 = std::ceil(box.x) + pad;
                        const double iy1 = std::ceil(box.y) + pad;
                        const double ix2 = std::floor(box.x + box.width) - pad;
                        const double iy2 = std::floor(box.y + box.height) - pad;
                        if (ix2 <= ix1 || iy2 <= iy1)
                            continue;

                        rects[count++] = {
                            .x1 = sc<int32_t>(ix1),
                            .y1 = sc<int32_t>(iy1),
                            .x2 = sc<int32_t>(ix2),
                            .y2 = sc<int32_t>(iy2),
                        };
                    }

                    if (count > 0) {
                        pixman_region32_t opaquePix = {};
                        if (pixman_region32_init_rects(&opaquePix, rects.data(), sc<int>(count))) {
                            interior = CRegion{&opaquePix};
                            pixman_region32_fini(&opaquePix);
                            interior.intersect(fullDmg);
                        }
                    }
                }
            }

            if (!interior.empty() && rounding.isRounded())
                subtractRoundedCorners(interior, modBox, modRnd.clamped(modBox.size()), 1.0, HAS_RENDER_MODIF ? 2.0 : 1.0);

            CRegion corners = fullDmg.copy().subtract(interior);

            // For partial-opaque surfaces that still need a blended pass, only pay for a 2nd draw
            // when the unblended interior is large enough to meaningfully save framebuffer bandwidth.
            if (!SURFACE_OPAQUE && !interior.empty() && !corners.empty()) {
                int64_t opaquePixels = 0;
                for (const auto& r : interior.getRects())
                    opaquePixels += sc<int64_t>(r.x2 - r.x1) * sc<int64_t>(r.y2 - r.y1);
                if (opaquePixels < 4096) {
                    interior.clear();
                    corners = fullDmg;
                }
            }

            auto makeSurfaceTexData = [&](Math::SCornerRadii r) {
                return makeShared<CTexPassElement>(CTexPassElement::SRenderData{
                    .tex                   = TEXTURE,
                    .box                   = windowBox,
                    .a                     = ALPHA * OVERALL_ALPHA,
                    .round                 = r,
                    .roundingPower         = roundingPower,
                    .discardActive         = false,
                    .allowCustomUV         = true,
                    .surface               = m_data.surface,
                    .wrapX                 = m_data.wrapX,
                    .wrapY                 = m_data.wrapY,
                    .discardMode           = m_data.discardMode,
                    .discardOpacity        = m_data.discardOpacity,
                    .clipRegion            = clipRegion,
                    .currentLS             = m_data.pLS,
                    .workspacePresentation = m_data.workspacePresentation,
                });
            };

            if (!interior.empty()) {
                Render::renderer()->blend(false);
                drawElement(ctx, makeSurfaceTexData(Math::SCornerRadii{}), interior);
            }
            if (!corners.empty()) {
                Render::renderer()->blend(true);
                drawElement(ctx, makeSurfaceTexData(rounding), corners);
            }
        } else
            drawElement(ctx,
                        makeShared<CTexPassElement>(CTexPassElement::SRenderData{
                            .tex                   = TEXTURE,
                            .box                   = windowBox,
                            .a                     = ALPHA * OVERALL_ALPHA,
                            .round                 = rounding,
                            .roundingPower         = roundingPower,
                            .roundingBox           = m_data.roundingBox,
                            .discardActive         = false,
                            .allowCustomUV         = true,
                            .surface               = m_data.surface,
                            .wrapX                 = m_data.wrapX,
                            .wrapY                 = m_data.wrapY,
                            .discardMode           = m_data.discardMode,
                            .discardOpacity        = m_data.discardOpacity,
                            .clipRegion            = clipRegion,
                            .currentLS             = m_data.pLS,
                            .workspacePresentation = m_data.workspacePresentation,
                        }),
                        surfaceDamage());
    } else {
        if (BLUR && m_data.popup)
            drawElement(ctx,
                        makeShared<CTexPassElement>(CTexPassElement::SRenderData{
                            .tex                   = TEXTURE,
                            .box                   = windowBox,
                            .a                     = ALPHA,
                            .blurA                 = m_data.fadeAlpha,
                            .overallA              = OVERALL_ALPHA,
                            .round                 = rounding,
                            .roundingPower         = roundingPower,
                            .blur                  = true,
                            .blockBlurOptimization = true,
                            .allowCustomUV         = true,
                            .surface               = m_data.surface,
                            .wrapX                 = m_data.wrapX,
                            .wrapY                 = m_data.wrapY,
                            .discardMode           = m_data.discardMode,
                            .discardOpacity        = m_data.discardOpacity,
                            .clipRegion            = clipRegion,
                            .currentLS             = m_data.pLS,
                            .workspacePresentation = m_data.workspacePresentation,
                        }),
                        surfaceDamage());
        else
            drawElement(ctx,
                        makeShared<CTexPassElement>(CTexPassElement::SRenderData{
                            .tex                   = TEXTURE,
                            .box                   = windowBox,
                            .a                     = ALPHA * OVERALL_ALPHA,
                            .round                 = rounding,
                            .roundingPower         = roundingPower,
                            .roundingBox           = m_data.roundingBox,
                            .discardActive         = false,
                            .allowCustomUV         = true,
                            .surface               = m_data.surface,
                            .wrapX                 = m_data.wrapX,
                            .wrapY                 = m_data.wrapY,
                            .discardMode           = m_data.discardMode,
                            .discardOpacity        = m_data.discardOpacity,
                            .clipRegion            = clipRegion,
                            .currentLS             = m_data.pLS,
                            .workspacePresentation = m_data.workspacePresentation,
                        }),
                        surfaceDamage());
    }

    Render::renderer()->blend(true);

    if (!ctx.m_blockSurfaceFeedback) {
        const auto mon = element->m_data.pMonitor->m_self.lock();
        // Multi-monitor frame deduplication: when a floating window or layer spans multiple
        // monitors, only its primary monitor delivers presentation/frame pacing unless the
        // primary monitor is disabled or in DPMS off.
        PHLMONITOR primaryMon;
        if (element->m_data.pWindow)
            primaryMon = element->m_data.pWindow->m_monitor.lock();
        else if (element->m_data.pLS)
            primaryMon = element->m_data.pLS->m_monitor.lock();

        const bool isPrimaryOrFallback = !primaryMon || primaryMon == mon || !primaryMon->m_enabled || !primaryMon->m_dpmsStatus;
        if (isPrimaryOrFallback) {
            if (mon && mon->m_deferFrameCallbacks && ctx.m_mode == RENDER_MODE_NORMAL && !ctx.readOnlyEffects()) {
                element->m_data.surface->presentFeedback(element->m_data.when, mon, false, false);
                element->m_data.surface->takeFrameCallbacks(mon->m_deferredFrameCallbacks);
            } else {
                element->m_data.surface->presentFeedback(element->m_data.when, mon);
            }
        }
    }
};

void IElementRenderer::preDrawSurface(CRenderContext& ctx, WP<CSurfacePassElement> element, const CRegion& damage) {
    auto& m_renderData              = ctx.m_data;
    m_renderData.clipBox            = m_renderData.renderingTransformedSource ? CBox{} : transformClipBox(m_renderData, element->m_data.clipBox);
    m_renderData.useNearestNeighbor = element->m_data.useNearestNeighbor;
    m_renderData.currentWindow      = element->m_data.pWindow;

    // add async (dmabuf) buffers to usedBuffers so we can handle release later
    // sync (shm) buffers will be released in commitState, so no need to track them here.
    if (element->m_data.surface->m_current.buffer && !element->m_data.surface->m_current.buffer->isSynchronous())
        addSurfaceBufferUse(ctx.m_usedAsyncBuffers, element->m_data.surface, element->m_data.surface->m_current.buffer);

    drawSurface(ctx, element, damage);

    m_renderData.clipBox            = {};
    m_renderData.useNearestNeighbor = false;
    m_renderData.currentWindow.reset();
}

namespace {
    constexpr float BLUR_INPUT_ROI_PAD   = 72.F;
    constexpr float LIQUID_INPUT_ROI_PAD = 8.F;

    // Intersect a live-blurred layer's blur bounds (and Liquid SDF box) with its input region.
    // Returns false when nothing overlaps the current damage and the blur pass can be skipped.
    bool clipBlurToInputRegion(const CTexPassElement::SRenderData& data, SRenderModifData& renderModif, const CBox& surfaceBox, CRegion& inverseOpaque, CBox* liquidBox) {
        const auto ls = data.currentLS.lock();
        if (!ls || !Desktop::Rule::BlurEffects::layerBlurInputRegion(ls->m_ruleApplicator.get()))
            return true;

        const auto& surface = data.surface;
        if (!surface || surface->m_current.size.x <= 0 || surface->m_current.size.y <= 0 || surface->m_current.inputIsInfinite)
            return true;

        if (!surface->m_current.input.empty()) {
            CRegion roi = surface->m_current.input;
            // Liquid key-color glass shapes live strictly inside the input region; a tight 8px pad
            // avoids inflating 9-pass FP16 JFA SDF buffers by +60% with empty drop-shadow margin.
            roi.expand(liquidBox ? LIQUID_INPUT_ROI_PAD : BLUR_INPUT_ROI_PAD);
            roi.intersect(0, 0, surface->m_current.size.x, surface->m_current.size.y);
            roi.scale(Vector2D{data.box.width / surface->m_current.size.x, data.box.height / surface->m_current.size.y});
            roi.translate(data.box.pos());
            renderModif.applyToRegion(roi);

            if (auto sparse = Render::GL::LayerAlphaMask::nonEmptyRegion(ls, data.tex, surface, data.box); sparse.has_value()) {
                if (sparse->empty())
                    return false;
                const double padPx = 16.0 * (surface->m_current.size.x > 0 ? data.box.width / surface->m_current.size.x : 1.0);
                sparse->expand(padPx);
                renderModif.applyToRegion(*sparse);
                roi.intersect(*sparse);
                if (roi.empty())
                    return false;
            }

            inverseOpaque.intersect(roi);
            if (liquidBox) {
                CBox roiBox = roi.getExtents().intersection(surfaceBox);
                if (roiBox.width >= 1.0 && roiBox.height >= 1.0)
                    *liquidBox = roiBox;
            }
        } else if (data.liquidMaskCache && data.liquidMaskCache->valid) {
            // Keep the last clipped box while click-through layers (e.g. Spotlight) fade out.
            CBox cachedBox = data.liquidMaskCache->renderBox.intersection(surfaceBox);
            if (cachedBox.width >= 1.0 && cachedBox.height >= 1.0) {
                if (liquidBox)
                    *liquidBox = cachedBox;
                inverseOpaque.intersect(cachedBox);
            } else
                return false;
        } else if (const auto clipBox = ls->commitDamageClipBox();
                   clipBox && clipBox->width >= 1.0 && clipBox->height >= 1.0 && ls->m_geometry.width > 0.0 && ls->m_geometry.height > 0.0) {
            // Non-liquid blur_input_region layer fading out after its input region was cleared.
            CBox fadeBox =
                clipBox->copy().translate(-ls->m_geometry.pos()).scale({data.box.width / ls->m_geometry.width, data.box.height / ls->m_geometry.height}).translate(data.box.pos());
            renderModif.applyToBox(fadeBox);
            fadeBox = fadeBox.intersection(surfaceBox);
            if (fadeBox.width < 1.0 || fadeBox.height < 1.0)
                return false;
            if (liquidBox)
                *liquidBox = fadeBox;
            inverseOpaque.intersect(fadeBox);
        } else {
            // Empty input region with no prior blur footprint (e.g. Spotlight frame 0 before vis > 0): skip full-screen blur/JFA.
            return false;
        }

        return !inverseOpaque.empty();
    }
}

void IElementRenderer::drawTex(CRenderContext& ctx, WP<CTexPassElement> element, const CRegion& damage) {
    auto& m_renderData = ctx.m_data;
    if (!element->m_data.clipBox.empty())
        m_renderData.clipBox = transformClipBox(m_renderData, element->m_data.clipBox);

    m_renderData.surface = element->m_data.surface;

    const auto transformClipRegion = [&element, &m_renderData] {
        CRegion clipRegion = element->m_data.clipRegion.copy();
        m_renderData.renderModif.applyToRegion(clipRegion);
        element->m_data.clipRegion = clipRegion;
    };

    Hyprutils::Utils::CScopeGuard x = {[&ctx]() {
        ctx.m_data.surface.reset();
        ctx.m_data.clipBox = {};
    }};

    if (element->m_data.blur) {
        // make a damage region for this window (always in screen / post-renderModif space)
        CRegion texDamage = element->m_data.useProvidedDamage ? element->m_data.damage.copy() : clipScreenDamageToBox(m_renderData, m_renderData.damage, element->m_data.box);

        // While renderTextureInternalWithDamage will clip the blur as well,
        // clipping texDamage here allows blur generation to be optimized.
        if (!element->m_data.clipRegion.empty()) {
            CRegion transformedClip = element->m_data.clipRegion.copy();
            m_renderData.renderModif.applyToRegion(transformedClip);
            texDamage.intersect(transformedClip);
        }

        if (texDamage.empty())
            return;

        element->m_data.damage = texDamage;

        const auto& surface = element->m_data.surface;
        const auto& box     = element->m_data.box;
        CRegion     inverseOpaque;
        if (element->m_data.a >= 1.f && surface && surface->m_current.size.x > 0 && surface->m_current.size.y > 0 && box.width > 0 && box.height > 0) {
            CBox srcBox = {{}, surface->m_current.size};
            if (const auto WLSURF = Desktop::View::CWLSurface::fromResource(surface)) {
                if (const auto WIN = Desktop::View::CWindow::fromView(WLSURF->view()); WIN && WIN->wlSurface() && WIN->wlSurface()->resource() == surface) {
                    if (const auto CROP = WIN->clientGeometryCrop(); CROP && CROP->width > 0 && CROP->height > 0)
                        srcBox = *CROP;
                }
            }
            pixman_box32_t pb = {sc<int>(std::floor(srcBox.x)), sc<int>(std::floor(srcBox.y)), sc<int>(std::ceil(srcBox.x + srcBox.width)),
                                 sc<int>(std::ceil(srcBox.y + srcBox.height))};
            inverseOpaque     = surface->m_current.opaque;
            inverseOpaque.invert(&pb).intersect(srcBox);

            if (inverseOpaque.empty()) {
                element->m_data.blur = false;
                transformClipRegion();
                draw(ctx, element, damage);
                return;
            }

            if (srcBox.x != 0 || srcBox.y != 0)
                inverseOpaque.translate(-srcBox.pos());
            inverseOpaque.scale({box.width / srcBox.width, box.height / srcBox.height});
        } else
            inverseOpaque = {0, 0, box.width, box.height};

        element->m_data.blockBlurOptimization = element->usesLiveBlur(ctx);

        //   vvv TODO: layered blur fbs?
        SP<IFramebuffer> blurredFB;
        CRegion          blurShapeSplitRegion;
        if (element->m_data.blockBlurOptimization.value_or(false)) {
            inverseOpaque.translate(box.pos());
            m_renderData.renderModif.applyToRegion(inverseOpaque);
            inverseOpaque.intersect(element->m_data.damage);
            if (inverseOpaque.empty()) {
                element->m_data.blur = false;
                transformClipRegion();
                draw(ctx, element, damage);
                return;
            }
            auto patternBox = element->m_data.blurPatternBox.value_or(box);
            m_renderData.renderModif.applyToBox(patternBox);
            std::optional<SBlurShape> shape;
            if (!element->m_data.blurShapeInvalid) {
                auto shapeBox = element->m_data.roundingBox.value_or(box);
                m_renderData.renderModif.applyToBox(shapeBox);
                if (std::abs(shapeBox.rot) < 0.0001F)
                    shape = SBlurShape{
                        .box           = shapeBox,
                        .radius        = element->m_data.round.clamped(shapeBox.size()),
                        .roundingPower = element->m_data.roundingPower,
                    };
            }
            CBox liquidBox;
            CBox liquidSurfaceBox;
            CBox blurSurfaceBox = box;
            m_renderData.renderModif.applyToBox(blurSurfaceBox);
            if (element->m_data.liquid) {
                liquidSurfaceBox = blurSurfaceBox;
                liquidBox        = blurSurfaceBox;
            }
            std::vector<SBlurShape> transformedShapes;
            if (element->m_data.useBlurShapes) {
                if (surface && surface->m_current.size.x > 0 && surface->m_current.size.y > 0) {
                    CBox shapeSrcBox = {{}, surface->m_current.size};
                    if (const auto WLSURF = Desktop::View::CWLSurface::fromResource(surface)) {
                        if (const auto WIN = Desktop::View::CWindow::fromView(WLSURF->view()); WIN && WIN->wlSurface() && WIN->wlSurface()->resource() == surface) {
                            if (const auto CROP = WIN->clientGeometryCrop(); CROP && CROP->width > 0 && CROP->height > 0)
                                shapeSrcBox = *CROP;
                        }
                    }
                    const double sx = box.width / shapeSrcBox.width;
                    const double sy = box.height / shapeSrcBox.height;
                    const double sr = 0.5 * (sx + sy);
                    const float  ms = m_renderData.renderModif.combinedScale();
                    CRegion      shapeRegion;
                    transformedShapes.reserve(std::min(element->m_data.blurShapes.size(), MAX_BLUR_SHAPES));
                    for (const auto& sh : element->m_data.blurShapes) {
                        if (transformedShapes.size() >= MAX_BLUR_SHAPES)
                            break;
                        CBox b{box.x + (sh.box.x - shapeSrcBox.x) * sx, box.y + (sh.box.y - shapeSrcBox.y) * sy, sh.box.width * sx, sh.box.height * sy};
                        m_renderData.renderModif.applyToBox(b);
                        if (b.width < 1.0 || b.height < 1.0)
                            continue;
                        transformedShapes.push_back(SBlurShape{
                            .box           = b,
                            .radius        = sh.radius * sc<float>(sr * ms),
                            .roundingPower = sh.roundingPower,
                            .alpha         = sh.alpha,
                        });
                        CBox padded = b.copy().expand(2.0).intersection(blurSurfaceBox);
                        if (padded.width >= 1.0 && padded.height >= 1.0)
                            shapeRegion.add(padded);
                    }
                    blurShapeSplitRegion = shapeRegion;
                    inverseOpaque.intersect(shapeRegion);
                } else {
                    inverseOpaque.clear();
                }

                if (transformedShapes.empty() || inverseOpaque.empty()) {
                    element->m_data.blur = false;
                    transformClipRegion();
                    draw(ctx, element, damage);
                    return;
                }
            } else if (!clipBlurToInputRegion(element->m_data, m_renderData.renderModif, blurSurfaceBox, inverseOpaque, element->m_data.liquid ? &liquidBox : nullptr)) {
                element->m_data.blur = false;
                transformClipRegion();
                draw(ctx, element, damage);
                return;
            }
            const float BLUR_SCALE               = (!element->m_data.liquid && element->m_data.blurMask > 0.F) ? element->m_data.blurMask : element->m_data.blurStrength;
            const float BLUR_STRENGTH            = element->m_data.a * std::clamp(BLUR_SCALE, 0.F, 1.F);
            const bool  WANT_DIRECT_LIQ          = element->m_data.liquid && !element->m_data.blurAlphaMatte && !element->m_data.motionBlur.enabled;
            bool        skippedFinish            = false;
            blurredFB                            = Render::renderer()->blurMainFramebuffer(ctx, BLUR_STRENGTH, inverseOpaque,
                                                                                           {
                                                                                               .patternBox            = patternBox,
                                                                                               .owner                 = element->m_data.blurOwner,
                                                                                               .shape                 = shape,
                                                                                               .blurShapes            = transformedShapes,
                                                                                               .workspacePresentation = element->m_data.workspacePresentation,
                                                                                               .blurVariant           = element->m_data.blurVariant,
                                                                                               .liquid                = element->m_data.liquid,
                                                                                               .liquidMaskCache       = element->m_data.liquidMaskCache,
                                                                                               .liquidSurfaceTex      = element->m_data.tex,
                                                                                               .liquidBox             = liquidBox,
                                                                                               .liquidSurfaceBox      = liquidSurfaceBox,
                                                                                               .liquidVisibleRegion   = &inverseOpaque,
                                                                                               .liquidIgnoreAlpha     = element->m_data.liquidIgnoreAlpha,
                                                                                               .liquidCommitRev       = element->m_data.liquidCommitRev,
                                                                                               .skipFinish            = WANT_DIRECT_LIQ,
                                                                                               .skippedFinishOut      = &skippedFinish,
                                                                                           });
            element->m_data.blurredBG            = blurredFB ? blurredFB->getTexture() : nullptr;
            element->m_data.liquidDirect         = skippedFinish && element->m_data.blurredBG;
            element->m_data.liquidDirectStrength = BLUR_STRENGTH;
            element->m_data.liquidDirectShape    = shape;
            element->m_data.blurShapesRender     = std::move(transformedShapes);
        } else
            element->m_data.blurredBG = Render::renderer()->getBlurTexture(ctx);

        transformClipRegion();
        if (element->m_data.useBlurShapes && !blurShapeSplitRegion.empty() && !m_renderData.renderingTransformedSource && !element->m_data.motionBlur.enabled) {
            const CRegion fullTexDmg = element->m_data.damage.empty() ? damage : element->m_data.damage;
            CRegion       blurDmg    = fullTexDmg.copy().intersect(blurShapeSplitRegion);
            CRegion       nonBlurDmg = fullTexDmg.copy().subtract(blurShapeSplitRegion);
            if (!blurDmg.empty()) {
                element->m_data.damage = blurDmg;
                draw(ctx, element, blurDmg);
            }
            if (!nonBlurDmg.empty()) {
                element->m_data.blur          = false;
                element->m_data.liquid        = false;
                element->m_data.liquidDirect  = false;
                element->m_data.useBlurShapes = false;
                element->m_data.blurredBG.reset();
                element->m_data.damage = nonBlurDmg;
                draw(ctx, element, nonBlurDmg);
            }
        } else {
            draw(ctx, element, damage);
        }
    } else {
        transformClipRegion();
        draw(ctx, element, damage);
    }
}

void IElementRenderer::drawTexMatte(CRenderContext& ctx, WP<CTextureMatteElement> element, const CRegion& damage) {
    if (ctx.m_data.damage.empty())
        return;

    const auto& m_data = element->m_data;
    if (m_data.disableTransformAndModify) {
        ctx.m_data.renderModif.enabled = false;
        draw(ctx, element, damage);
        ctx.m_data.renderModif.enabled = true;
    } else
        draw(ctx, element, damage);
}

static CBox motionBlurSourceBox(const SMotionBlurData& motionBlur, const CBox& outputBox, double padding) {
    if (!motionBlur.enabled || motionBlur.samples < 1)
        return outputBox.intersection(motionBlur.current);

    CBox required;
    bool hasRequired = false;
    for (int i = 0; i < motionBlur.samples; ++i) {
        const double t         = sc<double>(i) / motionBlur.samples;
        const CBox   sampleBox = {
            motionBlur.current.x + (motionBlur.previous.x - motionBlur.current.x) * t,
            motionBlur.current.y + (motionBlur.previous.y - motionBlur.current.y) * t,
            motionBlur.current.w + (motionBlur.previous.w - motionBlur.current.w) * t,
            motionBlur.current.h + (motionBlur.previous.h - motionBlur.current.h) * t,
        };
        const CBox visibleSample = outputBox.intersection(sampleBox);
        if (visibleSample.empty() || sampleBox.w <= 0.0 || sampleBox.h <= 0.0)
            continue;

        const Vector2D scale        = motionBlur.current.size() / sampleBox.size();
        CBox           sourceSample = {
            motionBlur.current.pos() + (visibleSample.pos() - sampleBox.pos()) * scale,
            visibleSample.size() * scale,
        };
        sourceSample.expand(padding);

        if (!hasRequired) {
            required    = sourceSample;
            hasRequired = true;
            continue;
        }

        const double x1 = std::min(required.x, sourceSample.x);
        const double y1 = std::min(required.y, sourceSample.y);
        const double x2 = std::max(required.x + required.w, sourceSample.x + sourceSample.w);
        const double y2 = std::max(required.y + required.h, sourceSample.y + sourceSample.h);
        required        = {x1, y1, x2 - x1, y2 - y1};
    }

    return hasRequired ? required.intersection(motionBlur.current) : CBox{};
}

static bool transformPlanFits(const SWindowTransformPlan& plan, double scale, bool hasMatte) {
    static const auto LIMITS = [] {
        GLint textureSize = 0;
        GLint viewport[2] = {0, 0};
        glGetIntegerv(GL_MAX_TEXTURE_SIZE, &textureSize);
        glGetIntegerv(GL_MAX_VIEWPORT_DIMS, viewport);
        return Vector2D{std::min(textureSize, viewport[0]), std::min(textureSize, viewport[1])};
    }();

    constexpr uint64_t MAX_TRANSFORMER_PIXELS = 64ULL * 1024ULL * 1024ULL;
    uint64_t           totalPixels            = 0;

    const double       canvasPadding = 1.0 / scale;
    const auto         ADD_CANVAS    = [&](const CBox& logicalBox) {
        const CBox canvas = pixelBoxForLogical(logicalBox.copy().expand(canvasPadding), scale);
        if (canvas.empty() || canvas.w > LIMITS.x || canvas.h > LIMITS.y)
            return false;

        const uint64_t pixels = sc<uint64_t>(canvas.w) * sc<uint64_t>(canvas.h);
        if (pixels > MAX_TRANSFORMER_PIXELS - totalPixels)
            return false;

        totalPixels += pixels;
        return true;
    };

    if (!ADD_CANVAS(plan.sourceBox))
        return false;

    for (const auto& stage : plan.stages) {
        if (stage.allocatesOutputBuffer && !ADD_CANVAS(stage.outputBox))
            return false;
    }

    return !hasMatte || totalPixels <= MAX_TRANSFORMER_PIXELS / 2;
}

static std::optional<SSubtreeCacheKey> buildSubtreeCacheKey(const PHLWINDOW& window, const PHLMONITOR& monitor, const CTransformedWindowPassElement::SData& data,
                                                            const CBox& sourceCanvas, DRMFormat format, const NColorManagement::PImageDescription& imageDesc) {
    namespace BH = Render::BackdropHash;

    SSubtreeContentInput input;
    const auto&          pres    = data.workspacePresentation;
    const Vector2D       winPos  = window->position(Desktop::View::IGeometric::GEOMETRIC_CURRENT);
    const Vector2D       winSize = window->size(Desktop::View::IGeometric::GEOMETRIC_CURRENT);

    if (const auto wlSurf = window->wlSurface(); wlSurf && wlSurf->resource()) {
        wlSurf->resource()->breadthfirst(
            [&input](SP<CWLSurfaceResource> surface, const Vector2D& offset, void*) {
                if (!surface || !surface->m_current.texture || surface->m_current.size.x < 1 || surface->m_current.size.y < 1)
                    return;
                input.surfaces.emplace_back(fingerprintSubtreeSurface(surface, offset));
            },
            nullptr);
    }

    const bool isActive     = Desktop::focusState() && Desktop::focusState()->window() == window;
    const bool isFullscreen = Fullscreen::controller() && Fullscreen::controller()->isPresentedFullscreen(window, Fullscreen::FSMODE_FULLSCREEN);
    const bool ruleDecorate = !window->m_ruleApplicator || window->m_ruleApplicator->decorate().valueOrDefault();

    input.windowSize            = winSize;
    input.reportedSize          = window->backend().reportedSize();
    input.canvasLocalOrigin     = ((winPos + pres.workspaceOffset + pres.floatingOffset - monitor->m_position) * monitor->m_scale).round() - sourceCanvas.pos();
    input.currentBoxLocalOrigin = (data.currentBox.pos() * monitor->m_scale).round() - sourceCanvas.pos();

    if (const auto crop = window->clientGeometryCrop(); crop.has_value()) {
        input.hasClientCrop = true;
        input.clientCrop    = *crop;
    }
    input.effectiveClientGeom = window->effectiveClientGeometry();

    input.alpha              = pres.alpha;
    input.fadeAlpha          = pres.fadeAlpha;
    input.dimPercent         = window->presentation().dimPercent();
    input.notRespondingTint  = window->presentation().notRespondingTint();
    input.rounding           = window->presentation().rounding();
    input.surfaceRounding    = window->presentation().surfaceRounding();
    input.roundingPower      = window->presentation().roundingPower();
    input.active             = isActive;
    input.decorated          = ruleDecorate && !window->backend().traits().suggestsNoBorder && !isFullscreen;
    input.fullscreen         = isFullscreen;
    input.opaqueRule         = window->m_ruleApplicator && window->m_ruleApplicator->opaque().valueOrDefault();
    input.rgbxRule           = window->m_ruleApplicator && window->m_ruleApplicator->RGBX().valueOrDefault();
    input.nearestNeighbor    = window->m_ruleApplicator && window->m_ruleApplicator->nearestNeighbor().valueOrDefault();
    input.animatingIn        = window->presentation().animatingIn();
    input.stretchForSizeAnim = window->shouldStretchSurfaceForSizeChange();
    input.sizeAnimating      = window->sizeAnimation() && window->sizeAnimation()->isBeingAnimated();
    input.hasBlur            = data.blur;
    input.needsMatte         = data.blur;
    if (data.blur) {
        input.matteLocalBox      = CBox{data.blurBox.pos() - sourceCanvas.pos(), data.blurBox.size()};
        input.matteRound         = data.blurRound;
        input.matteRoundingPower = data.blurRoundingPower;
    }
    if (imageDesc)
        input.targetImageDescId = imageDesc->id();

    const float               effectiveAlpha = (input.opaqueRule ? 1.F : input.alpha) * input.fadeAlpha;
    SWindowRenderPresentation normPres       = pres;
    normPres.workspaceOffset                 = monitor->m_position - winPos;
    normPres.floatingOffset                  = {};

    const auto fullExtents = window->getFullWindowExtents();
    const auto decos       = window->presentation().decorations();
    input.decorations.reserve(decos.size() + 1);

    {
        uint64_t extHash = BH::SEED;
        BH::mixDouble(extHash, fullExtents.topLeft.x);
        BH::mixDouble(extHash, fullExtents.topLeft.y);
        BH::mixDouble(extHash, fullExtents.bottomRight.x);
        BH::mixDouble(extHash, fullExtents.bottomRight.y);
        input.decorations.push_back(SSubtreeDecorationFingerprint{.type = -1, .stateHash = extHash});
    }

    for (const auto& wd : decos) {
        if (!wd)
            continue;

        const auto type = wd->getDecorationType();
        uint64_t   h    = BH::SEED;
        BH::mix(h, wd->getDecorationFlags());
        const auto posInfo = wd->getPositioningInfo();
        BH::mix(h, sc<uint64_t>(posInfo.policy));
        BH::mix(h, posInfo.edges);
        BH::mix(h, posInfo.priority);
        BH::mix(h, posInfo.reserved ? 1ULL : 0ULL);
        BH::mixDouble(h, posInfo.desiredExtents.topLeft.x);
        BH::mixDouble(h, posInfo.desiredExtents.topLeft.y);
        BH::mixDouble(h, posInfo.desiredExtents.bottomRight.x);
        BH::mixDouble(h, posInfo.desiredExtents.bottomRight.y);

        switch (type) {
            case DECORATION_BORDER: {
                BH::mix(h, sc<uint64_t>(window->presentation().renderBorderSize()));
                BH::mixDouble(h, window->presentation().borderExtent());
                BH::mixGradient(h, CHyprBorderDecoration::colorFor(window, isActive));
                if (g_pMissionControl && g_pMissionControl->shouldRender(monitor))
                    BH::mixDouble(h, g_pMissionControl->currentProgress());
                break;
            }
            case DECORATION_SHADOW: {
                if (const auto shadow = dynamicPointerCast<CHyprDropShadowDecoration>(wd)) {
                    CBox     shadowPhysBox;
                    uint64_t shadowHash = 0;
                    const bool visible  = shadow->peekBackdropFingerprint(monitor, effectiveAlpha, normPres, shadowPhysBox, shadowHash);
                    BH::mix(h, visible ? 1ULL : 0ULL);
                    BH::mix(h, shadowHash);
                }
                break;
            }
            case DECORATION_INNER_GLOW: {
                if (const auto glow = dynamicPointerCast<CHyprInnerGlowDecoration>(wd)) {
                    glow->updateWindow(window);
                    CBox     glowPhysBox;
                    uint64_t glowHash = 0;
                    const bool visible = glow->peekBackdropFingerprint(monitor, effectiveAlpha, normPres, glowPhysBox, glowHash);
                    BH::mix(h, visible ? 1ULL : 0ULL);
                    BH::mix(h, glowHash);
                }
                break;
            }
            case DECORATION_GROUPBAR:
            case DECORATION_CUSTOM:
            default: {
                if (!wd->supportsSubtreeCache())
                    return std::nullopt;
                const auto customHash = wd->subtreeCacheHash(monitor, effectiveAlpha);
                if (!customHash.has_value())
                    return std::nullopt;
                BH::mix(h, *customHash);
                break;
            }
        }

        input.decorations.push_back(SSubtreeDecorationFingerprint{
            .type      = sc<int8_t>(type),
            .stateHash = h,
        });
    }

    return SSubtreeCacheKey{
        .contentHash     = computeSubtreeContentHash(input),
        .targetPixelSize = {std::round(sourceCanvas.w), std::round(sourceCanvas.h)},
        .drmFormat       = format,
        .monitorScale    = monitor->m_scale,
    };
}

void IElementRenderer::deliverCachedSubtreeFeedback(CRenderContext& ctx, PHLWINDOW window, PHLMONITOR monitor) {
    if (ctx.m_blockSurfaceFeedback || !window || !monitor || !window->wlSurface() || !window->wlSurface()->resource())
        return;

    const auto primaryMon          = window->m_monitor.lock();
    const bool isPrimaryOrFallback = !primaryMon || primaryMon == monitor || !primaryMon->m_enabled || !primaryMon->m_dpmsStatus;
    if (!isPrimaryOrFallback)
        return;

    const auto now = Time::steadyNow();
    window->wlSurface()->resource()->breadthfirst(
        [&ctx, &monitor, &now](SP<CWLSurfaceResource> surface, const Vector2D&, void*) {
            if (!surface || !surface->m_current.texture || surface->m_current.size.x < 1 || surface->m_current.size.y < 1)
                return;

            if (monitor->m_deferFrameCallbacks && ctx.m_mode == RENDER_MODE_NORMAL && !ctx.readOnlyEffects()) {
                surface->presentFeedback(now, monitor, false, false);
                surface->takeFrameCallbacks(monitor->m_deferredFrameCallbacks);
            } else {
                surface->presentFeedback(now, monitor);
            }
        },
        nullptr);
}

void IElementRenderer::drawTransformedWindow(CRenderContext& ctx, WP<CTransformedWindowPassElement> element, const CRegion& damage) {
    if (!element || !element->m_data.pass)
        return;

    auto&      renderData = ctx.m_data;
    const auto pMonitor   = renderData.pMonitor;
    if (!pMonitor)
        return;

    const auto      PWINDOW           = element->m_data.window.lock();
    bool            applyTransformers = PWINDOW && !element->m_data.standalone && !element->m_data.renderingSnapshot;
    const CBox      MONITORBOX        = CBox{{}, pMonitor->m_size};

    SMotionBlurData motionBlur         = applyTransformers ? element->m_data.motionBlur : SMotionBlurData{};
    const CBox      visualBox          = applyTransformers ? (motionBlur.enabled ? motionBlur.extents() : element->m_data.transformedBox) : element->m_data.currentBox;
    const bool      HASRENDERMODIFIERS = renderData.renderModif.enabled && !renderData.renderModif.modifs.empty();
    CBox            visibleOutput      = HASRENDERMODIFIERS ? visualBox : visualBox.intersection(MONITORBOX);
    if (visibleOutput.empty())
        return;

    CBox                 transformerOutput = motionBlur.enabled ? motionBlurSourceBox(motionBlur, visibleOutput, 1.0 / pMonitor->m_scale) : visibleOutput;

    SWindowTransformPlan plan;
    if (applyTransformers)
        plan = PWINDOW->effects().transformers()->plan(element->m_data.currentBox, transformerOutput);
    else {
        plan.sourceBox = transformerOutput.intersection(element->m_data.currentBox);
        plan.outputBox = plan.sourceBox;
    }

    GL::CFramebufferBindingGuard bindings{Render::renderer()->glBackend()};
    auto                         state              = ctx.saveDrawState();
    const auto                   renderNestedDirect = [&] {
        renderData.currentWindow = element->m_data.window;
        renderData.surface.reset();
        renderData.clipBox                    = {};
        renderData.renderingTransformedSource = false;
        element->m_data.pass->render(ctx, damage);
    };

    if (plan.sourceBox.empty() || !transformPlanFits(plan, pMonitor->m_scale, element->m_data.blur)) {
        applyTransformers = false;
        motionBlur        = {};
        visibleOutput     = HASRENDERMODIFIERS ? element->m_data.currentBox : element->m_data.currentBox.intersection(MONITORBOX);
        if (visibleOutput.empty())
            return;

        plan           = {};
        plan.sourceBox = visibleOutput;
        plan.outputBox = visibleOutput;
        if (!transformPlanFits(plan, pMonitor->m_scale, element->m_data.blur)) {
            renderNestedDirect();
            return;
        }
    }

    const double                        CANVASPADDING   = 1.0 / pMonitor->m_scale;
    CBox                                SOURCECANVAS    = pixelBoxForLogical(plan.sourceBox.copy().expand(CANVASPADDING), pMonitor->m_scale);
    const auto                          mon             = pMonitor.lock();
    const auto                          sceneResources  = ctx.sceneResources();
    const bool                          canCacheSubtree = mon && sceneResources && element->canCacheSubtree(ctx) && SOURCECANVAS.w >= 1.0 && SOURCECANVAS.h >= 1.0;
    const void*                         cacheOwnerKey   = canCacheSubtree ? element->cacheOwnerKey() : nullptr;

    DRMFormat                           cacheFormat = DRM_FORMAT_ARGB8888;
    NColorManagement::PImageDescription cacheDesc   = pMonitor->m_imageDescription;
    if (canCacheSubtree) {
        if (const auto blurFB = sceneResources->blurFramebuffer(); blurFB && blurFB->m_drmFormat != DRM_FORMAT_INVALID) {
            cacheFormat = blurFB->m_drmFormat;
            if (const auto desc = blurFB->imageDescription())
                cacheDesc = desc;
        } else if (pMonitor->m_drmFormat != DRM_FORMAT_INVALID) {
            cacheFormat = pMonitor->m_drmFormat;
        }
    }

    SSubtreeCacheKey cacheKey;
    SP<IFramebuffer> fb;
    SP<IFramebuffer> matteFB;
    bool             cacheHit     = false;
    bool             storeInCache = false;

    if (canCacheSubtree && cacheOwnerKey) {
        if (const auto cacheKeyOpt = buildSubtreeCacheKey(PWINDOW, mon, element->m_data, SOURCECANVAS, cacheFormat, cacheDesc); cacheKeyOpt.has_value()) {
            cacheKey                  = *cacheKeyOpt;
            const uint64_t frameIndex = sceneResources->subtreeFrameIndex();
            if (auto* cached = sceneResources->subtreeCache().find(cacheOwnerKey, cacheKey, frameIndex)) {
                if (cached->fb && cached->fb->isAllocated() && (!element->m_data.blur || (cached->matteFB && cached->matteFB->isAllocated()))) {
                    fb       = cached->fb;
                    matteFB  = cached->matteFB;
                    cacheHit = true;
                }
            }

            if (!cacheHit) {
                const Vector2D pixelSize = {std::round(SOURCECANVAS.w), std::round(SOURCECANVAS.h)};
                if (sceneResources->subtreeCache().takeReusable(cacheOwnerKey, pixelSize, cacheFormat, element->m_data.blur, fb, matteFB)) {
                    fb->setImageDescription(cacheDesc);
                    if (matteFB)
                        matteFB->setImageDescription(cacheDesc);
                    storeInCache = true;
                } else if (CSubtreeCache::estimateEntryBytes(pixelSize, cacheFormat, element->m_data.blur) <= CSubtreeCache::MAX_BYTES) {
                    const auto allocCachedFB = [&](const char* name) -> SP<IFramebuffer> {
                        auto out = Render::renderer()->createFB(name);
                        if (!out || !out->alloc(sc<int>(pixelSize.x), sc<int>(pixelSize.y), cacheFormat))
                            return nullptr;
                        out->setImageDescription(cacheDesc);
                        return out;
                    };
                    fb      = allocCachedFB("subtree cache");
                    matteFB = element->m_data.blur ? allocCachedFB("subtree cache matte") : nullptr;
                    if (fb && (!element->m_data.blur || matteFB))
                        storeInCache = true;
                    else {
                        fb.reset();
                        matteFB.reset();
                        sceneResources->subtreeCache().invalidate(cacheOwnerKey);
                    }
                } else {
                    sceneResources->subtreeCache().invalidate(cacheOwnerKey);
                }
            }
        } else {
            sceneResources->subtreeCache().invalidate(cacheOwnerKey);
        }
    }

    if (!cacheHit && !storeInCache) {
        fb      = Render::renderer()->getWorkBuffer(ctx, SOURCECANVAS.size());
        matteFB = element->m_data.blur ? Render::renderer()->getWorkBuffer(ctx, SOURCECANVAS.size()) : nullptr;
        if (!fb || (element->m_data.blur && !matteFB)) {
            fb.reset();
            matteFB.reset();

            applyTransformers = false;
            motionBlur        = {};
            plan              = {};
            plan.sourceBox    = MONITORBOX;
            plan.outputBox    = MONITORBOX;
            SOURCECANVAS      = {0, 0, pMonitor->m_transformedSize.x, pMonitor->m_transformedSize.y};
            fb                = Render::renderer()->getWorkBuffer(ctx);
            matteFB           = element->m_data.blur ? Render::renderer()->getWorkBuffer(ctx) : nullptr;
            if (!fb || (element->m_data.blur && !matteFB)) {
                renderNestedDirect();
                return;
            }
        }
    }

    const CRegion  CANVASDAMAGE      = CRegion{0, 0, sc<int>(SOURCECANVAS.w), sc<int>(SOURCECANVAS.h)};
    const Vector2D CANVASTRANSLATION = -SOURCECANVAS.pos();
    const auto     transformWindowFB = [&](const SWindowTransformBuffer& in) {
        if (!applyTransformers)
            return in;

        return PWINDOW->effects().transformers()->transform(ctx, in, plan,
                                                            SWindowTransformContext{
                                                                .currentBox        = element->m_data.currentBox,
                                                                .inputBox          = plan.sourceBox,
                                                                .outputBox         = plan.outputBox,
                                                                .monitor           = pMonitor,
                                                                .standalone        = element->m_data.standalone,
                                                                .renderingSnapshot = element->m_data.renderingSnapshot,
                                                            });
    };

    SWindowTransformBuffer last;
    if (cacheHit) {
        deliverCachedSubtreeFeedback(ctx, PWINDOW, mon);
        GL::CFramebufferBindingGuard transformBindings{Render::renderer()->glBackend()};
        auto                         transformState = ctx.saveDrawState();
        renderData.renderModif                      = {};
        last                                        = transformWindowFB({.framebuffer = fb, .box = SOURCECANVAS});
    } else {
        GL::CFramebufferBindingGuard passBindings{Render::renderer()->glBackend()};
        auto                         passState = ctx.saveDrawState();
        Render::renderer()->bindFB(ctx, fb);

        renderData.currentWindow = element->m_data.window;
        renderData.surface.reset();
        renderData.clipBox         = {};
        renderData.damage          = CANVASDAMAGE;
        renderData.transformDamage = false;
        renderData.fbSize          = SOURCECANVAS.size();
        Render::renderer()->setProjectionType(ctx, RPT_EXPORT);

        Render::renderer()->draw(ctx, CClearPassElement::SClearData{CHyprColor(0, 0, 0, 0)});

        renderData.renderModif = {};
        renderData.renderModif.modifs.emplace_back(std::make_pair<>(SRenderModifData::eRenderModifType::RMOD_TYPE_TRANSLATE, CANVASTRANSLATION));
        renderData.noSimplify                 = true;
        renderData.renderingTransformedSource = true;
        element->m_data.pass->render(ctx, CANVASDAMAGE);

        renderData.renderModif = {};
        last                   = transformWindowFB({.framebuffer = fb, .box = SOURCECANVAS});
    }

    SP<IFramebuffer>     blurAlphaMatteFB;
    SP<Render::ITexture> blurAlphaMatte;
    if (matteFB) {
        SWindowTransformBuffer matteLast;
        if (cacheHit) {
            GL::CFramebufferBindingGuard matteBindings{Render::renderer()->glBackend()};
            auto                         matteState = ctx.saveDrawState();
            renderData.renderModif                  = {};
            matteLast                               = transformWindowFB({.framebuffer = matteFB, .box = SOURCECANVAS});
        } else {
            GL::CFramebufferBindingGuard matteBindings{Render::renderer()->glBackend()};
            auto                         matteState = ctx.saveDrawState();
            Render::renderer()->bindFB(ctx, matteFB);

            renderData.currentWindow = element->m_data.window;
            renderData.surface.reset();
            renderData.clipBox         = {};
            renderData.damage          = CANVASDAMAGE;
            renderData.transformDamage = false;
            renderData.fbSize          = SOURCECANVAS.size();
            Render::renderer()->setProjectionType(ctx, RPT_EXPORT);

            Render::renderer()->draw(ctx, CClearPassElement::SClearData{CHyprColor(0, 0, 0, 1)});

            renderData.renderModif = {};
            renderData.renderModif.modifs.emplace_back(std::make_pair<>(SRenderModifData::eRenderModifType::RMOD_TYPE_TRANSLATE, CANVASTRANSLATION));

            renderData.noSimplify                 = true;
            renderData.renderingTransformedSource = true;

            Render::renderer()->draw(ctx,
                                     CRectPassElement::SRectData{
                                         .box           = element->m_data.blurBox,
                                         .color         = CHyprColor(1, 1, 1, 1),
                                         .round         = element->m_data.blurRound,
                                         .roundingPower = element->m_data.blurRoundingPower,
                                     },
                                     CANVASDAMAGE);

            renderData.renderModif = {};
            matteLast              = transformWindowFB({.framebuffer = matteFB, .box = SOURCECANVAS});
        }

        if (last.framebuffer && matteLast.framebuffer && matteLast.framebuffer->getTexture() && matteLast.success == last.success && matteLast.box == last.box &&
            matteLast.framebuffer->getTexture()->m_size == last.framebuffer->getTexture()->m_size) {
            blurAlphaMatteFB = matteLast.framebuffer;
            blurAlphaMatte   = matteLast.framebuffer->getTexture();
        }
    }

    if (storeInCache && cacheOwnerKey)
        sceneResources->subtreeCache().store(cacheOwnerKey, cacheKey, fb, matteFB, sceneResources->subtreeFrameIndex());

    if (!last.framebuffer || !last.framebuffer->getTexture())
        return;

    const CBox EXPECTEDOUTPUT = plan.stages.empty() ? SOURCECANVAS : pixelBoxForLogical(plan.stages.back().outputBox.copy().expand(CANVASPADDING), pMonitor->m_scale);
    if (!last.success || last.box != EXPECTEDOUTPUT)
        motionBlur = {};

    CBox outputBox = last.box;
    if (motionBlur.enabled) {
        motionBlur.previous.scale(pMonitor->m_scale);
        motionBlur.current.scale(pMonitor->m_scale);
        motionBlur.source          = motionBlur.current;
        motionBlur.sourceTexOrigin = last.box.pos();
        motionBlur.sourceTexSize   = last.framebuffer->getTexture()->m_size;
        outputBox                  = pixelBoxForLogical(visibleOutput, pMonitor->m_scale);
    }

    CTexPassElement::SRenderData data;
    data.tex                   = last.framebuffer->getTexture();
    data.box                   = outputBox;
    data.a                     = 1.F;
    data.motionBlur            = motionBlur;
    data.workspacePresentation = element->m_data.workspacePresentation;

    CRegion outputRegion{outputBox};
    renderData.renderModif.applyToRegion(outputRegion);
    const CRegion drawDamage = damage.copy().intersect(outputRegion);
    data.damage              = drawDamage;
    data.useProvidedDamage   = true;

    if (element->m_data.blur && blurAlphaMatte) {
        data.blur             = true;
        data.forceBlurBlend   = true;
        data.blurPatternBox   = element->m_data.blurBox;
        data.blurShapeInvalid = true;
        data.liveBlurOverride = element->m_data.blurUsesLive;
        data.blurOwner        = element->m_data.window;
        data.blurA            = element->m_data.blurA;
        data.blurAlphaMatte   = blurAlphaMatte;
        data.discardMode      = 0;
    }

    (void)blurAlphaMatteFB;
    Render::renderer()->draw(ctx, data, drawDamage);
}

void IElementRenderer::drawCustom(CRenderContext& ctx, WP<IPassElement> element, const CRegion& damage) {
    const auto& elements = element->draw(ctx);
    for (const auto& el : elements) {
        drawElement(ctx, el, damage);
    }
}
