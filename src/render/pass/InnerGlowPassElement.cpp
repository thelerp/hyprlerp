#include "InnerGlowPassElement.hpp"
#include "../Context.hpp"
#include "../decorations/CHyprInnerGlowDecoration.hpp"
#include "../../config/ConfigValue.hpp"
#include "../../desktop/view/window/Window.hpp"
#include "../../desktop/view/window/WindowPresentation.hpp"
#include "../../output/Monitor.hpp"
#include <algorithm>
#include <cmath>

CInnerGlowPassElement::CInnerGlowPassElement(const CInnerGlowPassElement::SInnerGlowData& data_) : m_data(data_) {
    ;
}

bool CInnerGlowPassElement::needsLiveBlur(Render::CRenderContext& ctx) {
    return false;
}

bool CInnerGlowPassElement::needsPrecomputeBlur(Render::CRenderContext& ctx) {
    return false;
}

std::optional<CBox> CInnerGlowPassElement::boundingBox(Render::CRenderContext& ctx) {
    if (!ctx.m_data.pMonitor || (ctx.m_data.renderModif.enabled && !ctx.m_data.renderModif.modifs.empty()))
        return std::nullopt;

    const auto deco = m_data.deco.lock();
    if (!deco)
        return CBox{};

    return deco->boundingBoxLogical(ctx.m_data.pMonitor.lock(), m_data.presentation);
}

std::optional<CBox> CInnerGlowPassElement::hollowInterior(Render::CRenderContext& ctx) {
    static auto PGLOW     = CConfigValue<Config::BOOL>("decoration:glow:enabled");
    static auto PGLOWSIZE = CConfigValue<Config::INTEGER>("decoration:glow:range");
    if (!*PGLOW || !ctx.m_data.pMonitor || (ctx.m_data.renderModif.enabled && !ctx.m_data.renderModif.modifs.empty()))
        return std::nullopt;

    const auto PWINDOW = m_data.window.lock();
    if (!validMapped(PWINDOW))
        return std::nullopt;

    CBox windowBox = PWINDOW->getWindowMainSurfaceBox();
    windowBox.translate(m_data.presentation.workspaceOffset + m_data.presentation.floatingOffset - ctx.m_data.pMonitor->m_position);

    const double glowSize  = std::max(0.0, sc<double>(*PGLOWSIZE));
    const double maxRadius = sc<double>(PWINDOW->presentation().surfaceRounding().max());
    const double inset     = std::ceil(glowSize + std::max(maxRadius, glowSize / 6.0) + 3.0);
    if (windowBox.width <= 2.0 * inset || windowBox.height <= 2.0 * inset)
        return std::nullopt;

    const double x1 = std::ceil(windowBox.x + inset);
    const double y1 = std::ceil(windowBox.y + inset);
    const double x2 = std::floor(windowBox.x + windowBox.width - inset);
    const double y2 = std::floor(windowBox.y + windowBox.height - inset);
    if (x2 <= x1 || y2 <= y1)
        return std::nullopt;

    return CBox{x1, y1, x2 - x1, y2 - y1};
}
