#include "DockOcclusion.hpp"

#include "../event/EventBus.hpp"
#include "../fullscreen/FullscreenController.hpp"
#include "../input/ShowDesktop.hpp"
#include "../ipc/s2/S2.hpp"
#include "../output/Monitor.hpp"
#include "../state/MonitorState.hpp"
#include "state/WindowState.hpp"
#include "view/window/Window.hpp"

#include <cmath>
#include <format>

using namespace Desktop;

static constexpr size_t MAX_DOCK_RECTS  = 16;
static constexpr double MAX_DOCK_EXTENT = 1e6;

bool                    Desktop::dockRectOccluded(double monX, double monY, double monW, double monH, const SDockRect& rect, const SOcclusionWindow& win) {
    if (!win.mapped || win.hidden || win.minimized || !std::isfinite(rect.x) || !std::isfinite(rect.w) || !std::isfinite(rect.h) || rect.w < 0.0 || rect.h <= 0.0)
        return false;

    if (!win.floating || win.fullscreen)
        return true;

    if (win.w <= 0.0 || win.h <= 0.0)
        return false;

    const double dockX = rect.w > 0.0 ? (monX + rect.x) : monX;
    const double dockW = rect.w > 0.0 ? rect.w : monW;
    const double dockY = monY + monH - rect.h;

    return win.x < dockX + dockW && win.x + win.w > dockX && win.y < dockY + rect.h && win.y + win.h > dockY;
}

static UP<CDockOcclusion> g_dockOcclusion;

UP<CDockOcclusion>&       Desktop::dockOcclusion() {
    if (!g_dockOcclusion)
        g_dockOcclusion = makeUnique<CDockOcclusion>();
    return g_dockOcclusion;
}

CDockOcclusion* Desktop::dockOcclusionIfActive() {
    return g_dockOcclusion.get();
}

void CDockOcclusion::ensureListeners() {
    if (m_listening || !Event::bus())
        return;

    m_listening = true;
    auto& ev    = Event::bus()->m_events;

    m_listeners.openLate        = ev.window.openLate.listen([this](PHLWINDOW w) { recomputeForWindow(w); });
    m_listeners.close           = ev.window.close.listen([this](PHLWINDOW w) { recomputeForWindow(w, w); });
    m_listeners.destroy         = ev.window.destroy.listen([this](PHLWINDOWREF) { recomputeAll(); });
    m_listeners.moveToWorkspace = ev.window.moveToWorkspace.listen([this](PHLWINDOW, PHLWORKSPACE) { recomputeAll(); });
    m_listeners.fullscreen      = ev.window.fullscreen.listen([this](PHLWINDOW w) { recomputeForWindow(w); });
    m_listeners.minimize        = ev.window.minimize.listen([this](PHLWINDOW w, bool) { recomputeForWindow(w); });
    m_listeners.floating        = ev.window.floating.listen([this](PHLWINDOW w) { recomputeForWindow(w); });
    m_listeners.pin             = ev.window.pin.listen([this](PHLWINDOW w) { recomputeForWindow(w); });

    m_listeners.wsActive        = ev.workspace.active.listen([this](PHLWORKSPACE ws) { recomputeMonitor(ws ? ws->m_monitor.lock() : nullptr); });
    m_listeners.wsSpecial       = ev.workspace.specialActive.listen([this](PHLWORKSPACE, PHLMONITOR mon) { recomputeMonitor(mon); });
    m_listeners.wsMoveToMonitor = ev.workspace.moveToMonitor.listen([this](PHLWORKSPACE, PHLMONITOR) { recomputeAll(); });

    m_listeners.monRemoved     = ev.monitor.removed.listen([this](PHLMONITOR mon) {
        if (mon)
            clearRect(mon->m_name);
    });
    m_listeners.monLayout      = ev.monitor.layoutChanged.listen([this]() { recomputeAll(); });
    m_listeners.configReloaded = ev.config.reloaded.listen([this]() { recomputeAll(); });
}

void CDockOcclusion::clearListeners() {
    if (!m_listening)
        return;

    m_listening                 = false;
    m_listeners.openLate        = {};
    m_listeners.close           = {};
    m_listeners.destroy         = {};
    m_listeners.moveToWorkspace = {};
    m_listeners.fullscreen      = {};
    m_listeners.minimize        = {};
    m_listeners.floating        = {};
    m_listeners.pin             = {};
    m_listeners.wsActive        = {};
    m_listeners.wsSpecial       = {};
    m_listeners.wsMoveToMonitor = {};
    m_listeners.monRemoved      = {};
    m_listeners.monLayout       = {};
    m_listeners.configReloaded  = {};
}

