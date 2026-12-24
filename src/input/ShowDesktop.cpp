#include "ShowDesktop.hpp"
#include "../output/Damage.hpp"

#include "../Compositor.hpp"
#include "../desktop/DockOcclusion.hpp"
#include "../desktop/state/FocusState.hpp"
#include "../desktop/state/WindowState.hpp"
#include "../desktop/view/window/Window.hpp"
#include "../event/EventBus.hpp"
#include "../ipc/s2/S2.hpp"
#include "../sessionLock/SessionLockManager.hpp"
#include "../fullscreen/FullscreenController.hpp"
#include "../render/Renderer.hpp"
#include "../render/decorations/DecorationPositioner.hpp"

#include <algorithm>
#include <cmath>

namespace {
    constexpr double          EDGE_PEEK = 28.0;

    Hyprutils::Math::Vector2D computeEdgeTarget(const Hyprutils::Math::Vector2D& pos, const Hyprutils::Math::Vector2D& size, const PHLMONITOR& mon, size_t index) {
        const double monLeft   = mon->m_position.x;
        const double monTop    = mon->m_position.y;
        const double monRight  = monLeft + mon->m_size.x;
        const double monBottom = monTop + mon->m_size.y;

        const double winCx = pos.x + size.x * 0.5;
        const double winCy = pos.y + size.y * 0.5;
        const double monCx = monLeft + mon->m_size.x * 0.5;
        const double monCy = monTop + mon->m_size.y * 0.5;

        double       dx = winCx - monCx;
        double       dy = winCy - monCy;

        // Break ties for centered windows so multiple centered windows fan out cleanly.
        if (std::abs(dx) < 8.0 && std::abs(dy) < 8.0) {
            constexpr double dirs[4][2] = {{-1.0, -0.4}, {1.0, -0.4}, {-1.0, 0.4}, {1.0, 0.4}};
            dx                          = dirs[index % 4][0] * mon->m_size.x * 0.25;
            dy                          = dirs[index % 4][1] * mon->m_size.y * 0.25;
        }

        // Push toward the nearest perimeter edge while keeping EDGE_PEEK pixels visible.
        const double normX = dx / std::max(1.0, mon->m_size.x * 0.5);
        const double normY = dy / std::max(1.0, mon->m_size.y * 0.5);

        if (std::abs(normX) >= std::abs(normY)) {
            const double targetX = dx < 0.0 ? (monLeft - size.x + EDGE_PEEK) : (monRight - EDGE_PEEK);
            const double targetY = std::clamp(pos.y + dy * 0.12, monTop + 24.0, std::max(monTop + 24.0, monBottom - 64.0));
            return {targetX, targetY};
        }

        const double targetX = std::clamp(pos.x + dx * 0.12, monLeft + 24.0, std::max(monLeft + 24.0, monRight - 64.0));
        const double targetY = dy < 0.0 ? (monTop - size.y + EDGE_PEEK) : (monBottom - EDGE_PEEK);
        return {targetX, targetY};
    }

    Hyprutils::Math::Vector2D lerpVec(const Hyprutils::Math::Vector2D& a, const Hyprutils::Math::Vector2D& b, float t) {
        return {a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t};
    }
}

bool CShowDesktopController::begin() {
    if (SessionLock::CSessionLockManager::locked())
        return false;

    if (m_active && !m_entries.empty()) {
        m_scrubbing = true;
        return true;
    }

    const auto MONITOR = Desktop::focusState()->monitor();
    if (!MONITOR || !MONITOR->m_activeWorkspace)
        return false;

    const auto WORKSPACE = MONITOR->m_activeWorkspace;
    m_entries.clear();

    size_t idx = 0;
    for (const auto& w : Desktop::windowState()->windows()) {
        if (!w || !w->mapped() || w->isMinimized() || w->m_workspace != WORKSPACE)
            continue;
        if ((w->m_state & Desktop::View::WINDOW_STATE_PINNED) || Fullscreen::controller()->isFullscreen(w))
            continue;

        const auto origPos = w->positionAnimation()->goal();
        const auto size    = w->size(Desktop::View::IGeometric::GEOMETRIC_GOAL);
        const auto edgePos = computeEdgeTarget(origPos, size, MONITOR, idx++);
        m_entries.push_back({.window = w, .origPos = origPos, .edgePos = edgePos});
    }

    if (m_entries.empty())
        return false;

    m_monitor   = MONITOR;
    m_workspace = WORKSPACE;
    m_prevFocus = Desktop::focusState()->window();
    m_scrubbing = true;
    return true;
}

