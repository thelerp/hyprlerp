#include "CHyprInnerGlowDecoration.hpp"
#include "../../desktop/view/window/WindowPresentation.hpp"

#include <algorithm>
#include <cmath>
#include "../BackdropHash.hpp"

#include "../../config/ConfigValue.hpp"
#include "../../desktop/state/FocusState.hpp"
#include "../../desktop/view/window/Window.hpp"
#include "../pass/InnerGlowPassElement.hpp"
#include "../Renderer.hpp"
#include "../WindowRenderPresentation.hpp"
#include "../OpenGL.hpp"
#include "../../output/Damage.hpp"

CHyprInnerGlowDecoration::CHyprInnerGlowDecoration(PHLWINDOW pWindow) : IHyprWindowDecoration(pWindow), m_window(pWindow) {
    ;
}

eDecorationType CHyprInnerGlowDecoration::getDecorationType() {
    return DECORATION_INNER_GLOW;
}

SDecorationPositioningInfo CHyprInnerGlowDecoration::getPositioningInfo() {
    SDecorationPositioningInfo info;
    info.policy = DECORATION_POSITION_ABSOLUTE;
    info.edges  = DECORATION_EDGE_BOTTOM | DECORATION_EDGE_LEFT | DECORATION_EDGE_RIGHT | DECORATION_EDGE_TOP;
    return info;
}

void CHyprInnerGlowDecoration::onPositioningReply(const SDecorationPositioningReply& reply) {
    updateWindow(m_window.lock());
}

uint64_t CHyprInnerGlowDecoration::getDecorationFlags() {
    return DECORATION_NON_SOLID;
}

std::string CHyprInnerGlowDecoration::getDisplayName() {
    return "Inner Glow";
}

void CHyprInnerGlowDecoration::initializeAnimations() {
    m_gradient.initializeAnimations(m_window.lock(), self(), "fadeGlow", "glowangle");
}

void CHyprInnerGlowDecoration::updateState() {
    static auto PGLOWCOL         = CConfigValue<Config::IComplexConfigValue>("decoration:glow:color");
    static auto PGLOWCOLINACTIVE = CConfigValue<Config::IComplexConfigValue>("decoration:glow:color_inactive");

    const auto  PWINDOW = m_window.lock();
    if (!PWINDOW)
        return;

    const auto TRAITS = PWINDOW->backend().traits();
    if (TRAITS.overrideRedirect || TRAITS.suggestsNoBorder) {
        m_gradient.setTarget(Config::CGradientValueData{CHyprColor(0, 0, 0, 0)}, false);
        return;
    }

    auto* const GLOWCOL         = sc<Config::CGradientValueData*>(PGLOWCOL.ptr());
    auto* const GLOWCOLINACTIVE = sc<Config::CGradientValueData*>(PGLOWCOLINACTIVE.ptr());
    if (PWINDOW == Desktop::focusState()->window()) {
        m_gradient.setTarget(*GLOWCOL);
        return;
    }

    m_gradient.setTarget(PGLOWCOLINACTIVE.setByUser() ? *GLOWCOLINACTIVE : *GLOWCOL);
}

void CHyprInnerGlowDecoration::onWindowMap() {
    m_gradient.onWindowMap();
}

void CHyprInnerGlowDecoration::onWindowFocus() {
    m_gradient.onWindowFocus();
}

void CHyprInnerGlowDecoration::damageEntire() {
    static auto PGLOW     = CConfigValue<Config::BOOL>("decoration:glow:enabled");
    static auto PGLOWSIZE = CConfigValue<Config::INTEGER>("decoration:glow:range");

    if (!*PGLOW)
        return;

    const auto PWINDOW = m_window.lock();
    if (!validMapped(PWINDOW))
        return;

    CBox       windowBox = PWINDOW->getWindowMainSurfaceBox();

    const auto PWORKSPACE = PWINDOW->presentation().workspace();
    if (PWORKSPACE && PWORKSPACE->m_renderOffset->isBeingAnimated() && !(PWINDOW->m_state & Desktop::View::WINDOW_STATE_PINNED))
        windowBox.translate(PWORKSPACE->m_renderOffset->value());
    windowBox.translate(PWINDOW->presentation().floatingOffset());

    CRegion      glowRegion(windowBox);
    const double glowSize  = std::max(0.0, sc<double>(*PGLOWSIZE));
    const double maxRadius = sc<double>(PWINDOW->presentation().surfaceRounding().max());
    const double inset     = std::ceil(glowSize + std::max(maxRadius, glowSize / 6.0) + 2.0);
    if (windowBox.width > 2.0 * inset && windowBox.height > 2.0 * inset)
        glowRegion.subtract(windowBox.copy().expand(-inset));

    Monitor::Damage::region(glowRegion);
}

