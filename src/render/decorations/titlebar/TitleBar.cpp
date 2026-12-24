#include "TitleBar.hpp"
#include "../../../output/Damage.hpp"
#include "DecorStyle.hpp"
#include "WindowMath.hpp"

#include "../../../animation/AnimationManager.hpp"
#include "../../../desktop/rule/windowRule/WindowRuleApplicator.hpp"
#include "../../../desktop/state/FocusState.hpp"
#include "../../../desktop/view/window/Window.hpp"
#include "../../../desktop/view/window/WindowGeometry.hpp"
#include "../../../desktop/view/window/WindowPresentation.hpp"
#include "../../../layout/LayoutManager.hpp"
#include "../../../layout/space/Space.hpp"
#include "../../../layout/target/Target.hpp"
#include "../../../fullscreen/FullscreenController.hpp"
#include "../../Renderer.hpp"
#include "../DecorationPositioner.hpp"

#include <algorithm>

using namespace TitleBarDecor;

namespace {
    bool isFullscreen(PHLWINDOW window) {
        return window && Fullscreen::controller()->getFullscreenModes(window).internal == Fullscreen::FSMODE_FULLSCREEN;
    }

    bool isMaximized(PHLWINDOW window) {
        return window && Fullscreen::controller()->getFullscreenModes(window).internal == Fullscreen::FSMODE_MAXIMIZED;
    }
}

CTitleBar::CTitleBar(PHLWINDOW window) : IHyprWindowDecoration(window), m_window(window) {
    m_above = goesAbove();
    Animation::mgr()->createAnimation(m_above ? 1.F : 0.F, m_roll, Style::rollOut(), window, AVARDAMAGE_NONE);
    Animation::mgr()->createAnimation(0.F, m_reveal, Style::fade(), window, AVARDAMAGE_NONE);
    Animation::mgr()->createAnimation(0.F, m_hover, Style::hover(), window, AVARDAMAGE_NONE);
    Animation::mgr()->createAnimation(0.F, m_focus, Style::fade(), window, AVARDAMAGE_NONE);
    Animation::mgr()->createAnimation(Style::system(), m_color, Style::fade(), window, AVARDAMAGE_NONE);

    const auto damage = [this](auto) { damageEntire(); };
    // Rolling changes reserved extents above the window so the shadow tracks it.
    m_roll->setUpdateCallback([this](auto) { reposition(); });
    m_reveal->setUpdateCallback(damage);
    m_hover->setUpdateCallback(damage);
    m_focus->setUpdateCallback(damage);
    m_color->setUpdateCallback(damage);

    listen();
}

CTitleBar* CTitleBar::of(PHLWINDOW window) {
    if (!window)
        return nullptr;
    for (const auto& deco : window->presentation().decorations())
        if (const auto bar = dynamic_cast<CTitleBar*>(deco.get()))
            return bar;
    return nullptr;
}

bool CTitleBar::wanted(PHLWINDOW window) {
    if (!window)
        return false;
    if (forcedFor(window))
        return true;
    const auto& backend = window->backend();
    if (backend.isX11()) {
        const auto traits = backend.traits();
        return !traits.overrideRedirect && !traits.suggestsNoBorder && !traits.suggestsNoTitleBar && !backend.clientDecorated();
    }
    return !backend.clientDecorated();
}

bool CTitleBar::hiddenFor(PHLWINDOW window) {
    return window && hasState() && std::ranges::contains(state().hiddenFor, window->metadata().appID());
}

bool CTitleBar::forcedFor(PHLWINDOW window) {
    return window && hasState() && std::ranges::contains(state().forcedFor, window->metadata().appID());
}

bool CTitleBar::decorated() const {
    const auto w = m_window.lock();
    return validMapped(w) && w->m_ruleApplicator->decorate().valueOrDefault() && !hiddenFor(w);
}

bool CTitleBar::goesAbove() const {
    const auto w = m_window.lock();
    return w && w->isFloating() && decorated() && !isFullscreen(w);
}

