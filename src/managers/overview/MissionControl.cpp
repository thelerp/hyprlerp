#include "MissionControl.hpp"

#include "../../animation/AnimationManager.hpp"
#include "../../config/shared/animation/AnimationTree.hpp"
#include "../../desktop/state/FocusState.hpp"
#include "../../desktop/state/GlobalWindowController.hpp"
#include "../../desktop/state/WindowState.hpp"
#include "../../desktop/view/window/Window.hpp"
#include "../../event/EventBus.hpp"
#include "../../ipc/s2/S2.hpp"
#include "../../managers/SeatManager.hpp"
#include "../../managers/SessionLockManager.hpp"
#include "../../managers/input/InputManager.hpp"
#include "../../managers/input/ShowDesktop.hpp"
#include "../../output/Monitor.hpp"
#include "../../render/Renderer.hpp"
#include "../../state/WorkspaceState.hpp"
#include "../../workspace/HLWorkspace.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>

using namespace Hyprutils::Math;

namespace {
    constexpr double SHELF_HEIGHT_MISSION = 136.0;
    constexpr double SHELF_HEIGHT_EXPOSE  = 64.0;
    constexpr float  VISIBLE_EPS          = 0.002F;

    std::string toLowerAscii(std::string_view s) {
        std::string out;
        out.reserve(s.size());
        for (unsigned char c : s)
            out.push_back(static_cast<char>(std::tolower(c)));
        return out;
    }

    std::string niceAppName(const std::string& appId) {
        if (appId.empty())
            return "App Exposé";
        std::string base = appId;
        if (const auto dot = base.rfind('.'); dot != std::string::npos && dot + 1 < base.size())
            base = base.substr(dot + 1);
        if (!base.empty())
            base[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(base[0])));
        return base;
    }
}

CMissionControl::CMissionControl() = default;

bool CMissionControl::isActive() const {
    return m_active;
}

CMissionControl::eMode CMissionControl::mode() const {
    return m_mode;
}

std::string CMissionControl::modeString() const {
    switch (m_mode) {
        case eMode::MISSION: return "mission";
        case eMode::EXPOSE: return "expose";
        default: return "";
    }
}

double CMissionControl::currentProgress() const {
    return m_progress ? static_cast<double>(m_progress->value()) : 0.0;
}

double CMissionControl::shelfHeightLogical(eMode mode) const {
    return mode == eMode::MISSION ? SHELF_HEIGHT_MISSION : SHELF_HEIGHT_EXPOSE;
}

double CMissionControl::shelfOffsetLogical(double progress) const {
    return -shelfHeightLogical(m_mode) * (1.0 - std::clamp(progress, 0.0, 1.0));
}

bool CMissionControl::isCardHighlighted(size_t idx) const {
    const int i = static_cast<int>(idx);
    return m_hoveredCard == i || (m_keyboardNav && m_selectedCard == i);
}

void CMissionControl::ensureProgressVar() {
    if (m_progress)
        return;

    auto animCfg = Config::animationTree()->getAnimationPropertyConfig("workspaces");
    Animation::mgr()->createAnimation(0.F, m_progress, animCfg, AVARDAMAGE_NONE);
    m_progress->setUpdateCallback([this](auto) { damageActiveMonitor(); });
    m_progress->setCallbackOnEnd([this](auto) {
        if (!m_active && !m_scrubbing && (!m_progress || m_progress->value() <= VISIBLE_EPS))
            cleanupAfterClose();
    });
}

bool CMissionControl::prepareSession(eMode mode, bool preservePrevFocus) {
    if (g_pSessionLockManager && g_pSessionLockManager->isSessionLocked())
        return false;

    if (g_pShowDesktop && g_pShowDesktop->isActive())
        g_pShowDesktop->restore(false);

    ensureProgressVar();

    const auto monitor = Desktop::focusState()->monitor();
    if (!monitor || !monitor->m_activeWorkspace)
        return false;

    if (mode == eMode::NONE)
        mode = eMode::MISSION;

    m_exposeAppId.clear();
    m_exposeAppLabel.clear();
    if (!preservePrevFocus)
        m_prevFocus = Desktop::focusState()->window();
    m_keyboardNav = false;

    rebuildScene(monitor, mode);
    installListeners();
    return true;
}

