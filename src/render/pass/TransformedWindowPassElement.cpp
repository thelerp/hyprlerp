#include "TransformedWindowPassElement.hpp"
#include "../Context.hpp"
#include "../SceneResources.hpp"
#include "../decorations/IHyprWindowDecoration.hpp"
#include "../transformer/MotionBlurTransformer.hpp"
#include "../transformer/TransformerList.hpp"
#include "../../desktop/rule/windowRule/WindowRuleApplicator.hpp"
#include "../../desktop/view/window/Window.hpp"
#include "../../desktop/view/window/WindowEffectsController.hpp"
#include "../../desktop/view/window/WindowPresentation.hpp"

#include <algorithm>
#include <cmath>

CTransformedWindowPassElement::CTransformedWindowPassElement(CTransformedWindowPassElement::SData&& data) : m_data(std::move(data)) {
    ;
}

bool CTransformedWindowPassElement::needsLiveBlur(Render::CRenderContext& ctx) {
    return (m_data.blur && m_data.blurUsesLive) || (m_data.pass && m_data.pass->needsLiveBlur(ctx));
}

bool CTransformedWindowPassElement::needsPrecomputeBlur(Render::CRenderContext& ctx) {
    return (m_data.blur && !m_data.blurUsesLive) || (m_data.pass && m_data.pass->needsPrecomputeBlur(ctx));
}

std::optional<CBox> CTransformedWindowPassElement::boundingBox(Render::CRenderContext& ctx) {
    if (m_data.motionBlur.enabled)
        return m_data.motionBlur.extents();

    return m_data.transformedBox.empty() ? m_data.currentBox : m_data.transformedBox;
}

CRegion CTransformedWindowPassElement::erodeOpaqueRegion(const CRegion& baseOpaque, const SBoxExtents& inset) {
    if (baseOpaque.empty())
        return {};

    const int32_t padL = sc<int32_t>(std::ceil(std::max(0.0, inset.topLeft.x)));
    const int32_t padT = sc<int32_t>(std::ceil(std::max(0.0, inset.topLeft.y)));
    const int32_t padR = sc<int32_t>(std::ceil(std::max(0.0, inset.bottomRight.x)));
    const int32_t padB = sc<int32_t>(std::ceil(std::max(0.0, inset.bottomRight.y)));

    const CBox    ext = baseOpaque.copy().getExtents();
    const int32_t x1  = sc<int32_t>(std::ceil(ext.x)) + padL;
    const int32_t y1  = sc<int32_t>(std::ceil(ext.y)) + padT;
    const int32_t x2  = sc<int32_t>(std::floor(ext.x + ext.w)) - padR;
    const int32_t y2  = sc<int32_t>(std::floor(ext.y + ext.h)) - padB;
    if (x2 <= x1 || y2 <= y1)
        return {};

    CRegion        result{CBox{sc<double>(x1), sc<double>(y1), sc<double>(x2 - x1), sc<double>(y2 - y1)}};
    pixman_box32_t extPb{
        .x1 = sc<int32_t>(std::floor(ext.x)),
        .y1 = sc<int32_t>(std::floor(ext.y)),
        .x2 = sc<int32_t>(std::ceil(ext.x + ext.w)),
        .y2 = sc<int32_t>(std::ceil(ext.y + ext.h)),
    };

    CRegion inv = baseOpaque.copy();
    inv.invert(&extPb);
    if (!inv.empty()) {
        inv.forEachRect([&](const auto& r) {
            const int32_t sx1 = r.x1 - padR;
            const int32_t sy1 = r.y1 - padB;
            const int32_t sx2 = r.x2 + padL;
            const int32_t sy2 = r.y2 + padT;
            if (sx2 > sx1 && sy2 > sy1)
                result.subtract(CBox{sc<double>(sx1), sc<double>(sy1), sc<double>(sx2 - sx1), sc<double>(sy2 - sy1)});
        });
    }

    return result;
}

