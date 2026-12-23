#include "BorderPassElement.hpp"
#include "../Context.hpp"
#include "../../output/Monitor.hpp"
#include <algorithm>
#include <cmath>

CBorderPassElement::CBorderPassElement(const CBorderPassElement::SBorderData& data_) : m_data(data_) {
    ;
}

bool CBorderPassElement::needsLiveBlur(Render::CRenderContext& ctx) {
    return false;
}

bool CBorderPassElement::needsPrecomputeBlur(Render::CRenderContext& ctx) {
    return false;
}

std::optional<CBox> CBorderPassElement::boundingBox(Render::CRenderContext& ctx) {
    if (!ctx.m_data.pMonitor || m_data.box.empty() || ctx.m_data.pMonitor->m_scale <= 0.F || (ctx.m_data.renderModif.enabled && !ctx.m_data.renderModif.modifs.empty()))
        return std::nullopt;

    const double pad = std::ceil(sc<double>(m_data.borderSize) * ctx.m_data.pMonitor->m_scale) + 2.0;
    return m_data.box.copy().expand(pad).scale(1.F / ctx.m_data.pMonitor->m_scale).round();
}

std::optional<CBox> CBorderPassElement::hollowInterior(Render::CRenderContext& ctx) {
    if (!ctx.m_data.pMonitor || m_data.box.empty() || std::abs(m_data.box.rot) >= 1e-5 || ctx.m_data.pMonitor->m_scale <= 0.F ||
        (ctx.m_data.renderModif.enabled && !ctx.m_data.renderModif.modifs.empty()))
        return std::nullopt;

    const double scale      = ctx.m_data.pMonitor->m_scale;
    const double borderPx   = std::ceil(sc<double>(std::max(0, m_data.borderSize)) * scale);
    const double maxCornerR = std::ceil(std::max(sc<double>(m_data.round.max()) + borderPx, sc<double>(m_data.outerRound.max())));
    const double insetPx    = borderPx + maxCornerR + 3.0;
    if (m_data.box.width <= 2.0 * insetPx || m_data.box.height <= 2.0 * insetPx)
        return std::nullopt;

    const CBox   innerPhys = m_data.box.copy().expand(-insetPx);
    const double x1        = std::ceil(innerPhys.x / scale);
    const double y1        = std::ceil(innerPhys.y / scale);
    const double x2        = std::floor((innerPhys.x + innerPhys.width) / scale);
    const double y2        = std::floor((innerPhys.y + innerPhys.height) / scale);
    if (x2 <= x1 || y2 <= y1)
        return std::nullopt;

    return CBox{x1, y1, x2 - x1, y2 - y1};
}