void CHyprInnerGlowDecoration::updateWindow(PHLWINDOW pWindow) {
    const auto PWINDOW = m_window.lock();
    m_lastWindowPos    = PWINDOW->position(Desktop::View::IGeometric::GEOMETRIC_CURRENT);
    m_lastWindowSize   = PWINDOW->size(Desktop::View::IGeometric::GEOMETRIC_CURRENT);
}

void CHyprInnerGlowDecoration::draw(Render::CRenderContext& ctx, PHLMONITOR pMonitor, float const& a, const Render::SWindowRenderPresentation& presentation) {
    static auto PGLOW = CConfigValue<Config::BOOL>("decoration:glow:enabled");
    if (!*PGLOW)
        return;

    const auto SELF = dynamicPointerCast<CHyprInnerGlowDecoration>(self());
    if (!SELF)
        return;

    CInnerGlowPassElement::SInnerGlowData data;
    data.deco         = SELF;
    data.window       = m_window;
    data.a            = a;
    data.presentation = presentation;
    Render::IHyprRenderer::addPassElement(ctx, makeUnique<CInnerGlowPassElement>(data));
}

bool CHyprInnerGlowDecoration::peekBackdropFingerprint(PHLMONITOR pMonitor, float a, const Render::SWindowRenderPresentation& presentation, CBox& outPhysBox,
                                                       uint64_t& outHash) const {
    static auto PGLOW      = CConfigValue<Config::INTEGER>("decoration:glow:enabled");
    static auto PGLOWSIZE  = CConfigValue<Config::INTEGER>("decoration:glow:range");
    static auto PGLOWPOWER = CConfigValue<Config::INTEGER>("decoration:glow:render_power");
    if (!*PGLOW || !pMonitor)
        return false;

    const auto PWINDOW = m_window.lock();
    if (!validMapped(PWINDOW) || !PWINDOW->m_ruleApplicator->decorate().valueOrDefault() || PWINDOW->m_ruleApplicator->noGlow().valueOrDefault() ||
        (PWINDOW->isSelfFramedCSD() && !PWINDOW->m_ruleApplicator->noGlow().hasValue()))
        return false;

    CBox windowBox = {m_lastWindowPos.x, m_lastWindowPos.y, m_lastWindowSize.x, m_lastWindowSize.y};
    windowBox.translate(-pMonitor->m_position + presentation.workspaceOffset + presentation.floatingOffset);
    windowBox.scale(pMonitor->m_scale).round();
    if (windowBox.width < 1 || windowBox.height < 1)
        return false;

    outPhysBox = windowBox;

    const auto ROUNDING      = PWINDOW->presentation().surfaceRounding();
    const auto ROUNDINGPOWER = PWINDOW->presentation().roundingPower();
    const auto GLOWPOWER     = std::clamp(sc<int>(*PGLOWPOWER), 1, 4);

    namespace BH = Render::BackdropHash;
    uint64_t h   = 0x474c4f57ULL;
    BH::mixBox(h, windowBox);
    BH::mixRadii(h, ROUNDING);
    BH::mixFloat(h, ROUNDINGPOWER);
    BH::mix(h, sc<uint64_t>(*PGLOWSIZE));
    BH::mix(h, sc<uint64_t>(GLOWPOWER));
    BH::mixFloat(h, a);
    BH::mixAnimatedGradient(h, m_gradient.renderState());
    outHash = h;
    return true;
}

std::optional<CBox> CHyprInnerGlowDecoration::boundingBoxLogical(PHLMONITOR pMonitor, const Render::SWindowRenderPresentation& presentation) const {
    static auto PGLOW = CConfigValue<Config::BOOL>("decoration:glow:enabled");
    if (!*PGLOW || !pMonitor)
        return CBox{};

    const auto PWINDOW = m_window.lock();
    if (!validMapped(PWINDOW) || !PWINDOW->m_ruleApplicator->decorate().valueOrDefault() || PWINDOW->m_ruleApplicator->noGlow().valueOrDefault() ||
        (PWINDOW->isSelfFramedCSD() && !PWINDOW->m_ruleApplicator->noGlow().hasValue()))
        return CBox{};

    CBox windowBox = {m_lastWindowPos.x, m_lastWindowPos.y, m_lastWindowSize.x, m_lastWindowSize.y};
    windowBox.translate(-pMonitor->m_position + presentation.workspaceOffset + presentation.floatingOffset);
    if (windowBox.width < 1 || windowBox.height < 1)
        return CBox{};

    return windowBox.expand(2.0).round();
}