CRegion CTransformedWindowPassElement::opaqueRegion(Render::CRenderContext& ctx) {
    if (!m_data.pass || m_data.blur || m_data.standalone || m_data.renderingSnapshot)
        return {};

    if (ctx.m_data.renderModif.enabled && !ctx.m_data.renderModif.modifs.empty())
        return {};

    if (m_data.currentBox.empty() || std::abs(m_data.currentBox.rot) >= 1e-5)
        return {};

    if (m_data.workspacePresentation.fadeAlpha < 1.F)
        return {};

    if (needsLiveBlur(ctx) || needsPrecomputeBlur(ctx))
        return {};

    const auto window = m_data.window.lock();
    if (!window)
        return {};

    const bool  opaqueRule     = window->m_ruleApplicator && window->m_ruleApplicator->opaque().valueOrDefault();
    const float effectiveAlpha = (opaqueRule ? 1.F : m_data.workspacePresentation.alpha) * m_data.workspacePresentation.fadeAlpha;
    if (effectiveAlpha < 1.F)
        return {};

    const auto& transformers = window->effects().transformers();
    if (!transformers)
        return {};

    const auto insetOpt = transformers->inscribedOpaqueInset(m_data.currentBox);
    if (!insetOpt.has_value())
        return {};

    SBoxExtents totalInset = *insetOpt;

    if (m_data.motionBlur.enabled) {
        if (std::abs(m_data.motionBlur.previous.w - m_data.motionBlur.current.w) > 1e-3 || std::abs(m_data.motionBlur.previous.h - m_data.motionBlur.current.h) > 1e-3)
            return {};

        const auto* mb       = transformers->get<Render::CMotionBlurTransformer>();
        const bool  mbActive = mb && mb->active() && mb->state(false).has_value();
        if (!mbActive) {
            const Vector2D delta = m_data.motionBlur.current.pos() - m_data.motionBlur.previous.pos();
            if (std::abs(delta.x) >= 1e-3 || std::abs(delta.y) >= 1e-3) {
                totalInset.topLeft.x += std::ceil(std::max(0.0, -delta.x)) + 2.0;
                totalInset.topLeft.y += std::ceil(std::max(0.0, -delta.y)) + 2.0;
                totalInset.bottomRight.x += std::ceil(std::max(0.0, delta.x)) + 2.0;
                totalInset.bottomRight.y += std::ceil(std::max(0.0, delta.y)) + 2.0;
            }
        }
    }

    if (!transformers->empty() || m_data.motionBlur.enabled) {
        totalInset.topLeft.x     = std::max(totalInset.topLeft.x, 2.0);
        totalInset.topLeft.y     = std::max(totalInset.topLeft.y, 2.0);
        totalInset.bottomRight.x = std::max(totalInset.bottomRight.x, 2.0);
        totalInset.bottomRight.y = std::max(totalInset.bottomRight.y, 2.0);
    }

    const CRegion baseOpaque = m_data.pass->combinedOpaqueRegion(ctx);
    if (baseOpaque.empty())
        return {};

    return erodeOpaqueRegion(baseOpaque, totalInset);
}

bool CTransformedWindowPassElement::disableSimplification(Render::CRenderContext& ctx) {
    return ctx.m_data.renderModif.enabled && !ctx.m_data.renderModif.modifs.empty();
}

const void* CTransformedWindowPassElement::cacheOwnerKey() const {
    const auto window = m_data.window.lock();
    return window.get();
}

bool CTransformedWindowPassElement::canCacheSubtree(Render::CRenderContext& ctx) const {
    if (!m_data.pass || m_data.standalone || m_data.renderingSnapshot)
        return false;

    if (ctx.m_renderingSnapshot || ctx.readOnlyEffects())
        return false;

    const auto& resources = ctx.sceneResources();
    if (!resources || resources->isolated())
        return false;

    const auto window = m_data.window.lock();
    if (!window || !window->wlSurface() || !window->wlSurface()->resource())
        return false;

    // Never cache subtrees whose nested pass samples screen-dependent blur backdrops.
    // Outer window blur (m_data.blur) is applied during final composite via matteFB.
    if (m_data.pass->needsLiveBlur(ctx) || m_data.pass->needsPrecomputeBlur(ctx))
        return false;

    // Groupbars and custom/toolkit decorations can redraw independently of main-surface commits
    // unless they opt into subtree cache hashing.
    for (const auto& wd : window->presentation().decorations()) {
        if (!wd)
            continue;
        const auto type = wd->getDecorationType();
        if (type != DECORATION_BORDER && type != DECORATION_SHADOW && type != DECORATION_INNER_GLOW && !wd->supportsSubtreeCache())
            return false;
    }

    return true;
}
