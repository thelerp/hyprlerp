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

    std::vector<CBox> occupied;
    for (const auto& weakOther : m_parent->space()->targets()) {
        const auto OTHER = weakOther.lock();
        if (!OTHER || OTHER == target || !OTHER->floating())
            continue;

        const auto OTHER_WIN = OTHER->window();
        if (!OTHER_WIN || OTHER_WIN->isHidden())
            continue;

        occupied.emplace_back(OTHER->position());
    }

    if (MODE == "cascade") {
        const double MAX_OFFSET      = std::max(TRAVEL.x, TRAVEL.y);
        const int    MAX_STEPS       = sc<int>(std::floor(MAX_OFFSET / CASCADE_STEP));
        const auto   POS_IS_OCCUPIED = [&occupied](const Vector2D& pos) { return std::ranges::any_of(occupied, [&pos](const CBox& b) { return b.pos() == pos; }); };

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

    constexpr std::array<double, 5> FRACTIONS = {0.5, 0.25, 0.75, 0.0, 1.0};
    CBox                            bestBox   = {CENTER, SIZE};
    double                          bestArea  = std::numeric_limits<double>::max();

    for (const double FY : FRACTIONS) {
        for (const double FX : FRACTIONS) {
            const Vector2D POS = (ORIGIN + TRAVEL * Vector2D{FX, FY}).round();
            const CBox     CANDIDATE{POS, SIZE};

            double         overlapArea = 0.0;
            for (const auto& other : occupied) {
                const CBox INTER = CANDIDATE.intersection(other);
                if (!INTER.empty())
                    overlapArea += INTER.w * INTER.h;
            }

            if (overlapArea <= 0.0)
                return CANDIDATE;

            if (overlapArea < bestArea) {
                bestArea = overlapArea;
                bestBox  = CANDIDATE;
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

