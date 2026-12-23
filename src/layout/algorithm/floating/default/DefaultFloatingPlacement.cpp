#include "FloatingInternal.hpp"

#include "../../Algorithm.hpp"
#include "../../../../config/ConfigValue.hpp"
#include "../../../../desktop/state/WindowState.hpp"

#include <algorithm>
#include <cmath>

using namespace Layout;
using namespace Layout::Floating;
using namespace Layout::Floating::Detail;

std::optional<CBox> CDefaultFloatingAlgorithm::placeNewTarget(SP<ITarget> target, const std::optional<Vector2D>& desiredSize, bool hasClientPos, bool posOverridden) {
    const auto WINDOW = target->window();
    if (!WINDOW || !(WINDOW->m_state & Desktop::View::WINDOW_STATE_FIRST_MAP))
        return std::nullopt;

    if (posOverridden || hasClientPos)
        return std::nullopt;

    if (!isEligibleForAutoFloating(WINDOW))
        return std::nullopt;

    static auto        PPLACEMENT = CConfigValue<Config::STRING>("general:floating_placement");
    static auto        PWIDTHCAP  = CConfigValue<Config::FLOAT>("general:floating_width_cap");
    static auto        PHEIGHTCAP = CConfigValue<Config::FLOAT>("general:floating_height_cap");

    const auto         WORK_AREA = m_parent->space()->workArea(true);
    const auto         EXTENTS   = WINDOW->getWindowExtentsUnified(Desktop::View::RESERVED_EXTENTS | Desktop::View::INPUT_EXTENTS);

    const Vector2D     ROOM      = (WORK_AREA.size() - EXTENTS.topLeft - EXTENTS.bottomRight).getComponentMax({1, 1});
    const Vector2D     CAP_SCALE = {std::clamp(sc<double>(*PWIDTHCAP), 0.05, 1.0), std::clamp(sc<double>(*PHEIGHTCAP), 0.05, 1.0)};
    const Vector2D     CAP       = (ROOM * CAP_SCALE).getComponentMax({1, 1});
    const Vector2D     MIN_HINT  = target->minSize().value_or(Vector2D{1, 1}).getComponentMax({1, 1});
    const Vector2D     MAX_HINT  = target->maxSize().value_or(Math::VECTOR2D_MAX).getComponentMax(MIN_HINT);

    const auto         REMEMBERED = readRememberedSize(WINDOW->metadata().initialAppID());
    const Vector2D     PREFERRED  = REMEMBERED.value_or(desiredSize ? desiredSize->clamp({1, 1}, CAP) : CAP);
    const Vector2D     LIMIT      = MAX_HINT.clamp({1, 1}, ROOM).getComponentMax(MIN_HINT);
    const Vector2D     SIZE       = PREFERRED.clamp(MIN_HINT, LIMIT).round();

    const Vector2D     ORIGIN = WORK_AREA.pos() + EXTENTS.topLeft;
    const Vector2D     TRAVEL = (ROOM - SIZE).getComponentMax({0, 0});
    const Vector2D     CENTER = (ORIGIN + TRAVEL / 2.0).round();

    const std::string& MODE = *PPLACEMENT;
    if (MODE == "center")
        return CBox{CENTER, SIZE};

    std::vector<CBox> occupiedClient;
    std::vector<CBox> occupiedOuter;
    for (const auto& weakOther : m_parent->space()->targets()) {
        const auto OTHER = weakOther.lock();
        if (!OTHER || OTHER == target || !OTHER->floating())
            continue;

        const auto OTHER_WIN = OTHER->window();
        if (!OTHER_WIN || OTHER_WIN->isHidden())
            continue;

        const CBox OTHER_POS     = OTHER->position();
        const auto OTHER_EXTENTS = OTHER_WIN->getWindowExtentsUnified(Desktop::View::RESERVED_EXTENTS | Desktop::View::INPUT_EXTENTS);
        occupiedClient.emplace_back(OTHER_POS);
        occupiedOuter.emplace_back(OTHER_POS.copy().addExtents(OTHER_EXTENTS));
    }

    if (MODE == "cascade") {
        const double MAX_OFFSET      = std::max(TRAVEL.x, TRAVEL.y);
        const int    MAX_STEPS       = sc<int>(std::floor(MAX_OFFSET / CASCADE_STEP));
        const auto   POS_IS_OCCUPIED = [&occupiedClient](const Vector2D& pos) {
            return std::ranges::any_of(occupiedClient, [&pos](const CBox& b) { return b.pos() == pos; });
        };

        for (int step = 0; step <= MAX_STEPS; ++step) {
            const double   OFFSET = step * CASCADE_STEP;
            const Vector2D POS    = (CENTER + Vector2D{OFFSET, OFFSET}).clamp(ORIGIN, ORIGIN + TRAVEL).round();
            if (!POS_IS_OCCUPIED(POS))
                return CBox{POS, SIZE};
        }

        for (int step = 1; step <= MAX_STEPS; ++step) {
            const double   OFFSET = step * CASCADE_STEP;
            const Vector2D POS    = (CENTER - Vector2D{OFFSET, OFFSET}).clamp(ORIGIN, ORIGIN + TRAVEL).round();
            if (!POS_IS_OCCUPIED(POS))
                return CBox{POS, SIZE};
        }

        return CBox{CENTER, SIZE};
    }

    constexpr double    SMART_GAP               = 0.0;
    constexpr size_t    MAX_CANDIDATES_PER_AXIS = 24;

    const double        MIN_X = ORIGIN.x;
    const double        MAX_X = ORIGIN.x + TRAVEL.x;
    const double        MIN_Y = ORIGIN.y;
    const double        MAX_Y = ORIGIN.y + TRAVEL.y;

    std::vector<double> candX;
    std::vector<double> candY;
    candX.reserve(3 + occupiedOuter.size() * 2);
    candY.reserve(3 + occupiedOuter.size() * 2);

    auto pushAxis = [](std::vector<double>& axis, double value, double lo, double hi) { axis.push_back(std::round(std::clamp(value, lo, hi))); };

    pushAxis(candX, CENTER.x, MIN_X, MAX_X);
    pushAxis(candX, MIN_X, MIN_X, MAX_X);
    pushAxis(candX, MAX_X, MIN_X, MAX_X);

    pushAxis(candY, CENTER.y, MIN_Y, MAX_Y);
    pushAxis(candY, MIN_Y, MIN_Y, MAX_Y);
    pushAxis(candY, MAX_Y, MIN_Y, MAX_Y);

    for (const auto& o : occupiedOuter) {
        pushAxis(candX, o.x + o.w + EXTENTS.topLeft.x + SMART_GAP, MIN_X, MAX_X);
        pushAxis(candX, o.x - SIZE.x - EXTENTS.bottomRight.x - SMART_GAP, MIN_X, MAX_X);
        pushAxis(candY, o.y + o.h + EXTENTS.topLeft.y + SMART_GAP, MIN_Y, MAX_Y);
        pushAxis(candY, o.y - SIZE.y - EXTENTS.bottomRight.y - SMART_GAP, MIN_Y, MAX_Y);
    }

    auto dedupeAndCap = [](std::vector<double>& axis, double centerVal) {
        std::ranges::sort(axis);
        axis.erase(std::ranges::unique(axis).begin(), axis.end());
        if (axis.size() > MAX_CANDIDATES_PER_AXIS) {
            std::ranges::sort(axis, [centerVal](double a, double b) {
                const double da = std::abs(a - centerVal);
                const double db = std::abs(b - centerVal);
                if (da != db)
                    return da < db;
                return a < b;
            });
            axis.resize(MAX_CANDIDATES_PER_AXIS);
            std::ranges::sort(axis);
        }
    };

    dedupeAndCap(candX, CENTER.x);
    dedupeAndCap(candY, CENTER.y);

    CBox   bestBox    = {CENTER, SIZE};
    double bestArea   = std::numeric_limits<double>::max();
    double bestDistSq = std::numeric_limits<double>::max();

    for (const double Y : candY) {
        for (const double X : candX) {
            const CBox CANDIDATE{Vector2D{X, Y}, SIZE};
            const CBox OUTER = CANDIDATE.copy().addExtents(EXTENTS);

            double     overlapArea = 0.0;
            for (const auto& other : occupiedOuter) {
                const CBox INTER = OUTER.intersection(other);
                if (!INTER.empty())
                    overlapArea += INTER.w * INTER.h;
            }

            const double dx     = X - CENTER.x;
            const double dy     = Y - CENTER.y;
            const double distSq = dx * dx + dy * dy;

            if (overlapArea < bestArea || (overlapArea == bestArea && distSq < bestDistSq)) {
                bestArea   = overlapArea;
                bestDistSq = distSq;
                bestBox    = CANDIDATE;
            }
        }
    }

    return bestBox;
}

