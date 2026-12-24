#include "MissionControl.hpp"
#include "../pointer/cursor/CursorVisibilityController.hpp"

#include "../desktop/view/LayerSurface.hpp"
#include "../desktop/view/WLSurface.hpp"
#include "../sessionLock/SessionLockManager.hpp"
#include "../output/Monitor.hpp"
#include "../pointer/PointerManager.hpp"
#include "../protocols/LayerShell.hpp"
#include "../render/Renderer.hpp"

#include <linux/input-event-codes.h>
#include <xkbcommon/xkbcommon-keysyms.h>

using namespace Hyprutils::Math;

namespace {
    constexpr double DRAG_THRESHOLD_PX = 8.0;
    constexpr float  INPUT_EPS         = 0.05F;
}

bool CMissionControl::isDockNamespace(const std::string& ns) {
    return ns == "lerp-dock" || ns == "lerp-dock-drag";
}

bool CMissionControl::handlesInput() const {
    if (SessionLock::CSessionLockManager::locked() || m_monitor.expired())
        return false;
    return m_active || m_scrubbing || (m_progress && m_progress->value() > INPUT_EPS);
}

int CMissionControl::hitTestCard(const Vector2D& localPos, double progress) const {
    if (progress > 0.5) {
        const int lifted = (m_hoveredCard >= 0) ? m_hoveredCard : (m_keyboardNav ? m_selectedCard : -1);
        if (lifted >= 0 && lifted < static_cast<int>(m_cards.size()) && cardCurrentBox(static_cast<size_t>(lifted), progress).containsPoint(localPos))
            return lifted;
    }

    for (auto it = m_cardOrder.rbegin(); it != m_cardOrder.rend(); ++it) {
        if (cardCurrentBox(*it, progress).containsPoint(localPos))
            return static_cast<int>(*it);
    }
    return -1;
}

int CMissionControl::hitTestSpace(const Vector2D& localPos, double shelfOffsetY) const {
    if (m_mode != eMode::MISSION)
        return -1;
    for (size_t i = 0; i < m_spaces.size(); ++i) {
        CBox b = m_spaces[i].box;
        b.y += shelfOffsetY;
        if (b.containsPoint(localPos))
            return static_cast<int>(i);
    }
    return -1;
}

bool CMissionControl::hitTestAddSpace(const Vector2D& localPos, double shelfOffsetY) const {
    if (m_mode != eMode::MISSION)
        return false;
    const auto mon = m_monitor.lock();
    return mon && addSpaceBox(mon, shelfOffsetY).containsPoint(localPos);
}

bool CMissionControl::isPointOnDock(const Vector2D& globalPos) const {
    if (m_dragging)
        return false;
    const auto mon = m_monitor.lock();
    if (!mon)
        return false;

    for (int layer : {ZWLR_LAYER_SHELL_V1_LAYER_TOP, ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY}) {
        for (const auto& lsRef : mon->m_layerSurfaceLayers[layer]) {
            const auto ls = lsRef.lock();
            if (!ls || !ls->mapped() || !isDockNamespace(ls->m_namespace))
                continue;
            if (!ls->m_geometry.containsPoint(globalPos))
                continue;
            if (ls->wlSurface() && ls->wlSurface()->resource()) {
                const Vector2D local = globalPos - ls->m_geometry.pos();
                if (ls->wlSurface()->resource()->m_current.input.containsPoint(local))
                    return true;
            }
        }
    }
    return false;
}

void CMissionControl::updateCursorShape() {
    std::string desired = "default";
    if (m_dragging)
        desired = "grabbing";
    else if (m_hoveredCard >= 0 || m_hoveredSpace >= 0 || m_hoveredAdd)
        desired = "pointer";

    if (desired != m_lastCursorShape) {
        m_lastCursorShape = desired;
        Pointer::Cursor::visibility()->requestFromName(desired);
    }
}

void CMissionControl::refreshHoverAtCursor(double progress, double shelfOffsetY) {
    m_hoveredSpace = hitTestSpace(m_cursorLocal, shelfOffsetY);
    m_hoveredAdd   = (m_hoveredSpace < 0) && hitTestAddSpace(m_cursorLocal, shelfOffsetY);
    m_hoveredCard  = (!m_dragging && m_hoveredSpace < 0 && !m_hoveredAdd) ? hitTestCard(m_cursorLocal, progress) : -1;

    if (m_hoveredCard >= 0) {
        m_keyboardNav  = false;
        m_selectedCard = m_hoveredCard;
    }

    updateCursorShape();
}

bool CMissionControl::onPointerMove(const Vector2D& globalPos) {
    if (!handlesInput())
        return false;

    const auto mon = m_monitor.lock();
    if (!mon)
        return false;

    m_cursorLocal = globalPos - mon->m_position;

    if (m_pointerDown && m_dragCard >= 0 && !m_dragging && (m_cursorLocal - m_dragStartPos).size() >= DRAG_THRESHOLD_PX)
        m_dragging = true;

    const int    prevCard     = m_hoveredCard;
    const int    prevSelected = m_keyboardNav ? m_selectedCard : -1;
    const int    prevSpace    = m_hoveredSpace;
    const bool   prevAdd      = m_hoveredAdd;
    const double p            = currentProgress();

    refreshHoverAtCursor(p, shelfOffsetLogical(p));

    if (m_dragging) {
        damageActiveMonitor();
    } else {
        if (prevCard != m_hoveredCard) {
            damageCard(prevCard);
            damageCard(m_hoveredCard);
        }
        if (prevSelected >= 0 && prevSelected != prevCard && prevSelected != m_hoveredCard && !m_keyboardNav)
            damageCard(prevSelected);
        if (prevSpace != m_hoveredSpace) {
            damageSpace(prevSpace);
            damageSpace(m_hoveredSpace);
        }
        if (prevAdd != m_hoveredAdd)
            damageAddSpace();
    }

    return true;
}