PHLWORKSPACE CMissionControl::createNextWorkspace(const PHLMONITOR& monitor) const {
    if (!monitor)
        return nullptr;

    uint32_t maxId = 0;
    for (const auto& s : m_spaces)
        maxId = std::max(maxId, s.id);

    auto ws = State::Workspace::state()->createNumbered(Workspace::SWorkspaceNumberedID{maxId + 1}, monitor, {}, true);
    if (ws)
        ws->ready();
    return ws;
}

void CMissionControl::rebuildScene(const PHLMONITOR& monitor, eMode mode) {
    m_cards.clear();
    m_hoveredCard  = -1;
    m_hoveredSpace = -1;
    m_hoveredAdd   = false;
    m_dragging     = false;
    m_pointerDown  = false;
    m_dragCard     = -1;

    if (!monitor || !monitor->m_activeWorkspace)
        return;

    m_monitor   = monitor;
    m_workspace = monitor->m_activeWorkspace;
    m_mode      = mode;

    rebuildSpaces(monitor);

    if (mode == eMode::EXPOSE && m_exposeAppId.empty()) {
        auto focused = Desktop::focusState()->window();
        if (!focused || !focused->mapped() || focused->isMinimized())
            focused = monitor->m_activeWorkspace->getLastFocusedWindow();
        if (!focused)
            focused = monitor->m_activeWorkspace->getFirstWindow();
        if (focused) {
            m_exposeAppId    = focused->metadata().appID();
            m_exposeAppLabel = niceAppName(m_exposeAppId);
        }
    }

    const std::string wantAppLower = toLowerAscii(m_exposeAppId);

    for (const auto& w : Desktop::windowState()->windows()) {
        if (!w || !w->mapped() || w->isHidden() || w->isMinimized())
            continue;
        if (!w->m_workspace || w->m_workspace->type() == Workspace::eWorkspaceType::SPECIAL)
            continue;

        if (mode == eMode::MISSION) {
            if (w->m_workspace != monitor->m_activeWorkspace)
                continue;
        } else if (mode == eMode::EXPOSE) {
            if (wantAppLower.empty() || toLowerAscii(w->metadata().appID()) != wantAppLower)
                continue;
        }

        const CBox fullBox = windowVisualBoxLocal(w, monitor);
        if (fullBox.w < 10.0 || fullBox.h < 10.0)
            continue;

        SWindowCard card;
        card.window  = w;
        card.origBox = fullBox;
        card.title   = w->metadata().title();
        card.appId   = w->metadata().appID();
        if (card.title.empty())
            card.title = niceAppName(card.appId);
        m_cards.push_back(std::move(card));
    }

    // Preserve desktop spatial order (top-to-bottom, left-to-right) to minimize fly-in path crossings.
    std::ranges::sort(m_cards, [](const SWindowCard& a, const SWindowCard& b) {
        const double acy = a.origBox.y + a.origBox.h * 0.5;
        const double bcy = b.origBox.y + b.origBox.h * 0.5;
        if (std::abs(acy - bcy) > 140.0)
            return acy < bcy;
        return (a.origBox.x + a.origBox.w * 0.5) < (b.origBox.x + b.origBox.w * 0.5);
    });

    recomputeWindowTargets(monitor);

    m_selectedCard = m_cards.empty() ? -1 : std::clamp(m_selectedCard, 0, static_cast<int>(m_cards.size()) - 1);
}

bool CMissionControl::begin(eMode mode) {
    if (g_pSessionLockManager && g_pSessionLockManager->isSessionLocked())
        return false;

    ensureProgressVar();
    if (m_active && (mode == eMode::NONE || mode == m_mode)) {
        m_scrubbing = true;
        return true;
    }

    if (!prepareSession(mode, false))
        return false;

    m_scrubbing = true;
    damageActiveMonitor();
    if (!m_postedActive)
        postState(true, m_mode);
    return true;
}

void CMissionControl::setProgress(float progress) {
    if (CSessionLockManager::locked()) {
        close(false);
        return;
    }

    if (!m_scrubbing || m_mode == eMode::NONE || m_monitor.expired())
        return;

    ensureProgressVar();
    // Gentle rubber-band past 1.0 on trackpad overscroll.
    float clamped = std::max(0.F, progress);
    if (clamped > 1.F)
        clamped = 1.F + 0.08F * std::tanh((clamped - 1.F) * 2.F);

    m_progress->setValueAndWarp(clamped);
    damageActiveMonitor();
}