bool CTitleBar::above() const {
    return m_roll->value() > 0;
}

bool CTitleBar::shown() const {
    return decorated() && (above() || (hasState() && state().revealed.lock() == m_window.lock()));
}

SDecorationPositioningInfo CTitleBar::getPositioningInfo() {
    const auto w = m_window.lock();
    m_above      = goesAbove() || (Style::always() && decorated() && w && !isFullscreen(w));

    SDecorationPositioningInfo info;
    info.policy   = DECORATION_POSITION_STICKY;
    info.priority = 10005; // inside the border
    if (!Style::bars() || !decorated()) {
        info.edges          = 0;
        info.reserved       = false;
        info.desiredExtents = {{0.0, 0.0}, {0.0, 0.0}};
        return info;
    }
    if (m_above || above()) {
        // Reserve only once fully rolled out so rolling never resizes a tile or maximized window.
        info.edges          = DECORATION_EDGE_TOP;
        info.reserved       = m_above && m_roll->value() >= 1;
        info.desiredExtents = {{0.0, Style::height() * m_roll->value()}, {0.0, 0.0}};
    } else
        info.edges = DECORATION_EDGE_TOP | DECORATION_EDGE_BOTTOM | DECORATION_EDGE_LEFT | DECORATION_EDGE_RIGHT;
    return info;
}

void CTitleBar::onPositioningReply(const SDecorationPositioningReply&) {}

void CTitleBar::reposition() {
    if (Render::decorationPositioner())
        Render::decorationPositioner()->repositionDeco(this);
    damageEntire();
    const auto w = m_window.lock();
    if (isMaximized(w) && w->layoutTarget() && w->layoutTarget()->space())
        w->layoutTarget()->space()->recalculate();
}

void CTitleBar::placeUnderGrab(const Vector2D& pointer) {
    const auto w      = m_window.lock();
    const auto target = w ? w->layoutTarget() : nullptr;
    if (!target || !w->isFloating() || !Fullscreen::controller()->isFullscreen(w) || !hasState())
        return;
    Fullscreen::controller()->setFullscreenMode(w, Fullscreen::FSMODE_NONE, Fullscreen::FSMODE_NONE);
    const auto size = target->lastFloatingSize();
    if (size.x <= 0 || size.y <= 0)
        return;
    const auto grab = state().grab;
    Layout::mgr()->setTargetGeom({pointer.x - grab.x * size.x, pointer.y - grab.y + Style::height(), size.x, size.y}, target);
    target->warpPositionSize();
}

void CTitleBar::keepOnScreen() {
    const auto w      = m_window.lock();
    const auto target = w ? w->layoutTarget() : nullptr;
    if (!m_above || !target || !target->space() || Fullscreen::controller()->isFullscreen(w) || Layout::mgr()->dragController()->target() == target)
        return;

    const auto area     = target->space()->workArea(true);
    const auto contract = Desktop::View::WindowGeometry::boxes(*w, Desktop::View::IGeometric::GEOMETRIC_GOAL);
    const auto topExt   = std::max(contract.reservedExtents.topLeft.y, sc<double>(Style::height()));
    auto       box      = target->position();
    const auto top      = area.y + topExt;
    if (box.y >= top)
        return;
    box.h = std::min(box.h, area.y + area.h - top);
    box.y = top;
    Layout::mgr()->setTargetGeom(box, target);
}

CBox CTitleBar::windowBox() const {
    const auto w = m_window.lock();
    if (!validMapped(w))
        return {};
    const Vector2D wsOffset = w->m_workspace ? w->m_workspace->m_renderOffset->value() : Vector2D{};
    return Desktop::View::WindowGeometry::presentedContentBox(*w, wsOffset);
}

CBox CTitleBar::barBox() const {
    if (!validMapped(m_window.lock()))
        return {};
    const auto win = windowBox();
    const auto box = WindowMath::barBox({win.x, win.y, win.w, win.h}, above(), Style::height(), m_roll->value());
    return {box.x, box.y, box.w, box.h};
}