void CHyprInnerGlowDecoration::render(Render::CRenderContext& ctx, PHLMONITOR pMonitor, float const& a, const Render::SWindowRenderPresentation& presentation) {
    static auto PGLOW = CConfigValue<Config::BOOL>("decoration:glow:enabled");
    if (!*PGLOW || !visible())
        return;

    const auto PWINDOW = m_window.lock();

    if (!validMapped(PWINDOW))
        return;

    const auto ROUNDING      = PWINDOW->presentation().surfaceRounding();
    const auto ROUNDINGPOWER = PWINDOW->presentation().roundingPower();

    CBox       windowBox = {m_lastWindowPos.x, m_lastWindowPos.y, m_lastWindowSize.x, m_lastWindowSize.y};
    windowBox.translate(-pMonitor->m_position + presentation.workspaceOffset + presentation.floatingOffset);
    windowBox.scale(pMonitor->m_scale).round();

    if (windowBox.width < 1 || windowBox.height < 1)
        return;

    static auto PGLOWSIZE  = CConfigValue<Config::INTEGER>("decoration:glow:range");
    static auto PGLOWPOWER = CConfigValue<Config::INTEGER>("decoration:glow:render_power");
    const auto  GLOWSIZE   = sc<int>(*PGLOWSIZE);
    const auto  GLOWPOWER  = std::clamp(sc<int>(*PGLOWPOWER), 1, 4);

    const auto  GRADIENT = m_gradient.renderState();

    ctx.m_data.currentWindow = m_window;

    Render::renderer()->blend(true);

    if (GRADIENT.transitioning)
        drawGlowInternal(ctx, windowBox, ROUNDING * pMonitor->m_scale, ROUNDINGPOWER, GLOWSIZE * pMonitor->m_scale, GRADIENT.previous, GRADIENT.current, GRADIENT.progress,
                         GLOWPOWER, a);
    else
        drawGlowInternal(ctx, windowBox, ROUNDING * pMonitor->m_scale, ROUNDINGPOWER, GLOWSIZE * pMonitor->m_scale, GRADIENT.current, GLOWPOWER, a);

    ctx.m_data.currentWindow.reset();
}

void CHyprInnerGlowDecoration::drawGlowInternal(Render::CRenderContext& ctx, const CBox& box, Math::SCornerRadii round, float roundingPower, int range,
                                                const Config::CGradientValueData& grad, int glowPower, float a) {
    if (box.w < 1 || box.h < 1)
        return;
    Render::renderer()->blend(true);
    ctx.m_data.currentWindow = m_window;
    Render::renderer()->drawGlow(ctx, box, round, roundingPower, range, grad, glowPower, a);
    ctx.m_data.currentWindow.reset();
}

void CHyprInnerGlowDecoration::drawGlowInternal(Render::CRenderContext& ctx, const CBox& box, Math::SCornerRadii round, float roundingPower, int range,
                                                const Config::CGradientValueData& grad1, const Config::CGradientValueData& grad2, float lerp, int glowPower, float a) {
    if (box.w < 1 || box.h < 1)
        return;
    Render::renderer()->blend(true);
    ctx.m_data.currentWindow = m_window;
    Render::renderer()->drawGlow(ctx, box, round, roundingPower, range, grad1, grad2, lerp, glowPower, a);
    ctx.m_data.currentWindow.reset();
}

eDecorationLayer CHyprInnerGlowDecoration::getDecorationLayer() {
    return DECORATION_LAYER_OVER;
}

bool CHyprInnerGlowDecoration::visible() {
    static auto PENABLED = CConfigValue<Config::BOOL>("decoration:glow:enabled");
    return *PENABLED && m_window->m_ruleApplicator->decorate().valueOrDefault() && !m_window->m_ruleApplicator->noGlow().valueOrDefault() &&
        (!m_window->isSelfFramedCSD() || m_window->m_ruleApplicator->noGlow().hasValue());
}
