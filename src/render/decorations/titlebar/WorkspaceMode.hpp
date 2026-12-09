#pragma once

#include "../../../desktop/DesktopTypes.hpp"

#include <optional>

namespace TitleBarDecor::WorkspaceMode {
    void                init();
    void                exit();
    void                applyAll();
    void                onOpen(PHLWINDOW window);
    void                onMove(PHLWINDOW window, PHLWORKSPACE workspace);
    void                onFullscreen(PHLWINDOW window);
    std::optional<bool> mode(PHLWORKSPACE workspace);
    void                toggle();
}