CBox CDefaultFloatingAlgorithm::fitBoxInWorkArea(const CBox& box, SP<ITarget> t, bool fully) {
    const auto WORK_AREA = m_parent->space()->workArea(true);
    const auto EXTENTS   = t->window() ? t->window()->getWindowExtentsUnified(Desktop::View::RESERVED_EXTENTS | Desktop::View::INPUT_EXTENTS) : SBoxExtents{};
    CBox       targetBox = box.copy().addExtents(EXTENTS);

    if (fully) {
        targetBox.x = std::max(targetBox.x, WORK_AREA.x);
        targetBox.y = std::max(targetBox.y, WORK_AREA.y);

        if (targetBox.x + targetBox.w > WORK_AREA.x + WORK_AREA.w)
            targetBox.x = WORK_AREA.x + WORK_AREA.w - targetBox.w;

        if (targetBox.y + targetBox.h > WORK_AREA.y + WORK_AREA.h)
            targetBox.y = WORK_AREA.y + WORK_AREA.h - targetBox.h;

    } else {
        // If we'd move offscreen, place centerpoint on nearest edge instead
        if (targetBox.intersection(WORK_AREA).empty()) {

            targetBox.x = std::max(targetBox.x, WORK_AREA.x - (targetBox.w / 2.F));
            targetBox.y = std::max(targetBox.y, WORK_AREA.y - (targetBox.h / 2.F));

            if (targetBox.x > WORK_AREA.x + WORK_AREA.w)
                targetBox.x = WORK_AREA.x + WORK_AREA.w - (targetBox.w / 2.F);

            if (targetBox.y > WORK_AREA.y + WORK_AREA.h)
                targetBox.y = WORK_AREA.y + WORK_AREA.h - (targetBox.h / 2.F);
        }
    }

    return targetBox.addExtents(SBoxExtents{.topLeft = -EXTENTS.topLeft, .bottomRight = -EXTENTS.bottomRight});
}
