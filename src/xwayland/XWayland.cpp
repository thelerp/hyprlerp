#include "XWayland.hpp"
#include "../Compositor.hpp"
#include "../config/ConfigValue.hpp"
#include "../debug/log/Logger.hpp"
#include "../helpers/fs/FsUtils.hpp"
#include "../output/Monitor.hpp"
#include "../state/MonitorState.hpp"
#include "../desktop/view/window/Window.hpp"
#include "../desktop/state/WindowState.hpp"
#include <cmath>

using namespace XWayland;

UP<CXWayland>& XWayland::xwayland() {
    static UP<CXWayland> p;
    return p;
}

CXWayland::CXWayland(const bool wantsEnabled) {
#ifndef NO_XWAYLAND
    // Disable Xwayland and clean up if the user disabled it.
    if (!wantsEnabled) {
        LOG(Log::DEBUG, "XWayland has been disabled, cleaning up...");
        for (auto& w : Desktop::windowState()->windows()) {
            if (!w->backend().isX11())
                continue;
            w->sendClose();
        }
        unsetenv("DISPLAY");
        m_enabled = false;
        return;
    }

    if (!NFsUtils::executableExistsInPath("Xwayland")) {
        // If Xwayland doesn't exist, don't try to start it.
        LOG(Log::DEBUG, "Unable to find XWayland; not starting it.");
        return;
    }

    LOG(Log::DEBUG, "Starting up the XWayland server");

    m_server = makeUnique<CXWaylandServer>();

    if (!m_server->create()) {
        LOG(Log::ERR, "XWayland failed to start: it will not work.");
        return;
    }

    m_enabled = true;
#else
    LOG(Log::DEBUG, "Not starting XWayland: disabled at compile time");
#endif
}

void CXWayland::setCursor(unsigned char* pixData, uint32_t stride, const Vector2D& size, const Vector2D& hotspot) {
#ifndef NO_XWAYLAND
    if (!m_wm) {
        LOG(Log::ERR, "Couldn't set XCursor: no XWM yet");
        return;
    }

    m_wm->setCursor(pixData, stride, size, hotspot);
#endif
}

bool CXWayland::enabled() {
    return m_enabled;
}

float CXWayland::scale() const {
#ifndef NO_XWAYLAND
    static auto PXWLFORCESCALEZERO = CConfigValue<Config::INTEGER>("xwayland:force_zero_scaling");
    if (!*PXWLFORCESCALEZERO || !State::monitorState())
        return 1.F;

    float maxScale = 1.F;
    for (const auto& m : State::monitorState()->monitors()) {
        if (m && std::isfinite(m->m_scale) && m->m_scale > maxScale)
            maxScale = m->m_scale;
    }
    return maxScale;
#else
    return 1.F;
#endif
}

bool CXWayland::isXWaylandClient(const wl_client* client) const {
#ifndef NO_XWAYLAND
    return m_server && client && client == m_server->m_xwaylandClient;
#else
    return false;
#endif
}
