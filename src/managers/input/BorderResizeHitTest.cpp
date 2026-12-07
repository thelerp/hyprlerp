#include "BorderResizeHitTest.hpp"

#include "../../config/ConfigValue.hpp"
#include "../../desktop/view/window/Window.hpp"
#include "../../desktop/view/window/WindowPresentation.hpp"
#include "../../render/decorations/DecorationPositioner.hpp"
#include "../../render/decorations/IHyprWindowDecoration.hpp"

#include <algorithm>
#include <cmath>

namespace {
    bool isInCurvedCornerOfBox(const CBox& box, int rounding, float roundingPower, int borderSize, const Vector2D& pos) {
        if (borderSize >= rounding || rounding <= 0)
            return false;

        const double x0   = box.x + rounding;
        const double y0   = box.y + rounding;
        const double x1   = box.x + box.width - rounding;
        const double y1   = box.y + box.height - rounding;
        const double rPow = std::pow(sc<double>(rounding), sc<double>(roundingPower));

        if (pos.x < x0 && pos.y < y0)
            return std::pow(x0 - pos.x, roundingPower) + std::pow(y0 - pos.y, roundingPower) > rPow;
        if (pos.x > x1 && pos.y < y0)
            return std::pow(pos.x - x1, roundingPower) + std::pow(y0 - pos.y, roundingPower) > rPow;
        if (pos.x < x0 && pos.y > y1)
            return std::pow(x0 - pos.x, roundingPower) + std::pow(pos.y - y1, roundingPower) > rPow;
        if (pos.x > x1 && pos.y > y1)
            return std::pow(pos.x - x1, roundingPower) + std::pow(pos.y - y1, roundingPower) > rPow;

        return false;
    }
}

namespace Input::BorderResize {
    bool isInCroppedMargin(const PHLWINDOW& window, const Vector2D& pos) {
        return window->clientGeometryCrop().has_value() && !window->geometricBox(Desktop::View::IGeometric::GEOMETRIC_GOAL).containsPoint(pos);
    }

    CBox windowBorderFrameBox(const PHLWINDOW& w) {
        CBox              box    = w->getWindowMainSurfaceBox();
        const auto        RES    = w->getFullWindowReservedArea();
        const double      BORDER = w->presentation().borderSize();
        const SBoxExtents DECO{
            .topLeft     = {std::max(0.0, RES.topLeft.x - BORDER), std::max(0.0, RES.topLeft.y - BORDER)},
            .bottomRight = {std::max(0.0, RES.bottomRight.x - BORDER), std::max(0.0, RES.bottomRight.y - BORDER)},
        };
        return box.addExtents(DECO);
    }

    eBorderIconDirection borderDirectionFor(const PHLWINDOW& w, const Vector2D& mouseCoords) {
        if (!w || w->hasPopupAt(mouseCoords))
            return BORDERICON_NONE;

        if (w->backend().isX11() && w->backend().traits().overrideRedirect)
            return BORDERICON_NONE;

        static auto PEXTENDBORDERGRAB = CConfigValue<Config::INTEGER>("general:extend_border_grab_area");
        const int   BORDERSIZE        = w->presentation().borderSize();
        const int   ROUNDING          = w->presentation().rounding();
        const float ROUNDINGPOWER     = w->presentation().roundingPower();
        const auto  CORNER            = ROUNDING + BORDERSIZE + 10;
        const CBox  box               = windowBorderFrameBox(w);
        const CBox  boxFullGrabInput  = {box.x - *PEXTENDBORDERGRAB - BORDERSIZE, box.y - *PEXTENDBORDERGRAB - BORDERSIZE, box.width + 2 * (*PEXTENDBORDERGRAB + BORDERSIZE),
                                         box.height + 2 * (*PEXTENDBORDERGRAB + BORDERSIZE)};

        if (!boxFullGrabInput.containsPoint(mouseCoords))
            return BORDERICON_NONE;

        if (box.containsPoint(mouseCoords)) {
            if (!isInCurvedCornerOfBox(box, ROUNDING, ROUNDINGPOWER, BORDERSIZE, mouseCoords))
                return BORDERICON_NONE;

            if (mouseCoords.y < box.y + CORNER)
                return mouseCoords.x < box.x + CORNER ? BORDERICON_UP_LEFT : BORDERICON_UP_RIGHT;
            return mouseCoords.x < box.x + CORNER ? BORDERICON_DOWN_LEFT : BORDERICON_DOWN_RIGHT;
        }

        for (auto const& wd : w->presentation().decorations()) {
            if (!(wd->getDecorationFlags() & DECORATION_ALLOWS_MOUSE_INPUT))
                continue;
            if (g_pDecorationPositioner->getWindowDecorationBox(wd.get()).containsPoint(mouseCoords))
                return BORDERICON_NONE;
        }

        if (mouseCoords.y < box.y + CORNER) {
            if (mouseCoords.x < box.x + CORNER)
                return BORDERICON_UP_LEFT;
            if (mouseCoords.x > box.x + box.width - CORNER)
                return BORDERICON_UP_RIGHT;
            return BORDERICON_UP;
        }
        if (mouseCoords.y > box.y + box.height - CORNER) {
            if (mouseCoords.x < box.x + CORNER)
                return BORDERICON_DOWN_LEFT;
            if (mouseCoords.x > box.x + box.width - CORNER)
                return BORDERICON_DOWN_RIGHT;
            return BORDERICON_DOWN;
        }
        if (mouseCoords.x < box.x + CORNER)
            return BORDERICON_LEFT;
        if (mouseCoords.x > box.x + box.width - CORNER)
            return BORDERICON_RIGHT;

        return BORDERICON_NONE;
    }

    Layout::eRectCorner borderDirectionToCorner(eBorderIconDirection dir) {
        switch (dir) {
            case BORDERICON_UP: return Layout::CORNER_TOP;
            case BORDERICON_DOWN: return Layout::CORNER_BOTTOM;
            case BORDERICON_LEFT: return Layout::CORNER_LEFT;
            case BORDERICON_RIGHT: return Layout::CORNER_RIGHT;
            case BORDERICON_UP_LEFT: return Layout::CORNER_TOPLEFT;
            case BORDERICON_UP_RIGHT: return Layout::CORNER_TOPRIGHT;
            case BORDERICON_DOWN_LEFT: return Layout::CORNER_BOTTOMLEFT;
            case BORDERICON_DOWN_RIGHT: return Layout::CORNER_BOTTOMRIGHT;
            default: return Layout::CORNER_NONE;
        }
    }
}
