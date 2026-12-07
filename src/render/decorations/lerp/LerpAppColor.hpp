#pragma once

#include "../../../desktop/DesktopTypes.hpp"
#include "../../../helpers/Color.hpp"

#include <optional>

namespace LerpDecor::AppColor {
    // Samples the dominant colour along a window's top edge (call with current GL context).
    std::optional<CHyprColor> top(PHLWINDOW window);
}