void CMissionControl::finish(bool openNow) {
    if (CSessionLockManager::locked()) {
        close(false);
        return;
    }

    const bool hasPreparedSession = (m_active || m_scrubbing) && m_mode != eMode::NONE && !m_monitor.expired();
    m_scrubbing                   = false;

    if (openNow) {
        if (!hasPreparedSession) {
            close(false);
            return;
        }
        ensureProgressVar();
        m_active    = true;
        *m_progress = 1.F;
        installListeners();
        if (g_pSeatManager)
            g_pSeatManager->setPointerFocus(nullptr, {});
        damageActiveMonitor();
        if (!m_postedActive)
            postState(true, m_mode);
        return;
    }

    close(true);
}

void CMissionControl::open(eMode mode) {
    const bool wasActive = m_active;
    if (!prepareSession(mode, wasActive))
        return;

    m_scrubbing = false;
    m_active    = true;
    g_pSeatManager->setPointerFocus(nullptr, {});

    *m_progress = 1.F;
    damageActiveMonitor();

    if (!m_postedActive)
        postState(true, m_mode);
}

void CMissionControl::close(bool refocus) {
    const bool locked = CSessionLockManager::locked();
    if (!m_active && !m_scrubbing && m_mode == eMode::NONE && m_cards.empty() && m_spaces.empty() && (!m_progress || m_progress->value() <= VISIBLE_EPS))
        return;

    m_active       = false;
    m_scrubbing    = false;
    m_dragging     = false;
    m_pointerDown  = false;
    m_dragCard     = -1;
    m_hoveredCard  = -1;
    m_keyboardNav  = false;
    m_hoveredSpace = -1;
    m_hoveredAdd   = false;

    if (!m_lastCursorShape.empty()) {
        m_lastCursorShape.clear();
        if (g_pHyprRenderer)
            g_pHyprRenderer->setCursorFromName("default");
    }

    if (m_progress) {
        if (locked)
            m_progress->setValueAndWarp(0.F);
        else
            *m_progress = 0.F;
    }
    damageActiveMonitor();

    if (refocus && !locked) {
        const auto prev = m_prevFocus.lock();
        if (prev && prev->mapped() && !prev->isMinimized() && Desktop::focusState())
            Desktop::focusState()->fullWindowFocus(prev, Desktop::FOCUS_REASON_DESKTOP_STATE_CHANGE);
    }

    if (!m_progress || m_progress->value() <= VISIBLE_EPS)
        cleanupAfterClose();
}

void CMissionControl::toggle(eMode mode) {
    if (CSessionLockManager::locked()) {
        close(false);
        return;
    }

    if (m_active && m_mode == mode) {
        close(true);
        return;
    }
    open(mode);
}

void CMissionControl::cleanupAfterClose() {
    clearListeners();
    m_cards.clear();
    m_spaces.clear();
    m_textCache.clear();
    m_mode      = eMode::NONE;
    m_scrubbing = false;
    m_monitor.reset();
    m_workspace.reset();
    m_prevFocus.reset();
    m_exposeAppId.clear();
    m_exposeAppLabel.clear();
    if (m_postedActive)
        postState(false, eMode::NONE);
    if (g_pInputManager && !CSessionLockManager::locked())
        g_pInputManager->refocusPointer();
}

bool CMissionControl::shouldRender(const PHLMONITOR& monitor) const {
    if (g_pSessionLockManager && g_pSessionLockManager->isSessionLocked())
        return false;
    if (!monitor || m_monitor.lock() != monitor)
        return false;
    return m_active || m_scrubbing || (m_progress && m_progress->value() > VISIBLE_EPS);
}

