#include "SurfacePassElement.hpp"
#include "../../desktop/rule/BlurRuleEffects.hpp"
#include "../OpenGL.hpp"
#include "../../desktop/view/WLSurface.hpp"
#include "../../desktop/view/LayerSurface.hpp"
#include "../../desktop/view/window/Window.hpp"
#include "../../protocols/core/Compositor.hpp"
#include "../../protocols/DRMSyncobj.hpp"
#include "../../managers/input/InputManager.hpp"
#include "../../layout/LayoutManager.hpp"
#include "../Renderer.hpp"
#include "../SurfaceGeometry.hpp"

#include <hyprutils/math/Box.hpp>
#include <hyprutils/math/Vector2D.hpp>
#include <hyprutils/utils/ScopeGuard.hpp>
#include <cmath>
using namespace Hyprutils::Utils;

static bool isInteractiveResize(const PHLWINDOW& window) {
    if (!window || !g_layoutManager || !g_layoutManager->dragController())
        return false;

    const auto TARGET = g_layoutManager->dragController()->target();
    return TARGET && TARGET->window() == window && g_layoutManager->dragController()->mode() == MBIND_RESIZE;
}

static std::optional<CBox> activeStretchCrop(const CSurfacePassElement::SRenderData& data) {
    if (data.popup || !data.pWindow || !data.pWindow->sizeAnimation() || !data.pWindow->sizeAnimation()->isBeingAnimated())
        return std::nullopt;

    if (isInteractiveResize(data.pWindow))
        return std::nullopt;

    const auto CROP = data.pWindow->clientGeometryCrop();
    if (!CROP.has_value() || CROP->w < 1 || CROP->h < 1 || data.w < 1 || data.h < 1)
        return std::nullopt;

    if (CROP->w == data.w && CROP->h == data.h)
        return std::nullopt;

    return CROP;
}

static Vector2D stretchedSubsurfaceOrigin(const CSurfacePassElement::SRenderData& data, const CBox& crop) {
    const Vector2D K           = {data.w / crop.w, data.h / crop.h};
    const Vector2D CROP_ORIGIN = crop.pos() - data.pWindow->backend().geometry().box.pos();
    return CROP_ORIGIN + ((data.localPos - CROP_ORIGIN) * K);
}

CSurfacePassElement::CSurfacePassElement(const CSurfacePassElement::SRenderData& data_) : m_data(data_) {
    ;
}

