#include "RectPassElement.hpp"
#include "../OcclusionCull.hpp"
#include "../Renderer.hpp"
#include <cmath>

CRectPassElement::CRectPassElement(const CRectPassElement::SRectData& data_) : m_data(data_) {
    ;
}

bool CRectPassElement::needsLiveBlur(Render::CRenderContext& ctx) {
    return m_data.color.a < 1.F && m_data.blur && (!m_data.xray || Render::renderer()->blurProviderRequiresLiveBlur());
}

bool CRectPassElement::needsPrecomputeBlur(Render::CRenderContext& ctx) {
    return m_data.color.a < 1.F && m_data.xray && m_data.blur && !Render::renderer()->blurProviderRequiresLiveBlur();
}

std::optional<CBox> CRectPassElement::boundingBox(Render::CRenderContext& ctx) {
    CBox box = m_data.box;
    if (!m_data.clipBox.empty())
        box = box.intersection(m_data.clipBox);
    if (!ctx.m_data.pMonitor || ctx.m_data.pMonitor->m_scale <= 0.F)
        return std::nullopt;

    return box.scale(1.0 / ctx.m_data.pMonitor->m_scale);
}

CRegion CRectPassElement::opaqueRegion(Render::CRenderContext& ctx) {
    if (m_data.color.a < 1.F || m_data.box.w <= 0.0 || m_data.box.h <= 0.0 || m_data.box.rot != 0.F)
        return CRegion{};

    const float  scale    = ctx.m_data.pMonitor && ctx.m_data.pMonitor->m_scale > 0.F ? ctx.m_data.pMonitor->m_scale : 1.F;
    const double invScale = 1.0 / scale;

    const double bx1 = std::ceil(m_data.box.x * invScale);
    const double by1 = std::ceil(m_data.box.y * invScale);
    const double bx2 = std::floor((m_data.box.x + m_data.box.w) * invScale);
    const double by2 = std::floor((m_data.box.y + m_data.box.h) * invScale);
    if (bx2 <= bx1 || by2 <= by1)
        return CRegion{};

    const CBox inner{bx1, by1, bx2 - bx1, by2 - by1};
    CRegion    rg{inner};
    Render::subtractRoundedCorners(rg, inner, m_data.round.clamped(m_data.box.size()), scale, 0.0);

    if (!m_data.clipBox.empty()) {
        const double cx1 = std::ceil(m_data.clipBox.x * invScale);
        const double cy1 = std::ceil(m_data.clipBox.y * invScale);
        const double cx2 = std::floor((m_data.clipBox.x + m_data.clipBox.w) * invScale);
        const double cy2 = std::floor((m_data.clipBox.y + m_data.clipBox.h) * invScale);
        if (cx2 <= cx1 || cy2 <= cy1)
            return CRegion{};
        rg.intersect(CBox{cx1, cy1, cx2 - cx1, cy2 - cy1});
    }

    return rg;
}
