#pragma once

#include "../desktop/DesktopTypes.hpp"
#include "../helpers/memory/Memory.hpp"

namespace Desktop::View {
    class CPopup;
}

namespace EventLoop {
    class CEventLoopTimer;
}

namespace Render::Detail {
    bool isWorkspaceFullscreenWindow(const PHLWINDOW& w);
    bool popupInputAllowsRendering(WP<Desktop::View::CPopup> popup);
    bool shouldRenderPopup(WP<Desktop::View::CPopup> popup, bool workspaceScene);
    void cancelLoopTimer(SP<EventLoop::CEventLoopTimer>& timer);
}