CBox CSurfacePassElement::getTexBox() {
    if (m_texBoxCached)
        return m_cachedTexBox;

    const double outputX = -m_data.pMonitor->m_position.x, outputY = -m_data.pMonitor->m_position.y;

    const bool   INTERACTIVERESIZEINPROGRESS = isInteractiveResize(m_data.pWindow);
    auto         PSURFACE                    = Desktop::View::CWLSurface::fromResource(m_data.surface);
    const auto   CROP                        = m_data.pWindow ? m_data.pWindow->clientGeometryCrop() : std::nullopt;
    const auto   STRETCH_CROP                = activeStretchCrop(m_data);

    CBox         windowBox;
    auto         localPos = m_data.localPos;
    if (m_data.surface && m_data.mainSurface) {
        windowBox = {sc<int>(outputX) + m_data.pos.x + m_data.localPos.x, sc<int>(outputY) + m_data.pos.y + m_data.localPos.y, m_data.w, m_data.h};

        // however, if surface buffer w / h < box, we need to adjust them
        const auto PWINDOW = PSURFACE ? Desktop::View::CWindow::fromView(PSURFACE->view()) : nullptr;

        if (CROP.has_value()) {
            if (!STRETCH_CROP.has_value()) {
                windowBox.width  = std::min(CROP->w, m_data.w);
                windowBox.height = std::min(CROP->h, m_data.h);
            }
        } else if (PSURFACE && !PSURFACE->m_fillIgnoreSmall && PSURFACE->small() /* guarantees PWINDOW */) {
            const auto CORRECT  = PSURFACE->correctSmallVec();
            const auto SIZE     = PSURFACE->resource()->m_current.size;
            const auto REPORTED = PWINDOW->backend().reportedSize();

            if (!INTERACTIVERESIZEINPROGRESS) {
                windowBox.translate(CORRECT);

                const auto REALSIZE = PWINDOW->size(Desktop::View::IGeometric::GEOMETRIC_CURRENT);
                windowBox.width     = SIZE.x * (REALSIZE.x / REPORTED.x);
                windowBox.height    = SIZE.y * (REALSIZE.y / REPORTED.y);
            } else {
                windowBox.width  = SIZE.x;
                windowBox.height = SIZE.y;
            }
        }
    } else { //  here we clamp to 2, these might be some tiny specks

        const auto SURFSIZE = m_data.surface->m_current.size;

        if (STRETCH_CROP.has_value()) {
            const Vector2D K             = {m_data.w / STRETCH_CROP->w, m_data.h / STRETCH_CROP->h};
            const Vector2D SCALED_ORIGIN = stretchedSubsurfaceOrigin(m_data, *STRETCH_CROP);
            localPos                     = SCALED_ORIGIN;
            windowBox = {sc<int>(outputX) + m_data.pos.x + SCALED_ORIGIN.x, sc<int>(outputY) + m_data.pos.y + SCALED_ORIGIN.y, std::max(sc<double>(SURFSIZE.x) * K.x, 2.0),
                         std::max(sc<double>(SURFSIZE.y) * K.y, 2.0)};
        } else {
            windowBox = {sc<int>(outputX) + m_data.pos.x + m_data.localPos.x, sc<int>(outputY) + m_data.pos.y + m_data.localPos.y, std::max(sc<float>(SURFSIZE.x), 2.F),
                         std::max(sc<float>(SURFSIZE.y), 2.F)};
            if (m_data.pWindow && m_data.squishOversized && !m_data.popup) {
                const auto SCALE = Render::windowSubsurfaceScale(m_data.pWindow);
                localPos         = m_data.localPos * SCALE;
                windowBox.translate(localPos - m_data.localPos);
                windowBox.w *= SCALE.x;
                windowBox.h *= SCALE.y;
            }
        }
    }

    if (m_data.squishOversized) {
        if (localPos.x + windowBox.width > m_data.w)
            windowBox.width = m_data.w - localPos.x;
        if (localPos.y + windowBox.height > m_data.h)
            windowBox.height = m_data.h - localPos.y;
    }

    m_cachedTexBox = windowBox;
    m_texBoxCached = true;

    return m_cachedTexBox;
}

bool CSurfacePassElement::needsLiveBlur(Render::CRenderContext& ctx) {
    if (!m_data.popup && m_data.surfaceCounter > 0 && !m_data.subsurfaceBlur)
        return false;

    auto        PSURFACE = Desktop::View::CWLSurface::fromResource(m_data.surface);

    const float ALPHA = m_data.alpha * m_data.fadeAlpha * (PSURFACE ? PSURFACE->m_alphaModifier * PSURFACE->m_overallOpacity : 1.F);
    const bool  BLUR  = m_data.blur && (!m_data.texture || !m_data.texture->m_opaque || ALPHA < 1.F);

    if (!m_data.pLS && !m_data.pWindow)
        return BLUR;

    if (m_data.popup)
        return BLUR;

    if (m_data.useBlurShapes && m_data.blurShapes.empty())
        return false;

    const bool NEWOPTIM   = g_pHyprRenderer->shouldUseNewBlurOptimizations(ctx, m_data.pLS, m_data.pWindow);
    const bool FORCE_LIVE = m_data.blockBlurOptimization || m_data.liquid || m_data.useBlurShapes || m_data.blurMask > 0.F || m_data.blurVariant.has_value() || m_data.blurStrength < 0.999F;

    return BLUR && (FORCE_LIVE || !NEWOPTIM);
}

bool CSurfacePassElement::needsPrecomputeBlur(Render::CRenderContext& ctx) {
    if (!m_data.popup && m_data.surfaceCounter > 0 && !m_data.subsurfaceBlur)
        return false;

    if (m_data.useBlurShapes && m_data.blurShapes.empty())
        return false;

    auto        PSURFACE = Desktop::View::CWLSurface::fromResource(m_data.surface);

    const float ALPHA = m_data.alpha * m_data.fadeAlpha * (PSURFACE ? PSURFACE->m_alphaModifier * PSURFACE->m_overallOpacity : 1.F);
    const bool  BLUR  = m_data.blur && (!m_data.texture || !m_data.texture->m_opaque || ALPHA < 1.F);

    if (!m_data.pLS && !m_data.pWindow)
        return BLUR;

    if (m_data.popup)
        return false;

    const bool NEWOPTIM   = g_pHyprRenderer->shouldUseNewBlurOptimizations(ctx, m_data.pLS, m_data.pWindow);
    const bool FORCE_LIVE = m_data.blockBlurOptimization || m_data.liquid || m_data.useBlurShapes || m_data.blurMask > 0.F || m_data.blurVariant.has_value() || m_data.blurStrength < 0.999F;

    return BLUR && NEWOPTIM && !FORCE_LIVE;
}

