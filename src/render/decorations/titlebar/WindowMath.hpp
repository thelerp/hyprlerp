#pragma once

// Pure geometry, Motif hints, and state-file helpers for native titlebar decorations.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <iomanip>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>

namespace TitleBarDecor::WindowMath {
    struct Vec2 {
        double x = 0;
        double y = 0;
    };

    struct Rect {
        double x = 0;
        double y = 0;
        double w = 0;
        double h = 0;
    };

    inline Vec2 clamp(const Vec2& value, const Vec2& low, const Vec2& high) {
        return {std::clamp(value.x, low.x, high.x), std::clamp(value.y, low.y, high.y)};
    }

    inline Rect toMonitorLocal(const Rect& global, const Vec2& monitorPosition) {
        return {global.x - monitorPosition.x, global.y - monitorPosition.y, global.w, global.h};
    }

    inline Vec2 round(const Vec2& value) {
        return {std::round(value.x), std::round(value.y)};
    }

    inline Vec2 fittedSize(const Vec2& own, const Vec2& area, const Vec2& cap, double bar) {
        const Vec2 MOST{area.x * cap.x, area.y * cap.y - bar};
        return clamp(own, {}, MOST);
    }

    inline Rect floatingBox(const Rect& area, double bar, const Vec2& cap, const std::optional<Vec2>& remembered, const std::optional<Vec2>& own) {
        Vec2 size;
        if (remembered && remembered->x > 0 && remembered->y > 0)
            size = *remembered;
        else if (own)
            size = fittedSize(*own, {area.w, area.h}, cap, bar);
        else
            size = {area.w * cap.x, area.h * cap.y - bar};

        size = round(clamp(size, {}, {area.w, area.h - bar}));
        return {std::round(area.x + (area.w - size.x) / 2), std::round(area.y + bar + (area.h - bar - size.y) / 2), size.x, size.y};
    }

    struct BarMetrics {
        double height       = 0;
        double button       = 0;
        double gap          = 0;
        double inset        = 0;
        bool   buttonsRight = false;
    };

    inline constexpr int BUTTONS = 3;

    inline double buttonRowWidth(const BarMetrics& metrics) {
        return BUTTONS * metrics.button + (BUTTONS - 1) * metrics.gap;
    }

    // Left: close, minimize, zoom. Right: minimize, zoom, close.
    inline int buttonSlot(int button, bool buttonsRight) {
        static constexpr int RIGHT_SLOT[BUTTONS] = {2, 0, 1};
        return buttonsRight ? RIGHT_SLOT[button] : button;
    }

    inline Rect buttonBox(const Rect& bar, const BarMetrics& metrics, int button) {
        const double STEP = metrics.button + metrics.gap;
        const int    SLOT = buttonSlot(button, metrics.buttonsRight);
        const double X    = metrics.buttonsRight ? bar.x + bar.w - metrics.inset - buttonRowWidth(metrics) + SLOT * STEP : bar.x + metrics.inset + SLOT * STEP;
        return {X, bar.y + (metrics.height - metrics.button) / 2, metrics.button, metrics.button};
    }

    inline Rect barBox(const Rect& window, bool above, double height, double roll) {
        if (above) {
            const double OUT = height * roll;
            return {window.x, window.y - OUT, window.w, OUT};
        }
        return {window.x, window.y, window.w, height};
    }

    // Format: `<floating:0|1> "<workspace>"`
    struct WorkspaceMode {
        bool        floating = false;
        std::string workspace;
    };

    inline std::optional<WorkspaceMode> parseWorkspaceMode(std::string_view line) {
        std::istringstream in{std::string{line}};
        WorkspaceMode      mode;
        if (!(in >> mode.floating >> std::quoted(mode.workspace)) || mode.workspace.empty())
            return std::nullopt;
        return mode;
    }

    // _MOTIF_WM_HINTS: honour MWM_HINTS_DECORATIONS (1<<1) so X11 CSD windows skip SSD bars.
    inline bool motifWantsTitleBar(uint32_t flags, uint32_t decorations) {
        constexpr uint32_t MWM_HINTS_DECORATIONS = 1u << 1;
        constexpr uint32_t MWM_DECOR_ALL         = 1u << 0;
        constexpr uint32_t MWM_DECOR_TITLE       = 1u << 3;
        if (!(flags & MWM_HINTS_DECORATIONS))
            return true;
        return (decorations & (MWM_DECOR_ALL | MWM_DECOR_TITLE)) != 0;
    }
}
