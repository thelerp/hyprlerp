#include "InputMethodPopup.hpp"
#include "InputManager.hpp"
#include "../desktop/view/window/Window.hpp"
#include "../protocols/FractionalScale.hpp"
#include "../protocols/InputMethodV2.hpp"
#include "../protocols/core/Compositor.hpp"
#include "../output/Monitor.hpp"
#include "../state/MonitorState.hpp"
#include "../output/Damage.hpp"
#include <algorithm>

namespace {
    CBox ownerSurfaceBox(const SP<Desktop::View::CWLSurface>& owner) {
        if (!owner)
            return {0, 0, 500, 500};

        auto box = owner->getSurfaceBoxGlobal().value_or(CBox{0, 0, 500, 500});
        if (const auto PWINDOW = Desktop::View::CWindow::fromView(owner->view()); PWINDOW) {
            const auto ORIGIN = PWINDOW->surfaceOrigin(Desktop::View::IGeometric::GEOMETRIC_CURRENT);
            box.x             = ORIGIN.x;
            box.y             = ORIGIN.y;
        }
        return box;
    }
}

CInputPopup::CInputPopup(SP<CInputMethodPopupV2> popup_) : m_popup(popup_) {
    m_listeners.commit  = popup_->m_events.commit.listen([this] { onCommit(); });
    m_listeners.map     = popup_->m_events.map.listen([this] { onMap(); });
    m_listeners.unmap   = popup_->m_events.unmap.listen([this] { onUnmap(); });
    m_listeners.destroy = popup_->m_events.destroy.listen([this] { onDestroy(); });
    m_surface           = Desktop::View::CWLSurface::create();
    m_surface->assign(popup_->surface());
}

SP<Desktop::View::CWLSurface> CInputPopup::queryOwner() {
    const auto FOCUSED = Input::mgr()->m_relay.getFocusedTextInput();

    if (!FOCUSED)
        return nullptr;

    return Desktop::View::CWLSurface::fromResource(FOCUSED->focusedSurface());
}

void CInputPopup::onDestroy() {
    Input::mgr()->m_relay.removePopup(this);
}

void CInputPopup::onMap() {
    LOG(Log::DEBUG, "Mapped an IME Popup");

    updateBox();
    damageEntire();

    const auto PMONITOR = State::monitorState()->query().vec(globalBox().middle()).run();

    if (!PMONITOR)
        return;

    PROTO::fractional->sendScale(m_surface->resource(), PMONITOR->m_scale);
}

void CInputPopup::onUnmap() {
    LOG(Log::DEBUG, "Unmapped an IME Popup");

    damageEntire();
}

void CInputPopup::onCommit() {
    updateBox();
}

void CInputPopup::damageEntire() {
    const auto OWNER = queryOwner();

    if (!OWNER) {
        LOG(Log::ERR, "BUG THIS: No owner in imepopup::damageentire");
        return;
    }
    CBox box = globalBox();
    Monitor::Damage::box(box);
}

void CInputPopup::damageSurface() {
    const auto OWNER = queryOwner();

    if (!OWNER) {
        LOG(Log::ERR, "BUG THIS: No owner in imepopup::damagesurface");
        return;
    }

    Vector2D pos = globalBox().pos();
    Monitor::Damage::surface(m_surface->resource(), pos.x, pos.y);
}

void CInputPopup::updateBox() {
    if (!m_popup->m_mapped)
        return;

    const auto OWNER      = queryOwner();
    const auto PFOCUSEDTI = Input::mgr()->m_relay.getFocusedTextInput();

    if (!PFOCUSEDTI)
        return;

    bool cursorRect      = PFOCUSEDTI->hasCursorRectangle();
    CBox cursorBoxParent = PFOCUSEDTI->cursorBox();

    CBox parentBox = ownerSurfaceBox(OWNER);

    if (!cursorRect) {
        parentBox       = {parentBox.pos(), {500, 500}};
        cursorBoxParent = {0, 0, sc<int>(parentBox.w), sc<int>(parentBox.h)};
    }

    Vector2D   currentPopupSize = m_surface->resource()->m_current.size;

    PHLMONITOR pMonitor = State::monitorState()->query().vec(parentBox.middle()).run();
    if (!pMonitor)
        return;

    Vector2D popupOffset(0, 0);

    if (parentBox.y + cursorBoxParent.y + cursorBoxParent.height + currentPopupSize.y > pMonitor->m_position.y + pMonitor->m_size.y)
        popupOffset.y -= currentPopupSize.y;
    else
        popupOffset.y = cursorBoxParent.height;

    const double minY = pMonitor->m_position.y - (parentBox.y + cursorBoxParent.y);
    if (popupOffset.y < minY)
        popupOffset.y = minY;

    const double popupOverflowRight = parentBox.x + cursorBoxParent.x + currentPopupSize.x - (pMonitor->m_position.x + pMonitor->m_size.x);
    if (popupOverflowRight > 0)
        popupOffset.x -= popupOverflowRight;

    const double minX = pMonitor->m_position.x - (parentBox.x + cursorBoxParent.x);
    if (popupOffset.x < minX)
        popupOffset.x = minX;

    CBox cursorBoxLocal({-popupOffset.x, -popupOffset.y}, cursorBoxParent.size());
    m_popup->sendInputRectangle(cursorBoxLocal);

    CBox       popupBoxParent(cursorBoxParent.pos() + popupOffset, currentPopupSize);
    const bool boxChanged = popupBoxParent != m_lastBoxLocal;
    if (boxChanged)
        damageEntire(); // damage the old location before updating

    m_lastBoxLocal = popupBoxParent;

    // Since a redraw request is not always sent when only the position is updated,
    // a manual redraw may be required in some cases.
    if (boxChanged)
        damageEntire();

    damageSurface();

    if (pMonitor->m_id != m_lastMonitor) {
        const auto PML = State::monitorState()->query().id(m_lastMonitor).run();

        if (PML)
            m_surface->resource()->leave(PML->m_self.lock());

        m_surface->resource()->enter(pMonitor->m_self.lock());
        PROTO::fractional->sendScale(m_surface->resource(), pMonitor->m_scale);

        m_lastMonitor = pMonitor->m_id;
    }
}

CBox CInputPopup::globalBox() {
    const auto OWNER = queryOwner();

    if (!OWNER) {
        LOG(Log::ERR, "BUG THIS: No owner in imepopup::globalbox");
        return {};
    }
    CBox parentBox = ownerSurfaceBox(OWNER);

    return m_lastBoxLocal.copy().translate(parentBox.pos());
}

bool CInputPopup::isVecInPopup(const Vector2D& point) {
    return m_popup->m_mapped && globalBox().containsPoint(point);
}

SP<CWLSurfaceResource> CInputPopup::getSurface() {
    return m_surface->resource();
}

bool CInputPopup::shouldBeRendered() {
    const auto OWNER = queryOwner();

    if (!OWNER)
        return false;

    const auto KB_FOCUS = Seat::mgr()->state().keyboardFocus;
    return KB_FOCUS && KB_FOCUS == OWNER->resource();
}