std::optional<CBox> CSurfacePassElement::boundingBox(Render::CRenderContext& ctx) {
    return getTexBox();
}

CRegion CSurfacePassElement::liveBlurRegion(Render::CRenderContext& ctx) {
    const CBox TEX_BOX = getTexBox();
    if (TEX_BOX.width < 1.0 || TEX_BOX.height < 1.0)
        return {};

    if (m_data.useBlurShapes) {
        if (m_data.blurShapes.empty() || !m_data.surface || m_data.surface->m_current.size.x <= 0 || m_data.surface->m_current.size.y <= 0)
            return {};
        const Vector2D scale = TEX_BOX.size() / m_data.surface->m_current.size;
        CRegion        roi;
        for (const auto& sh : m_data.blurShapes) {
            CBox b = {
                TEX_BOX.x + sh.box.x * scale.x,
                TEX_BOX.y + sh.box.y * scale.y,
                sh.box.width * scale.x,
                sh.box.height * scale.y,
            };
            b.expand(2.0);
            b = b.intersection(TEX_BOX);
            if (b.width >= 1.0 && b.height >= 1.0)
                roi.add(b);
        }
        return roi;
    }

    // Clip blur_input_region layers to their padded input region so hidden/click-through areas don't break occlusion.
    if (m_data.pLS && Desktop::Rule::BlurEffects::layerBlurInputRegion(m_data.pLS->m_ruleApplicator.get()) && m_data.surface && !m_data.surface->m_current.inputIsInfinite &&
        m_data.surface->m_current.size.x > 0 && m_data.surface->m_current.size.y > 0) {
        if (!m_data.surface->m_current.input.empty()) {
            CRegion roi = m_data.surface->m_current.input;
            roi.expand(72.0);
            roi.intersect(0, 0, m_data.surface->m_current.size.x, m_data.surface->m_current.size.y);
            roi.scale(TEX_BOX.size() / m_data.surface->m_current.size);
            roi.translate(TEX_BOX.pos());
            roi.intersect(TEX_BOX);
            return roi;
        }
        if (m_data.liquidMaskCache && m_data.liquidMaskCache->valid && m_data.pMonitor && m_data.pMonitor->m_scale > 0.F) {
            CBox cached = m_data.liquidMaskCache->renderBox.copy().scale(1.0 / m_data.pMonitor->m_scale).intersection(TEX_BOX);
            return (cached.width >= 1.0 && cached.height >= 1.0) ? CRegion{cached} : CRegion{};
        }
        return {};
    }

    auto        PSURFACE = Desktop::View::CWLSurface::fromResource(m_data.surface);
    const float ALPHA    = m_data.alpha * m_data.fadeAlpha * (PSURFACE ? PSURFACE->m_alphaModifier * PSURFACE->m_overallOpacity : 1.F);
    if (m_data.blurMask <= 0.F && ALPHA >= 1.F && m_data.surface && m_data.surface->m_current.size.x > 0 && m_data.surface->m_current.size.y > 0) {
        CBox srcBox = {{}, m_data.surface->m_current.size};
        if (m_data.mainSurface && m_data.pWindow) {
            if (const auto CROP = m_data.pWindow->clientGeometryCrop(); CROP && CROP->width > 0 && CROP->height > 0)
                srcBox = *CROP;
        }
        pixman_box32_t pb  = {sc<int>(std::floor(srcBox.x)), sc<int>(std::floor(srcBox.y)), sc<int>(std::ceil(srcBox.x + srcBox.width)),
                              sc<int>(std::ceil(srcBox.y + srcBox.height))};
        CRegion        inv = m_data.surface->m_current.opaque;
        inv.invert(&pb).intersect(srcBox);
        if (inv.empty())
            return {};
        if (srcBox.x != 0 || srcBox.y != 0)
            inv.translate(-srcBox.pos());
        inv.scale(TEX_BOX.size() / srcBox.size());
        inv.translate(TEX_BOX.pos());
        inv.intersect(TEX_BOX);
        return inv;
    }

    return CRegion{TEX_BOX};
}

