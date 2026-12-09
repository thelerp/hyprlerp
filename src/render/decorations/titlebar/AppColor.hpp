#pragma once

#include "../../../desktop/DesktopTypes.hpp"
#include "../../../helpers/Color.hpp"

#include <hyprutils/math/Box.hpp>
#include <hyprutils/math/Vector2D.hpp>

#include <cstddef>
#include <optional>

namespace TitleBarDecor::AppColor {
    inline constexpr size_t MAX_SAMPLE_WIDTH = 4096;

    struct SSampleSpan {
        double x0    = 0.0;
        double y     = 0.0;
        double step  = 1.0;
        size_t count = 0;
    };

    std::optional<SSampleSpan> computeSampleSpan(const Hyprutils::Math::Vector2D& rootSize, const std::optional<Hyprutils::Math::CBox>& clientGeometry = std::nullopt);

    // Samples the dominant colour along a window's top edge (call with current GL context).
    std::optional<CHyprColor>  top(PHLWINDOW window);
    void                       cleanup();
}