void CMissionControl::activateCard(size_t idx) {
    if (idx >= m_cards.size())
        return;

    const auto win = m_cards[idx].window.lock();
    const auto mon = m_monitor.lock();
    if (!win || !win->mapped()) {
        close(true);
        return;
    }

    if (win->isMinimized())
        win->setMinimized(false);

    if (mon && win->m_workspace && win->m_workspace != mon->m_activeWorkspace) {
        mon->changeWorkspace(win->m_workspace, Monitor::WORKSPACE_CHANGE_NO_MOUSE_MOVE);
        m_workspace = win->m_workspace;
    }

    m_prevFocus = win;
    Desktop::windowState()->raise(win);
    Desktop::focusState()->fullWindowFocus(win, Desktop::FOCUS_REASON_DISPATCH_FOCUSWINDOW);
    close(false);
}

void CMissionControl::switchToSpace(size_t spaceIdx, bool closeAfter) {
    if (spaceIdx >= m_spaces.size())
        return;

    const auto mon = m_monitor.lock();
    const auto ws  = m_spaces[spaceIdx].workspace.lock();
    if (!mon || !ws)
        return;

    if (ws != mon->m_activeWorkspace) {
        mon->changeWorkspace(ws, Monitor::WORKSPACE_CHANGE_NO_MOUSE_MOVE);
        m_workspace = ws;
    }

    if (closeAfter) {
        if (const auto targetWin = ws->getFocusCandidate())
            m_prevFocus = targetWin;
        close(true);
        return;
    }

    rebuildScene(mon, m_mode);
    damageActiveMonitor();
}

void CMissionControl::addNewSpace() {
    const auto mon = m_monitor.lock();
    if (!mon)
        return;

    const auto newWs = createNextWorkspace(mon);
    if (!newWs)
        return;

    mon->changeWorkspace(newWs, Monitor::WORKSPACE_CHANGE_NO_MOUSE_MOVE);
    m_workspace = newWs;
    rebuildScene(mon, m_mode);
    damageActiveMonitor();
}

void CMissionControl::moveCardToSpace(size_t cardIdx, const PHLWORKSPACE& ws) {
    if (cardIdx >= m_cards.size() || !ws)
        return;

    const auto win = m_cards[cardIdx].window.lock();
    const auto mon = m_monitor.lock();
    if (!win || !mon || win->m_workspace == ws)
        return;

    Desktop::globalWindowController()->moveWindowToWorkspace(win, ws);
    rebuildScene(mon, m_mode);
    damageActiveMonitor();
}

void CMissionControl::damageActiveMonitor() const {
    if (!g_pHyprRenderer)
        return;
    if (const auto mon = m_monitor.lock())
        g_pHyprRenderer->damageMonitor(mon);
}

void CMissionControl::installListeners() {
    clearListeners();

    m_listeners.closeWindow = Event::bus()->m_events.window.close.listen([this](PHLWINDOW w) {
        if (!handlesInput() || !w)
            return;
        if (const auto mon = m_monitor.lock()) {
            rebuildScene(mon, m_mode);
            const double p = currentProgress();
            refreshHoverAtCursor(p, shelfOffsetLogical(p));
            damageActiveMonitor();
        }
    });

    m_listeners.openWindow = Event::bus()->m_events.window.open.listen([this](PHLWINDOW w) {
        if (!m_active || !w)
            return;
        if (const auto mon = m_monitor.lock()) {
            rebuildScene(mon, m_mode);
            const double p = currentProgress();
            refreshHoverAtCursor(p, shelfOffsetLogical(p));
            damageActiveMonitor();
        }
    });

    m_listeners.destroyWorkspace = Event::bus()->m_events.workspace.removed.listen([this](PHLWORKSPACEREF) {
        if (!handlesInput())
            return;
        if (const auto mon = m_monitor.lock()) {
            rebuildSpaces(mon);
            damageActiveMonitor();
        }
    });

    m_listeners.removeMonitor = Event::bus()->m_events.monitor.removed.listen([this](PHLMONITOR mon) {
        clearRenderedFrame(mon);
        if (mon && mon == m_monitor.lock())
            close(false);
    });
}

void CMissionControl::clearListeners() {
    m_listeners.closeWindow.reset();
    m_listeners.openWindow.reset();
    m_listeners.destroyWorkspace.reset();
    m_listeners.removeMonitor.reset();
}

void CMissionControl::postState(bool active, eMode mode) {
    m_postedActive = active;
    if (IPC::Socket2::sock())
        IPC::Socket2::sock()->postEvent({"missioncontrol", active ? (mode == eMode::EXPOSE ? "expose" : "mission") : "0"});
}
