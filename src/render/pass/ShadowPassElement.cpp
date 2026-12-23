#include "ShadowPassElement.hpp"
#include "../Context.hpp"
#include "../decorations/CHyprDropShadowDecoration.hpp"
#include "../decorations/titlebar/TitleBar.hpp"
#include "../../config/ConfigValue.hpp"
#include "../../desktop/view/window/Window.hpp"
#include "../../desktop/view/window/WindowPresentation.hpp"
#include "../../output/Monitor.hpp"
#include <cmath>

CShadowPassElement::CShadowPassElement(const CShadowPassElement::SShadowData& data_) : m_data(data_) {
    ;
}

bool CShadowPassElement::needsLiveBlur(Render::CRenderContext& ctx) {
    return false;
}

bool CShadowPassElement::needsPrecomputeBlur(Render::CRenderContext& ctx) {
    return false;
}

std::optional<CBox> CShadowPassElement::boundingBox(Render::CRenderContext& ctx) {
    if (!ctx.m_data.pMonitor || (ctx.m_data.renderModif.enabled && !ctx.m_data.renderModif.modifs.empty()))
        return std::nullopt;

    const auto deco = m_data.deco.lock();
    if (!deco)
        return CBox{};

    return deco->boundingBoxLogical(ctx.m_data.pMonitor.lock(), m_data.presentation);
}

std::optional<CBox> CShadowPassElement::hollowInterior(Render::CRenderContext& ctx) {
    static auto PSHADOWSHARP = CConfigValue<Config::BOOL>("decoration:shadow:sharp");
    if (*PSHADOWSHARP || !ctx.m_data.pMonitor || (ctx.m_data.renderModif.enabled && !ctx.m_data.renderModif.modifs.empty()))
        return std::nullopt;

    const auto PWINDOW = m_data.window.lock();
    if (!PWINDOW)
        return std::nullopt;

    const auto WINDOWBOX = PWINDOW->surfaceLogicalBox();
    if (!WINDOWBOX.has_value())
        return std::nullopt;

    CBox               innerBox     = WINDOWBOX.value();
    Math::SCornerRadii logicalRadii = PWINDOW->presentation().surfaceRounding();
    TitleBarDecor::CTitleBar::expandOpaqueCutout(PWINDOW, m_data.a, innerBox, logicalRadii);
    innerBox.translate(m_data.presentation.workspaceOffset + m_data.presentation.floatingOffset - ctx.m_data.pMonitor->m_position);

    const double inset = std::ceil(sc<double>(logicalRadii.max())) + 2.0;
    if (innerBox.width <= 2.0 * inset || innerBox.height <= 2.0 * inset)
        return std::nullopt;

    const double x1 = std::ceil(innerBox.x + inset);
    const double y1 = std::ceil(innerBox.y + inset);
    const double x2 = std::floor(innerBox.x + innerBox.width - inset);
    const double y2 = std::floor(innerBox.y + innerBox.height - inset);
    if (x2 <= x1 || y2 <= y1)
        return std::nullopt;

    return CBox{x1, y1, x2 - x1, y2 - y1};
}