void CShowDesktopController::setProgress(float progress) {
    if (SessionLock::CSessionLockManager::locked()) {
        restore(false);
        return;
    }

    if (!m_scrubbing || m_entries.empty())
        return;

    applyPositions(true, true, std::clamp(progress, 0.F, 1.F));
}

void CShowDesktopController::finish(bool show) {
    if (SessionLock::CSessionLockManager::locked()) {
        restore(false);
        m_scrubbing = false;
        return;
    }

    const bool hadSession = m_scrubbing || m_active;
    m_scrubbing           = false;

    if (!hadSession || m_entries.empty()) {
        m_active = false;
        clearListeners();
        return;
    }

    if (show) {
        const bool wasActive = m_active;
        m_active             = true;
        applyPositions(true, false);
        installListeners();
        if (Desktop::focusState())
            Desktop::focusState()->rawWindowFocus(nullptr, Desktop::FOCUS_REASON_DESKTOP_STATE_CHANGE);
        if (!wasActive)
            postState(true);
        return;
    }

    restore(true);
}

void CShowDesktopController::restore(bool refocus) {
    if (m_restoring)
        return;

    if (!m_active && !m_scrubbing && m_entries.empty() && m_monitor.expired() && m_workspace.expired() && m_prevFocus.expired())
        return;

    const bool locked = SessionLock::CSessionLockManager::locked();
    m_restoring       = true;
    clearListeners();

    const bool wasActive = m_active;
    m_active             = false;
    m_scrubbing          = false;

    applyPositions(false, locked);

    const auto prev = m_prevFocus.lock();
    m_entries.clear();
    m_monitor.reset();
    m_workspace.reset();
    m_prevFocus.reset();

    if (refocus && !locked && prev && prev->mapped() && !prev->isMinimized() && Desktop::focusState())
        Desktop::focusState()->fullWindowFocus(prev, Desktop::FOCUS_REASON_DESKTOP_STATE_CHANGE);

    if (wasActive)
        postState(false);

    m_restoring = false;
}

void CShowDesktopController::toggle() {
    if (SessionLock::CSessionLockManager::locked()) {
        restore(false);
        return;
    }

    if (m_active) {
        restore(true);
        return;
    }

    if (!begin())
        return;

    finish(true);
}

void CShowDesktopController::applyPositions(bool toEdge, bool warp, float t) {
    for (const auto& entry : m_entries) {
        const auto w = entry.window.lock();
        if (!w || !w->mapped() || w->isMinimized())
            continue;

        Monitor::Damage::window(w);
        const auto target = warp ? lerpVec(entry.origPos, entry.edgePos, t) : (toEdge ? entry.edgePos : entry.origPos);
        if (warp)
            w->positionAnimation()->setValueAndWarp(target);
        else
            *w->positionAnimation() = target;

        Render::decorationPositioner()->onWindowUpdate(w);
        Monitor::Damage::window(w);
    }
}

void CShowDesktopController::installListeners() {
    clearListeners();

    m_listeners.activeWindow = Event::bus()->m_events.window.active.listen([this](PHLWINDOW w, Desktop::eFocusReason reason) {
        if (!m_active || m_restoring || !w)
            return;
        // Hovering near a peeked window edge with follow_mouse must not collapse Show Desktop.
        if (reason == Desktop::FOCUS_REASON_FFM)
            return;
        restore(false);
    });

    m_listeners.openWindow = Event::bus()->m_events.window.open.listen([this](PHLWINDOW w) {
        if (!m_active || m_restoring || !w)
            return;
        restore(false);
    });

    m_listeners.activeWorkspace = Event::bus()->m_events.workspace.active.listen([this](PHLWORKSPACE ws) {
        if (!m_active || m_restoring)
            return;
        if (ws != m_workspace.lock())
            restore(false);
    });
}

void CShowDesktopController::clearListeners() {
    m_listeners.activeWindow.reset();
    m_listeners.openWindow.reset();
    m_listeners.activeWorkspace.reset();
}

bool CShowDesktopController::isPushed(const PHLWINDOW& window) const {
    if (!m_active || !window)
        return false;
    return std::ranges::any_of(m_entries, [&](const SEntry& e) { return e.window.lock() == window; });
}

void CShowDesktopController::postState(bool active) {
    if (IPC::Socket2::sock())
        IPC::Socket2::sock()->postEvent({"showdesktop", active ? "1" : "0"});
    if (auto* occ = Desktop::dockOcclusionIfActive())
        occ->recomputeAll();
}