CBox CTitleBar::buttonBox(int button) const {
    const auto                   bar = barBox();
    const WindowMath::BarMetrics metrics{Style::height(), Style::button(), Style::gap(), Style::inset(), Style::buttonsRight()};
    const auto                   box = WindowMath::buttonBox({bar.x, bar.y, bar.w, bar.h}, metrics, button);
    return {box.x, box.y, box.w, box.h};
}

CBox CTitleBar::edgeBox() const {
    const auto win = windowBox();
    return {win.x, win.y - Style::height(), win.w, Style::height() + Style::edge()};
}

bool CTitleBar::onBar(const Vector2D& pos) const {
    return decorated() && (barBox().containsPoint(pos) || revealsAt(pos));
}

bool CTitleBar::revealsAt(const Vector2D& pos) const {
    return decorated() && !m_above && edgeBox().containsPoint(pos);
}

int CTitleBar::buttonAt(const Vector2D& pos) const {
    if (!Style::bars())
        return -1;
    for (int i = 0; i < Style::BUTTONS; ++i)
        if (buttonBox(i).expand(Style::gap() / 2).containsPoint(pos))
            return i;
    return -1;
}

void CTitleBar::animate() {
    const auto w = m_window.lock();
    if (!w || !hasState())
        return;
    const auto ease = [](PHLANIMVAR<float>& var, float to, const SP<Style::Config>& config) {
        if (var->goal() == to)
            return;
        var->setConfig(config);
        *var = to;
    };
    const float out = m_above ? 1.F : 0.F;
    if (isMaximized(w)) {
        if (m_roll->value() != out || m_roll->goal() != out)
            m_roll->setValueAndWarp(out);
    } else
        ease(m_roll, out, m_above ? Style::rollOut() : Style::rollIn());
    ease(m_reveal, decorated() && !m_above && state().revealed.lock() == w ? 1.F : 0.F, Style::fade());
    ease(m_hover, state().hovered.lock() == w && state().overButtons ? 1.F : 0.F, Style::hover());
    ease(m_focus, Desktop::focusState()->window() == w ? 1.F : 0.F, Style::fade());
}

eDecorationType CTitleBar::getDecorationType() {
    return DECORATION_CUSTOM;
}

void CTitleBar::updateWindow(PHLWINDOW window) {
    if (!shown())
        return;
    if (window && Layout::mgr() && Layout::mgr()->dragController() && Layout::mgr()->dragController()->target() && Layout::mgr()->dragController()->target()->window() == window)
        return;
    damageEntire();
}

void CTitleBar::damageEntire() {
    const auto w = m_window.lock();
    if (!validMapped(w) || !Render::renderer())
        return;
    const Vector2D wsOffset = w->m_workspace ? w->m_workspace->m_renderOffset->value() : Vector2D{};
    const auto     win      = Desktop::View::WindowGeometry::presentedContentBox(*w, wsOffset, w->presentation().floatingOffset());
    const auto     radii    = w->presentation().rounding();
    const float    topRound = std::max(radii.topLeft, radii.topRight);
    CBox           dmg      = {win.x, win.y - Style::height(), win.w, 2 * Style::height() + topRound};
    Monitor::Damage::box(dmg.expand(1.0));
}

eDecorationLayer CTitleBar::getDecorationLayer() {
    return above() ? DECORATION_LAYER_UNDER : DECORATION_LAYER_OVERLAY;
}

uint64_t CTitleBar::getDecorationFlags() {
    const auto w         = m_window.lock();
    const bool sitsAbove = Style::bars() && decorated() && w && !isFullscreen(w) && (goesAbove() || Style::always() || above());
    return DECORATION_PART_OF_MAIN_WINDOW | (shown() ? DECORATION_ALLOWS_MOUSE_INPUT : 0) | (sitsAbove ? DECORATION_INSIDE_BORDER : 0);
}

std::string CTitleBar::getDisplayName() {
    return "TitleBar";
}