CRegion CSurfacePassElement::opaqueRegion(Render::CRenderContext& ctx) {
    auto        PSURFACE = Desktop::View::CWLSurface::fromResource(m_data.surface);

    const float ALPHA = m_data.alpha * m_data.fadeAlpha * (PSURFACE ? PSURFACE->m_alphaModifier * PSURFACE->m_overallOpacity : 1.F);

    if (ALPHA < 1.F)
        return {};

    const auto opaqueBox = [this](CBox box) -> CBox {
        box.expand(-std::max(0.F, m_data.rounding.max()));

        // Only claim fully covered logical pixels, after all fractional transforms.
        const double left = std::ceil(box.x), top = std::ceil(box.y);
        const double right = std::floor(box.x + box.w), bottom = std::floor(box.y + box.h);
        if (right > left && bottom > top)
            return {left, top, right - left, bottom - top};
        return {};
    };

    const auto projectOpaqueRects = [&](const CBox& srcBox) -> CRegion {
        if (srcBox.w <= 0 || srcBox.h <= 0)
            return {};

        const auto texBox = getTexBox();
        const auto scale  = texBox.size() / srcBox.size();
        auto       rects  = m_data.surface->m_current.opaque.getRects();
        size_t     count  = 0;
        for (const auto& rect : rects) {
            auto box = CBox(rect.x1, rect.y1, rect.x2 - rect.x1, rect.y2 - rect.y1).intersection(srcBox);
            if (box.empty())
                continue;

            box = opaqueBox(box.translate(-srcBox.pos()).scale(scale).translate(texBox.pos()));
            if (box.empty())
                continue;

            rects[count++] = {
                .x1 = sc<int32_t>(box.x),
                .y1 = sc<int32_t>(box.y),
                .x2 = sc<int32_t>(box.x + box.w),
                .y2 = sc<int32_t>(box.y + box.h),
            };
        }

        if (count == 0)
            return {};

        pixman_region32_t opaque = {};
        const bool        valid  = pixman_region32_init_rects(&opaque, rects.data(), sc<int>(count));
        CScopeGuard       cleanup{[&opaque] { pixman_region32_fini(&opaque); }};
        return valid ? CRegion{&opaque} : CRegion{};
    };

    if (m_data.surface && m_data.mainSurface && m_data.pWindow) {
        if (const auto CROP = m_data.pWindow->clientGeometryCrop(); CROP.has_value() && CROP->w > 0 && CROP->h > 0)
            return projectOpaqueRects(*CROP);
    }

    if (m_data.surface && m_data.surface->m_current.size == Vector2D{m_data.w, m_data.h})
        return projectOpaqueRects(CBox{{}, {m_data.w, m_data.h}});

    return m_data.texture && m_data.texture->m_opaque ? CRegion{opaqueBox(*boundingBox(ctx))} : CRegion{};
}

CRegion CSurfacePassElement::visibleRegion(Render::CRenderContext& ctx, bool& cancel) {
    auto PSURFACE = Desktop::View::CWLSurface::fromResource(m_data.surface);
    if (!PSURFACE)
        return {};

    const auto& bufferSize = m_data.surface->m_current.bufferSize;

    auto        visibleRegion = PSURFACE->m_visibleRegion.copy();
    if (visibleRegion.empty())
        return {};

    visibleRegion.intersect(CBox(Vector2D(), bufferSize));

    if (visibleRegion.empty()) {
        cancel = true;
        return visibleRegion;
    }

    // deal with any rounding errors that might come from scaling
    visibleRegion.expand(1);

    auto uvTL = ctx.m_data.primarySurfaceUVTopLeft;
    auto uvBR = ctx.m_data.primarySurfaceUVBottomRight;

    if (uvTL == Vector2D(-1, -1))
        uvTL = Vector2D(0, 0);

    if (uvBR == Vector2D(-1, -1))
        uvBR = Vector2D(1, 1);

    visibleRegion.translate(-uvTL * bufferSize);

    auto texBox = getTexBox();
    texBox.scale(m_data.pMonitor->m_scale);
    texBox.round();

    visibleRegion.scale((Vector2D(1, 1) / (uvBR - uvTL)) * (texBox.size() / bufferSize));
    visibleRegion.translate(texBox.pos());

    return visibleRegion;
}

void CSurfacePassElement::discard(Render::CRenderContext& ctx) {
    if (!ctx.m_blockSurfaceFeedback) {
        LOG(Log::TRACE, "discard for invisible surface");
        m_data.surface->presentFeedback(m_data.when, m_data.pMonitor->m_self.lock(), true);
    }
}
