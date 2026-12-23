#pragma once

#include "DefaultFloatingAlgorithm.hpp"

#include "../../../space/Space.hpp"
#include "../../../target/WindowTarget.hpp"
#include "../../../../Compositor.hpp"
#include "../../../../desktop/rule/windowRule/WindowRuleApplicator.hpp"
#include "../../../../desktop/view/window/Window.hpp"
#include "../../../../desktop/view/window/WindowGeometry.hpp"
#include "../../../../ipc/s2/S2.hpp"
#include "../../../../output/Monitor.hpp"

#include <algorithm>
#include <cmath>
#include <format>
#include <optional>
#include <string>

namespace Layout::Floating::Detail {
    constexpr const Vector2D DEFAULT_SIZE              = {640, 400};
    constexpr double         KEEP_ON_SCREEN_X          = 48.0;
    constexpr double         KEEP_ON_SCREEN_Y          = 32.0;
    constexpr double         CASCADE_STEP              = 32.0;
    constexpr int            REMEMBER_DEBOUNCE_MS      = 1000;
    constexpr double         EDGE_TILE_MATCH_TOLERANCE = 3.0;
    constexpr double         EDGE_TILE_CORNER_MULT     = 6.0;
    constexpr double         MIN_FLOATING_DIM          = 5.0;
    constexpr double         SPLIT_SEAM_TOLERANCE      = 6.0;
    constexpr double         SPLIT_MIN_SPAN_OVERLAP    = 4.0;
    constexpr double         SPLIT_MIN_CLIENT_SIZE     = 100.0;
    constexpr double         SPLIT_BORDER_EDGE_SLOP    = 16.0;
    constexpr double         SPLIT_SEAM_GRAB_SLOP      = 24.0;

    inline bool              boxMatchesWithin(const CBox& a, const CBox& b, double tol) {
        return std::abs(a.x - b.x) < tol && std::abs(a.y - b.y) < tol && std::abs(a.w - b.w) < tol && std::abs(a.h - b.h) < tol;
    }

    inline bool isValidRememberedSize(const Vector2D& size) {
        return std::isfinite(size.x) && std::isfinite(size.y) && size.x >= 1.0 && size.y >= 1.0;
    }

    inline bool isEligibleForAutoFloating(const PHLWINDOW& window) {
        if (window->metadata().initialAppID().empty())
            return false;

        if (window->suggestsFloat() || window->backend().parent())
            return false;

        const auto TRAITS = window->backend().traits();
        if (TRAITS.overrideRedirect || TRAITS.fullscreen)
            return false;

        const auto& STATIC = window->m_ruleApplicator->static_;
        return !STATIC.size && !STATIC.position && !STATIC.center.value_or(false) && !STATIC.fullscreen.value_or(false) && !STATIC.maximize.value_or(false) &&
            STATIC.fullscreenStateInternal.value_or(0) == 0;
    }

    inline bool reachableIn(const CBox& b, const CBox& a, double kx, double ky) {
        return b.x + b.w >= a.x + kx && b.x <= a.x + a.w - kx && b.y >= a.y && b.y <= a.y + a.h - ky;
    }

    inline SBoxExtents reservedExtents(const SP<ITarget>& target) {
        return (target && target->window()) ? Desktop::View::WindowGeometry::boxes(*target->window()).reservedExtents : SBoxExtents{};
    }

    inline SBoxExtents interactiveExtents(const SP<ITarget>& target) {
        return (target && target->window()) ? Desktop::View::WindowGeometry::interactiveExtents(*target->window()) : SBoxExtents{};
    }

    inline CBox insetForReserved(const CBox& outer, const SBoxExtents& reserved) {
        return Desktop::View::SWindowBoxContract::contentFromOuter(outer, reserved);
    }

    inline bool fitsSizeHints(const SP<ITarget>& target, const CBox& clientBox) {
        const auto MIN_HINT = target->minSize();
        const auto MAX_HINT = target->maxSize();
        if (MIN_HINT && (clientBox.w < MIN_HINT->x - 1 || clientBox.h < MIN_HINT->y - 1))
            return false;
        if (MAX_HINT && (clientBox.w > MAX_HINT->x + 1 || clientBox.h > MAX_HINT->y + 1))
            return false;
        return true;
    }

    inline CBox relativeToArea(const CBox& outer, const CBox& area) {
        if (area.w <= 0.0 || area.h <= 0.0)
            return {};
        return {
            (outer.x - area.x) / area.w,
            (outer.y - area.y) / area.h,
            outer.w / area.w,
            outer.h / area.h,
        };
    }

    inline void postWindowGeom(const SP<ITarget>& target) {
        if (Core::compositor() && target && target->window() && IPC::Socket2::sock())
            IPC::Socket2::sock()->postEvent({"windowgeom", std::format("{:x}", rc<uintptr_t>(target->window().get()))});
    }

    inline uint8_t tiledEdgesForBox(const CBox& outer, const CBox& area) {
        uint8_t edges = Desktop::View::TILED_EDGE_NONE;
        if (std::abs(outer.x - area.x) <= SPLIT_SEAM_TOLERANCE)
            edges |= Desktop::View::TILED_EDGE_LEFT;
        if (std::abs((outer.x + outer.w) - (area.x + area.w)) <= SPLIT_SEAM_TOLERANCE)
            edges |= Desktop::View::TILED_EDGE_RIGHT;
        if (std::abs(outer.y - area.y) <= SPLIT_SEAM_TOLERANCE)
            edges |= Desktop::View::TILED_EDGE_TOP;
        if (std::abs((outer.y + outer.h) - (area.y + area.h)) <= SPLIT_SEAM_TOLERANCE)
            edges |= Desktop::View::TILED_EDGE_BOTTOM;
        return edges;
    }

    inline Vector2D monitorOriginFor(const SP<CSpace>& space, const SP<ITarget>& target) {
        if (space) {
            if (const auto WS = space->workspace(); WS) {
                if (const auto MON = WS->m_monitor.lock(); MON)
                    return MON->m_position;
            }
        }
        if (target && target->window()) {
            if (const auto MON = target->window()->m_monitor.lock(); MON)
                return MON->m_position;
        }
        return {};
    }

    std::optional<Vector2D> readRememberedSize(const std::string& app);
    void                    recordRememberedSize(const std::string& app, const Vector2D& size);
    void                    flushRememberedSizes();
    void                    saveFloatingBox(const SP<ITarget>& target, const CBox& localBox);
    std::optional<CBox>     takeSavedFloatingBox(const SP<ITarget>& target);
    void                    pruneSavedFloatingBoxes();
}