bool CDockOcclusion::setRect(const std::string& monName, double x, double w, double h) {
    if (monName.empty() || !std::isfinite(x) || !std::isfinite(w) || !std::isfinite(h) || w < 0.0 || h <= 0.0 || std::abs(x) > MAX_DOCK_EXTENT || w > MAX_DOCK_EXTENT ||
        h > MAX_DOCK_EXTENT)
        return false;

    if (!m_rects.contains(monName) && m_rects.size() >= MAX_DOCK_RECTS) {
        LOG(Log::WARN, "DockOcclusion: rejecting rect for '{}', max entries ({}) reached", monName, MAX_DOCK_RECTS);
        return false;
    }

    ensureListeners();
    m_rects[monName] = SDockRect{.x = x, .w = w, .h = h};

    bool busy = false;
    if (State::monitorState()) {
        if (const auto MON = State::monitorState()->query().name(monName).run())
            busy = computeBusy(MON, m_rects[monName], nullptr);
    }

    m_busy[monName] = busy;
    return busy;
}

void CDockOcclusion::clearRect(const std::string& monName) {
    m_rects.erase(monName);
    m_busy.erase(monName);
    if (m_rects.empty())
        clearListeners();
}

bool CDockOcclusion::computeBusy(PHLMONITOR mon, const SDockRect& rect, PHLWINDOW exclude) const {
    if (!mon || !windowState() || !Fullscreen::controller())
        return false;

    for (const auto& w : windowState()->windows()) {
        if (!w || w == exclude || !w->mapped() || w->isHidden() || w->isMinimized())
            continue;
        if (g_pShowDesktop && g_pShowDesktop->isPushed(w))
            continue;
        if (w->monitorID() != mon->m_id || !w->m_workspace)
            continue;

        const bool pinned    = sc<bool>(w->m_state & View::WINDOW_STATE_PINNED);
        const bool onVisible = pinned || w->m_workspace == mon->m_activeWorkspace || w->m_workspace == mon->m_activeSpecialWorkspace;
        if (!onVisible)
            continue;

        const auto             pos  = w->position(View::IGeometric::GEOMETRIC_GOAL);
        const auto             size = w->size(View::IGeometric::GEOMETRIC_GOAL);

        const SOcclusionWindow ow{
            .mapped     = true,
            .hidden     = false,
            .minimized  = false,
            .floating   = w->isFloating(),
            .fullscreen = sc<uint8_t>(Fullscreen::controller()->getFullscreenModes(w).internal) != 0,
            .x          = pos.x,
            .y          = pos.y,
            .w          = size.x,
            .h          = size.y,
        };

        if (dockRectOccluded(mon->m_position.x, mon->m_position.y, mon->m_size.x, mon->m_size.y, rect, ow))
            return true;
    }

    return false;
}

void CDockOcclusion::publishIfChanged(const std::string& monName, bool busy) {
    const auto it = m_busy.find(monName);
    if (it != m_busy.end() && it->second == busy)
        return;

    m_busy[monName] = busy;
    if (IPC::Socket2::sock())
        IPC::Socket2::sock()->postEvent({.event = "dockbusy", .data = std::format("{},{}", monName, busy ? 1 : 0)});
}

void CDockOcclusion::recomputeMonitor(PHLMONITOR mon, PHLWINDOW exclude) {
    if (m_rects.empty() || !mon)
        return;

    const auto it = m_rects.find(mon->m_name);
    if (it == m_rects.end())
        return;

    publishIfChanged(mon->m_name, computeBusy(mon, it->second, exclude));
}

void CDockOcclusion::recomputeForWindow(PHLWINDOW window, PHLWINDOW exclude) {
    if (m_rects.empty())
        return;

    if (m_rects.size() == 1 && window) {
        if (const auto MON = window->m_monitor.lock()) {
            recomputeMonitor(MON, exclude);
            return;
        }
    }

    recomputeAll();
}

void CDockOcclusion::recomputeAll() {
    if (m_rects.empty() || !State::monitorState())
        return;

    for (const auto& mon : State::monitorState()->monitors()) {
        if (!mon)
            continue;
        const auto it = m_rects.find(mon->m_name);
        if (it == m_rects.end())
            continue;
        publishIfChanged(mon->m_name, computeBusy(mon, it->second, nullptr));
    }
}
