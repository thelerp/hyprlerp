#include "BorderResizeHitTest.hpp"

#include "../../config/ConfigValue.hpp"
#include "../../desktop/view/window/Window.hpp"
#include "../../desktop/view/window/WindowPresentation.hpp"
#include "../../render/decorations/DecorationPositioner.hpp"
#include "../../render/decorations/IHyprWindowDecoration.hpp"

#include <algorithm>
#include <cmath>

namespace {
    bool isInCurvedCornerOfBox(const CBox& box, const Math::SCornerRadii& rounding, float roundingPower, int borderSize, const Vector2D& pos) {
        auto inCorner = [&](float r, double cx, double cy) {
            if (borderSize >= r || r <= 0.F)
                return false;
            return std::pow(std::abs(cx - pos.x), roundingPower) + std::pow(std::abs(cy - pos.y), roundingPower) > std::pow(sc<double>(r), sc<double>(roundingPower));
        };

        if (rounding.topLeft > 0.F && pos.x < box.x + rounding.topLeft && pos.y < box.y + rounding.topLeft)
            return inCorner(rounding.topLeft, box.x + rounding.topLeft, box.y + rounding.topLeft);
        if (rounding.topRight > 0.F && pos.x > box.x + box.width - rounding.topRight && pos.y < box.y + rounding.topRight)
            return inCorner(rounding.topRight, box.x + box.width - rounding.topRight, box.y + rounding.topRight);
        if (rounding.bottomLeft > 0.F && pos.x < box.x + rounding.bottomLeft && pos.y > box.y + box.height - rounding.bottomLeft)
            return inCorner(rounding.bottomLeft, box.x + rounding.bottomLeft, box.y + box.height - rounding.bottomLeft);
        if (rounding.bottomRight > 0.F && pos.x > box.x + box.width - rounding.bottomRight && pos.y > box.y + box.height - rounding.bottomRight)
            return inCorner(rounding.bottomRight, box.x + box.width - rounding.bottomRight, box.y + box.height - rounding.bottomRight);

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
        const int                BORDERSIZE    = w->presentation().borderSize();
        const Math::SCornerRadii ROUNDING      = w->presentation().rounding();
        const float              ROUNDINGPOWER = w->presentation().roundingPower();
        const double             CORNER        = ROUNDING.max() + BORDERSIZE + 10;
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
