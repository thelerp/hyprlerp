#pragma once

#include "InputManager.hpp"
#include "../../layout/LayoutManager.hpp"

namespace Input::BorderResize {
    bool                 isInCroppedMargin(const PHLWINDOW& window, const Vector2D& pos);
    CBox                 windowBorderFrameBox(const PHLWINDOW& window);
    eBorderIconDirection borderDirectionFor(const PHLWINDOW& window, const Vector2D& mouseCoords);
    Layout::eRectCorner  borderDirectionToCorner(eBorderIconDirection dir);
}
