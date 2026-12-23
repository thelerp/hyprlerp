#include "TransformedWindowPassElement.hpp"
#include "../Context.hpp"
#include "../SceneResources.hpp"
#include "../decorations/IHyprWindowDecoration.hpp"
#include "../../desktop/view/window/Window.hpp"
#include "../../desktop/view/window/WindowPresentation.hpp"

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

CRegion CTransformedWindowPassElement::opaqueRegion(Render::CRenderContext& ctx) {
    return {};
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
    // (e.g. tab/hover/lock state changes), so bypass subtree caching when they are attached.
    for (const auto& wd : window->presentation().decorations()) {
        if (!wd)
            continue;
        const auto type = wd->getDecorationType();
        if (type != DECORATION_BORDER && type != DECORATION_SHADOW && type != DECORATION_INNER_GLOW)
            return false;
    }

    return true;
}