bool CMissionControl::onPointerButton(const IPointer::SButtonEvent& e) {
    if (!handlesInput())
        return false;

    const auto mon = m_monitor.lock();
    if (!mon)
        return false;

    m_cursorLocal             = Pointer::mgr()->position() - mon->m_position;
    const double p            = currentProgress();
    const double shelfOffsetY = shelfOffsetLogical(p);

    if (e.button == BTN_RIGHT && e.state == WL_POINTER_BUTTON_STATE_PRESSED) {
        close(true);
        return true;
    }

    if (e.button != BTN_LEFT)
        return true;

    if (e.state == WL_POINTER_BUTTON_STATE_PRESSED) {
        m_pointerDown  = true;
        m_dragging     = false;
        m_dragStartPos = m_cursorLocal;
        m_dragCard     = hitTestCard(m_cursorLocal, p);
        return true;
    }

    const bool wasDragging = m_dragging;
    const int  draggedIdx  = m_dragCard;
    m_pointerDown          = false;
    m_dragging             = false;
    m_dragCard             = -1;

    if (wasDragging && draggedIdx >= 0 && draggedIdx < static_cast<int>(m_cards.size())) {
        if (const int dropSpace = hitTestSpace(m_cursorLocal, shelfOffsetY); dropSpace >= 0 && dropSpace < static_cast<int>(m_spaces.size())) {
            if (const auto ws = m_spaces[static_cast<size_t>(dropSpace)].workspace.lock())
                moveCardToSpace(static_cast<size_t>(draggedIdx), ws);
        } else if (hitTestAddSpace(m_cursorLocal, shelfOffsetY)) {
            if (const auto newWs = createNextWorkspace(mon))
                moveCardToSpace(static_cast<size_t>(draggedIdx), newWs);
        }
        refreshHoverAtCursor(p, shelfOffsetY);
        damageActiveMonitor();
        return true;
    }

    if (const int spaceHit = hitTestSpace(m_cursorLocal, shelfOffsetY); spaceHit >= 0) {
        switchToSpace(static_cast<size_t>(spaceHit), true);
        return true;
    }

    if (hitTestAddSpace(m_cursorLocal, shelfOffsetY)) {
        addNewSpace();
        return true;
    }

    if (const int cardHit = hitTestCard(m_cursorLocal, p); cardHit >= 0) {
        activateCard(static_cast<size_t>(cardHit));
        return true;
    }

    close(true);
    return true;
}

bool CMissionControl::onPointerAxis(const IPointer::SAxisEvent&) {
    return handlesInput();
}

bool CMissionControl::onKeyboardKey(const IKeyboard::SKeyEvent& e, SP<IKeyboard> keyboard) {
    if (!handlesInput())
        return false;

    if (e.state != WL_KEYBOARD_KEY_STATE_PRESSED)
        return true;

    const xkb_keysym_t sym = (keyboard && keyboard->m_xkbState) ? xkb_state_key_get_one_sym(keyboard->m_xkbState, e.keycode + 8) : XKB_KEY_NoSymbol;

    if (sym == XKB_KEY_Escape) {
        close(true);
        return true;
    }

    if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter || sym == XKB_KEY_space) {
        if (m_selectedCard >= 0 && m_selectedCard < static_cast<int>(m_cards.size()))
            activateCard(static_cast<size_t>(m_selectedCard));
        else
            close(true);
        return true;
    }

    if (sym == XKB_KEY_Right || sym == XKB_KEY_Tab || sym == XKB_KEY_Down) {
        stepSelection(1);
        return true;
    }

    if (sym == XKB_KEY_Left || sym == XKB_KEY_ISO_Left_Tab || sym == XKB_KEY_Up) {
        stepSelection(-1);
        return true;
    }

    if (m_mode == eMode::MISSION && sym >= XKB_KEY_1 && sym <= XKB_KEY_9) {
        const size_t idx = static_cast<size_t>(sym - XKB_KEY_1);
        if (idx < m_spaces.size())
            switchToSpace(idx, true);
        return true;
    }

    return true;
}

void CMissionControl::stepSelection(int delta) {
    if (m_cards.empty())
        return;

    const int prevSelected = m_keyboardNav ? m_selectedCard : -1;
    m_keyboardNav          = true;
    const int n            = static_cast<int>(m_cards.size());
    if (m_selectedCard < 0 || m_selectedCard >= n)
        m_selectedCard = delta >= 0 ? 0 : (n - 1);
    else
        m_selectedCard = (m_selectedCard + delta + n) % n;

    if (prevSelected != m_selectedCard) {
        damageCard(prevSelected);
        damageCard(m_selectedCard);
    }
}
