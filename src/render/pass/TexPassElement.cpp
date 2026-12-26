#include "TexPassElement.hpp"
#include "../BlurPolicy.hpp"
#include "../../helpers/MotionBlur.hpp"
#include "../Renderer.hpp"
#include <cmath>

CBox SMotionBlurData::extents() const {
    if (!enabled)
        return current;

    return MotionBlur::extents(previous, current);
}

CTexPassElement::CTexPassElement(const SRenderData& data) : m_data(data) {
    ;
}

CTexPassElement::CTexPassElement(CTexPassElement::SRenderData&& data) : m_data(std::move(data)) {
    ;
}

bool CTexPassElement::needsLiveBlur(Render::CRenderContext& ctx) {
    return usesLiveBlur(ctx);
}

bool CTexPassElement::needsPrecomputeBlur(Render::CRenderContext& ctx) {
    return m_data.blur && !usesLiveBlur(ctx);
}

bool CTexPassElement::usesLiveBlur(Render::CRenderContext& ctx) {
    // Pass planning caches its results; an element may be queried with a different context.
    if (m_data.liveBlurOverride.has_value())
        return m_data.blur && *m_data.liveBlurOverride;

    if (m_data.blur && Render::BlurPolicy::requiresLiveBlur(false, m_data.liquid, m_data.useBlurShapes, m_data.blurMask, m_data.blurVariant, m_data.blurStrength))
        return true;

    return m_data.blur &&
        (m_data.blockBlurOptimization.value_or(false) || !Render::renderer()->shouldUseNewBlurOptimizations(ctx, m_data.currentLS.lock(), m_data.blurOwner.lock()));
}

std::optional<CBox> CTexPassElement::boundingBox(Render::CRenderContext& ctx) {
    CBox box = m_data.motionBlur.enabled ? m_data.motionBlur.extents() : m_data.box;
    if (!m_data.clipBox.empty())
        box = box.intersection(m_data.clipBox);
    if (!m_data.clipRegion.empty())
        box = box.intersection(m_data.clipRegion.getExtents());

    if (!ctx.m_data.pMonitor || ctx.m_data.pMonitor->m_scale <= 0.F)
        return std::nullopt;

    return box.scale(1.0 / ctx.m_data.pMonitor->m_scale);
}

CRegion CTexPassElement::opaqueRegion(Render::CRenderContext& ctx) {
    if (!ctx.m_data.pMonitor || ctx.m_data.pMonitor->m_scale <= 0.F || m_data.box.empty() || m_data.box.rot != 0.F)
        return {};
    if (m_data.a < 1.F || m_data.overallA < 1.F || m_data.blur || m_data.liquid || m_data.useBlurShapes || m_data.discardActive || m_data.motionBlur.enabled)
        return {};
    if (!m_data.clipBox.empty() || !m_data.clipRegion.empty() || m_data.roundingBox.has_value())
        return {};
    if (!m_data.tex || !m_data.tex->m_opaque)
        return {};
    if (m_data.round.max() > 0.F)
        return {};

    const double invScale = 1.0 / ctx.m_data.pMonitor->m_scale;
    const double x1       = std::ceil(m_data.box.x * invScale);
    const double y1       = std::ceil(m_data.box.y * invScale);
    const double x2       = std::floor((m_data.box.x + m_data.box.w) * invScale);
    const double y2       = std::floor((m_data.box.y + m_data.box.h) * invScale);
    if (x2 <= x1 || y2 <= y1)
        return {};

    return CBox{x1, y1, x2 - x1, y2 - y1};
}

void CTexPassElement::discard(Render::CRenderContext& ctx) {
    ;
}
