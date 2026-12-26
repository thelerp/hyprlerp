#include "FloatingInternal.hpp"
#include "../../../../output/Damage.hpp"

#include "../../Algorithm.hpp"
#include "../../../../animation/AnimationManager.hpp"
#include "../../../../config/ConfigValue.hpp"
#include "../../../../config/shared/animation/AnimationTree.hpp"
#include "../../../../desktop/state/WindowState.hpp"
#include "../../../../fullscreen/FullscreenController.hpp"
#include "../../../../output/MonitorWindowTransaction.hpp"
#include "../../../../render/Renderer.hpp"
#include "../../../../state/MonitorState.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <vector>

using namespace Layout;
using namespace Layout::Floating;
using namespace Layout::Floating::Detail;

namespace {
    bool isFixedSize(const SP<ITarget>& target) {
        const auto MIN_HINT = target->minSize();
        const auto MAX_HINT = target->maxSize();
        return MIN_HINT && MAX_HINT && MIN_HINT->x == MAX_HINT->x && MIN_HINT->y == MAX_HINT->y;
    }

    bool isFullHeightColumn(const CBox& outer, const CBox& area) {
        return std::abs(outer.y - area.y) <= SPLIT_SEAM_TOLERANCE && std::abs(outer.h - area.h) <= SPLIT_SEAM_TOLERANCE && outer.w >= SPLIT_MIN_CLIENT_SIZE &&
            outer.w <= area.w - SPLIT_MIN_CLIENT_SIZE;
    }

    bool touchesEdge(const CBox& outer, const CBox& area, bool leftEdge) {
        return leftEdge ? std::abs(outer.x - area.x) <= SPLIT_SEAM_TOLERANCE : std::abs((outer.x + outer.w) - (area.x + area.w)) <= SPLIT_SEAM_TOLERANCE;
    }

    void raisePair(const PHLWINDOW& partner, const PHLWINDOW& focused) {
        if (!Desktop::windowState())
            return;
        Desktop::windowState()->raise(partner);
        Desktop::windowState()->raise(focused);
    }

    ptrdiff_t windowZOrder(const PHLWINDOW& win) {
        if (!Desktop::windowState())
            return -1;
        const auto& wins = Desktop::windowState()->windows();
        const auto  IT   = std::ranges::find(wins, win);
        return IT == wins.end() ? -1 : std::distance(wins.begin(), IT);
    }
}

void CDefaultFloatingAlgorithm::damagePreview() {
    if (!m_previewDamagedBox.empty())
        Monitor::Damage::box(m_previewDamagedBox);

    if (m_previewAlpha->value() <= 0.F) {
        m_previewDamagedBox = {};
        return;
    }

    const CBox CUR_BOX = {m_previewPos->value(), m_previewSize->value()};
    if (CUR_BOX.empty()) {
        m_previewDamagedBox = {};
        return;
    }

    m_previewDamagedBox = CUR_BOX.copy().expand(2);
    Monitor::Damage::box(m_previewDamagedBox);
}

void CDefaultFloatingAlgorithm::resetPreview() {
    m_previewGoalBox.reset();
    m_previewTarget.reset();
    m_previewAlpha->setValueAndWarp(0.F);
    damagePreview();
}

void CDefaultFloatingAlgorithm::setPreviewGoal(const std::optional<CBox>& box, const SP<ITarget>& target) {
    const bool SAME_EMPTY = !box && !m_previewGoalBox;
    const bool SAME_BOX   = box && m_previewGoalBox && box->pos() == m_previewGoalBox->pos() && box->size() == m_previewGoalBox->size();
    if (SAME_EMPTY || SAME_BOX)
        return;

    static auto PANIMENABLED = CConfigValue<Config::BOOL>("animations:enabled");

    if (!box) {
        m_previewGoalBox.reset();
        m_previewTarget.reset();
        m_previewAlpha->setConfig(Config::animationTree()->getAnimationPropertyConfig("fadeOut"));
        *m_previewAlpha = 0.F;
        if (!*PANIMENABLED)
            m_previewAlpha->warp();
        damagePreview();
        return;
    }

    const bool WAS_HIDDEN = m_previewAlpha->value() <= 0.F;
    m_previewGoalBox      = *box;
    m_previewTarget       = target;

    if (WAS_HIDDEN && target) {
        const CBox START = target->position().addExtents(reservedExtents(target));
        m_previewPos->setValueAndWarp(START.pos());
        m_previewSize->setValueAndWarp(START.size());
    }

    const auto MOVE_CFG = Config::animationTree()->getAnimationPropertyConfig("windowsMove");
    m_previewPos->setConfig(MOVE_CFG);
    m_previewSize->setConfig(MOVE_CFG);
    m_previewAlpha->setConfig(Config::animationTree()->getAnimationPropertyConfig("fadeIn"));

    *m_previewPos   = box->pos();
    *m_previewSize  = box->size();
    *m_previewAlpha = 1.F;

    if (!*PANIMENABLED) {
        m_previewPos->warp();
        m_previewSize->warp();
        m_previewAlpha->warp();
    }

    damagePreview();
}

CDefaultFloatingAlgorithm::SEdgeZoneResult CDefaultFloatingAlgorithm::zoneForSnap(const SP<CSpace>& space, const SP<ITarget>& target, const CBox& area, eFloatingSnap snap) const {
    const double HW           = std::round(area.w / 2.0);
    const double HH           = std::round(area.h / 2.0);
    double       leftColW     = HW;
    double       rightColX    = area.x + HW;
    double       rightColW    = area.w - HW;
    bool         haveLeftCol  = false;
    bool         haveRightCol = false;
    ptrdiff_t    bestLeftZ    = -2;
    ptrdiff_t    bestRightZ   = -2;

    for (const auto& weakT : space->targets()) {
        const auto T = weakT.lock();
        if (!isActiveTiledSibling(T, target))
            continue;
        const CBox OUTER = T->position().addExtents(reservedExtents(T));
        if (!isFullHeightColumn(OUTER, area))
            continue;
        const ptrdiff_t Z = windowZOrder(T->window());
        if (touchesEdge(OUTER, area, true) && (!haveLeftCol || Z >= bestLeftZ)) {
            leftColW    = OUTER.w;
            haveLeftCol = true;
            bestLeftZ   = Z;
        } else if (touchesEdge(OUTER, area, false) && (!haveRightCol || Z >= bestRightZ)) {
            rightColX    = OUTER.x;
            rightColW    = OUTER.w;
            haveRightCol = true;
            bestRightZ   = Z;
        }
    }

    SEdgeZoneResult result;
    switch (snap) {
        case FLOATING_SNAP_LEFT: {
            const double W    = (!haveLeftCol && haveRightCol) ? std::max(SPLIT_MIN_CLIENT_SIZE, rightColX - area.x) : HW;
            result.box        = CBox{area.x, area.y, W, area.h};
            result.tiledEdges = Desktop::View::TILED_EDGE_LEFT | Desktop::View::TILED_EDGE_TOP | Desktop::View::TILED_EDGE_BOTTOM;
            break;
        }
        case FLOATING_SNAP_RIGHT: {
            const double X    = (!haveRightCol && haveLeftCol) ? (area.x + leftColW) : (area.x + HW);
            result.box        = CBox{X, area.y, (area.x + area.w) - X, area.h};
            result.tiledEdges = Desktop::View::TILED_EDGE_RIGHT | Desktop::View::TILED_EDGE_TOP | Desktop::View::TILED_EDGE_BOTTOM;
            break;
        }
        case FLOATING_SNAP_TOP_LEFT:
            result.box        = CBox{area.x, area.y, haveLeftCol ? leftColW : HW, HH};
            result.tiledEdges = Desktop::View::TILED_EDGE_LEFT | Desktop::View::TILED_EDGE_TOP;
            break;
        case FLOATING_SNAP_BOTTOM_LEFT:
            result.box        = CBox{area.x, area.y + HH, haveLeftCol ? leftColW : HW, area.h - HH};
            result.tiledEdges = Desktop::View::TILED_EDGE_LEFT | Desktop::View::TILED_EDGE_BOTTOM;
            break;
        case FLOATING_SNAP_TOP_RIGHT:
            result.box        = CBox{haveRightCol ? rightColX : (area.x + HW), area.y, haveRightCol ? rightColW : (area.w - HW), HH};
            result.tiledEdges = Desktop::View::TILED_EDGE_RIGHT | Desktop::View::TILED_EDGE_TOP;
            break;
        case FLOATING_SNAP_BOTTOM_RIGHT:
            result.box        = CBox{haveRightCol ? rightColX : (area.x + HW), area.y + HH, haveRightCol ? rightColW : (area.w - HW), area.h - HH};
            result.tiledEdges = Desktop::View::TILED_EDGE_RIGHT | Desktop::View::TILED_EDGE_BOTTOM;
            break;
        case FLOATING_SNAP_UP:
            result.box      = area;
            result.maximize = true;
            break;
        default: break;
    }

    if (result.box && !fitsSizeHints(target, insetForReserved(*result.box, reservedExtents(target))))
        return {};

    return result;
}

CDefaultFloatingAlgorithm::SEdgeZoneResult CDefaultFloatingAlgorithm::evaluateEdgeZone(const SP<ITarget>& target, const Vector2D& pointer) const {
    static auto PENABLED            = CConfigValue<Config::BOOL>("general:floating_edge_tiling");
    static auto PTHRESHOLD          = CConfigValue<Config::INTEGER>("general:floating_edge_threshold");
    static auto PALLOWPINFULLSCREEN = CConfigValue<Config::BOOL>("binds:allow_pin_fullscreen");

    if (!*PENABLED || !target || !target->window() || isFixedSize(target))
        return {};

    const auto TARGET_SPACE = target->space() ? target->space() : m_parent->space();
    const auto WORKSPACE    = TARGET_SPACE->workspace();
    auto       monitor      = WORKSPACE ? WORKSPACE->m_monitor.lock() : nullptr;
    if (!monitor)
        monitor = target->window()->m_monitor.lock();
    if (!monitor)
        return {};

    const CBox MON = monitor->logicalBox();
    if (!MON.containsPoint(pointer))
        return {};

    const CBox AREA = TARGET_SPACE->workArea(true);
    if (AREA.empty())
        return {};

    auto hasAdjacentMonitorAt = [&](const Vector2D& probe) {
        for (const auto& m : State::monitorState()->monitors()) {
            if (m && m != monitor && m->m_enabled && m->logicalBox().containsPoint(probe))
                return true;
        }
        return false;
    };

    const double THR        = std::max(sc<int>(*PTHRESHOLD), 1);
    const double CORNER     = THR * EDGE_TILE_CORNER_MULT;
    const bool   LEFT_EDGE  = pointer.x <= MON.x + THR && !hasAdjacentMonitorAt({MON.x - 1.0, pointer.y});
    const bool   RIGHT_EDGE = pointer.x >= MON.x + MON.w - THR && !hasAdjacentMonitorAt({MON.x + MON.w + 0.5, pointer.y});

    if (LEFT_EDGE) {
        const auto SNAP = pointer.y <= MON.y + CORNER ? FLOATING_SNAP_TOP_LEFT : (pointer.y >= MON.y + MON.h - CORNER ? FLOATING_SNAP_BOTTOM_LEFT : FLOATING_SNAP_LEFT);
        return zoneForSnap(TARGET_SPACE, target, AREA, SNAP);
    }
    if (RIGHT_EDGE) {
        const auto SNAP = pointer.y <= MON.y + CORNER ? FLOATING_SNAP_TOP_RIGHT : (pointer.y >= MON.y + MON.h - CORNER ? FLOATING_SNAP_BOTTOM_RIGHT : FLOATING_SNAP_RIGHT);
        return zoneForSnap(TARGET_SPACE, target, AREA, SNAP);
    }
    if (pointer.y <= MON.y + THR && !hasAdjacentMonitorAt({pointer.x, MON.y - 1.0})) {
        if ((target->window()->m_state & Desktop::View::WINDOW_STATE_PINNED) && !*PALLOWPINFULLSCREEN)
            return {};
        return zoneForSnap(TARGET_SPACE, target, AREA, FLOATING_SNAP_UP);
    }

    return {};
}

void CDefaultFloatingAlgorithm::dragBegan(SP<ITarget> target, const Vector2D& pointer) {
    resetPreview();
    pruneExpiredTargets();

    if (!target)
        return;

    if (const auto IT = m_tiledTargets.find(target); IT != m_tiledTargets.end()) {
        const SEdgeTileData RECORD = IT->second;
        m_tiledTargets.erase(IT);
        if (const auto WIN = target->window())
            WIN->backend().setTiledEdges(Desktop::View::TILED_EDGE_NONE);

        const CBox POS      = target->position();
        const auto PRE_SIZE = RECORD.preTileBox.size();
        if (boxMatchesWithin(POS, RECORD.tiledBox, EDGE_TILE_MATCH_TOLERANCE) && PRE_SIZE.x > 0 && PRE_SIZE.y > 0) {
            const auto     RESERVED       = reservedExtents(target);
            const CBox     DEPARTED_OUTER = POS.copy().addExtents(RESERVED);
            const Vector2D REL            = {
                POS.w > 0 ? std::clamp((pointer.x - POS.x) / POS.w, 0.0, 1.0) : 0.5,
                POS.h > 0 ? std::clamp((pointer.y - POS.y) / POS.h, 0.0, 1.0) : 0.5,
            };
            Vector2D newPos = pointer - REL * PRE_SIZE;
            if (RESERVED.topLeft.y > 0 && pointer.y < POS.y && pointer.y >= POS.y - RESERVED.topLeft.y)
                newPos.y = POS.y;
            setTargetGeom(CBox{newPos.round(), PRE_SIZE}, target);
            reclaimSubdividedColumn(target, DEPARTED_OUTER);
        }
    }

    m_dragTarget = target;
    m_preDragBox = target->position();
}

void CDefaultFloatingAlgorithm::dragMoved(SP<ITarget> target, const Vector2D& pointer) {
    const auto ZONE = evaluateEdgeZone(target, pointer);
    setPreviewGoal(ZONE.box, ZONE.box ? target : nullptr);
}

void CDefaultFloatingAlgorithm::dragEnded(SP<ITarget> target, const Vector2D& pointer) {
    const auto ZONE = evaluateEdgeZone(target, pointer);
    setPreviewGoal(std::nullopt, nullptr);

    const CBox PRE_DRAG_BOX = (m_dragTarget.lock() == target && !m_preDragBox.empty()) ? m_preDragBox : (target ? target->position() : CBox{});
    m_dragTarget.reset();
    m_preDragBox = {};

    if (!ZONE.box || !target || !target->window())
        return;

    applyEdgeSnap(target, ZONE, PRE_DRAG_BOX);
}

void CDefaultFloatingAlgorithm::applyEdgeSnap(const SP<ITarget>& target, const SEdgeZoneResult& zone, const CBox& preTileBox) {
    if (!zone.box || !target || !target->window())
        return;

    const auto WIN     = target->window();
    const auto MONITOR = (m_parent && m_parent->space() && m_parent->space()->workspace()) ? m_parent->space()->workspace()->m_monitor.lock() : WIN->m_monitor.lock();
    const Monitor::CLayoutTransactionScope txScope(MONITOR);
    if (zone.maximize) {
        CBox restoreBox = preTileBox;
        if (const auto IT = m_tiledTargets.find(target); IT != m_tiledTargets.end()) {
            if (boxMatchesWithin(target->position(), IT->second.tiledBox, EDGE_TILE_MATCH_TOLERANCE) && IT->second.preTileBox.w > 0 && IT->second.preTileBox.h > 0) {
                restoreBox = IT->second.preTileBox;
                reclaimSubdividedColumn(target, target->position().copy().addExtents(reservedExtents(target)));
            }
            m_tiledTargets.erase(IT);
        }
        WIN->backend().setTiledEdges(Desktop::View::TILED_EDGE_NONE);
        if (!restoreBox.empty()) {
            auto& data   = m_datas[target];
            data.lastBox = restoreBox;
            data.savedLocalBox.reset();
            data.fullSize.reset();
            target->rememberFloatingSize(restoreBox.size());
        }
        Fullscreen::controller()->setFullscreenMode(WIN, Fullscreen::FSMODE_MAXIMIZED, std::nullopt, std::nullopt);
        return;
    }

    initAreaIfUnset();

    auto setGeomWithTransition = [&](const SP<ITarget>& t, const CBox& box) {
        const auto                                                 W        = t ? t->window() : nullptr;
        const Vector2D                                             CUR_SIZE = W ? W->size(Desktop::View::IGeometric::GEOMETRIC_CURRENT) : Vector2D{};
        const bool                                                 RESIZES  = W && (std::abs(box.w - CUR_SIZE.x) > 1.0 || std::abs(box.h - CUR_SIZE.y) > 1.0);
        std::optional<Desktop::View::CWindow::SSizeChangeSnapshot> cap;
        if (RESIZES) {
            W->abortSizeChangeAnimation(false);
            cap = W->captureSizeChangeSnapshot();
        }
        setTargetGeom(box, t);
        if (W && cap.has_value())
            W->beginSizeChangeTransition(std::move(*cap));
    };

    const bool                                                 WAS_FULLSCREEN = Fullscreen::controller()->isFullscreen(WIN);
    std::optional<Desktop::View::CWindow::SSizeChangeSnapshot> winSnap;
    if (WAS_FULLSCREEN) {
        WIN->abortSizeChangeAnimation(false);
        winSnap = WIN->captureSizeChangeSnapshot();
    }

    CBox effectivePreTile = preTileBox;
    if (WAS_FULLSCREEN) {
        Fullscreen::controller()->setFullscreenMode(WIN, Fullscreen::FSMODE_NONE, std::nullopt, std::nullopt);
        WIN->abortSizeChangeAnimation(false);
        effectivePreTile = target->position();
    } else if (const auto IT = m_tiledTargets.find(target); IT != m_tiledTargets.end()) {
        if (boxMatchesWithin(target->position(), IT->second.tiledBox, EDGE_TILE_MATCH_TOLERANCE) && IT->second.preTileBox.w > 0 && IT->second.preTileBox.h > 0)
            effectivePreTile = IT->second.preTileBox;
    }

    const auto RESERVED = reservedExtents(target);
    const CBox DEST_BOX = insetForReserved(*zone.box, RESERVED);
    if (WAS_FULLSCREEN) {
        setTargetGeom(DEST_BOX, target);
        if (winSnap.has_value())
            WIN->beginSizeChangeTransition(std::move(*winSnap));
    } else
        setGeomWithTransition(target, DEST_BOX);
    WIN->backend().setTiledEdges(zone.tiledEdges);

    const CBox TILED_BOX = target->position();
    const CBox OUTER_BOX = TILED_BOX.copy().addExtents(RESERVED);
    const auto SPACE     = m_parent ? m_parent->space() : nullptr;
    const CBox AREA      = SPACE ? SPACE->workArea(true) : CBox{};

    m_tiledTargets[target] = {
        .preTileBox = effectivePreTile,
        .tiledBox   = TILED_BOX,
        .relArea    = relativeToArea(OUTER_BOX, AREA),
    };

    // Shrink any snapped or maximized sibling that strictly contains this zone into the remaining half.
    if (!SPACE || AREA.empty())
        return;

    auto computeComplement = [&](const CBox& otherOuter, bool allowQuarterHalfSplit) -> std::optional<CBox> {
        const bool SAME_COL = std::abs(otherOuter.x - OUTER_BOX.x) <= SPLIT_SEAM_TOLERANCE && std::abs(otherOuter.w - OUTER_BOX.w) <= SPLIT_SEAM_TOLERANCE;
        const bool SAME_ROW = std::abs(otherOuter.y - OUTER_BOX.y) <= SPLIT_SEAM_TOLERANCE && std::abs(otherOuter.h - OUTER_BOX.h) <= SPLIT_SEAM_TOLERANCE;

        if (SAME_COL && otherOuter.h > OUTER_BOX.h + SPLIT_MIN_CLIENT_SIZE) {
            if (OUTER_BOX.y > otherOuter.y + SPLIT_MIN_CLIENT_SIZE && std::abs((OUTER_BOX.y + OUTER_BOX.h) - (otherOuter.y + otherOuter.h)) <= SPLIT_SEAM_TOLERANCE)
                return CBox{otherOuter.x, otherOuter.y, otherOuter.w, OUTER_BOX.y - otherOuter.y};
            if (std::abs(OUTER_BOX.y - otherOuter.y) <= SPLIT_SEAM_TOLERANCE && OUTER_BOX.y + OUTER_BOX.h < otherOuter.y + otherOuter.h - SPLIT_MIN_CLIENT_SIZE) {
                const double NEW_Y = OUTER_BOX.y + OUTER_BOX.h;
                return CBox{otherOuter.x, NEW_Y, otherOuter.w, (otherOuter.y + otherOuter.h) - NEW_Y};
            }
        } else if (SAME_ROW && otherOuter.w > OUTER_BOX.w + SPLIT_MIN_CLIENT_SIZE) {
            if (OUTER_BOX.x > otherOuter.x + SPLIT_MIN_CLIENT_SIZE && std::abs((OUTER_BOX.x + OUTER_BOX.w) - (otherOuter.x + otherOuter.w)) <= SPLIT_SEAM_TOLERANCE)
                return CBox{otherOuter.x, otherOuter.y, OUTER_BOX.x - otherOuter.x, otherOuter.h};
            if (std::abs(OUTER_BOX.x - otherOuter.x) <= SPLIT_SEAM_TOLERANCE && OUTER_BOX.x + OUTER_BOX.w < otherOuter.x + otherOuter.w - SPLIT_MIN_CLIENT_SIZE) {
                const double NEW_X = OUTER_BOX.x + OUTER_BOX.w;
                return CBox{NEW_X, otherOuter.y, (otherOuter.x + otherOuter.w) - NEW_X, otherOuter.h};
            }
        } else if (allowQuarterHalfSplit && otherOuter.w > OUTER_BOX.w + SPLIT_MIN_CLIENT_SIZE) {
            if (std::abs(OUTER_BOX.x - otherOuter.x) <= SPLIT_SEAM_TOLERANCE) {
                const double NEW_X = OUTER_BOX.x + OUTER_BOX.w;
                return CBox{NEW_X, otherOuter.y, (otherOuter.x + otherOuter.w) - NEW_X, otherOuter.h};
            }
            if (std::abs((OUTER_BOX.x + OUTER_BOX.w) - (otherOuter.x + otherOuter.w)) <= SPLIT_SEAM_TOLERANCE)
                return CBox{otherOuter.x, otherOuter.y, OUTER_BOX.x - otherOuter.x, otherOuter.h};
        }
        return std::nullopt;
    };

    std::vector<std::pair<ptrdiff_t, SP<ITarget>>> maximizedCandidates;

    for (const auto& weakOther : SPACE->targets()) {
        const auto OTHER = weakOther.lock();
        if (!OTHER || OTHER == target || !OTHER->floating())
            continue;
        const auto OW = OTHER->window();
        if (!OW || !OW->mapped() || OW->isHidden() || (OW->m_state & Desktop::View::WINDOW_STATE_PINNED))
            continue;

        if (Fullscreen::controller()->getFullscreenModes(OW).internal == Fullscreen::FSMODE_MAXIMIZED) {
            maximizedCandidates.emplace_back(windowZOrder(OW), OTHER);
            continue;
        }

        if (!isActiveTiledSibling(OTHER, target))
            continue;

        const auto INITIAL_RES = reservedExtents(OTHER);
        const CBox OTHER_OUTER = OTHER->position().addExtents(INITIAL_RES);
        const auto COMP_OUTER  = computeComplement(OTHER_OUTER, false);
        if (!COMP_OUTER)
            continue;

        const CBox COMP_CLIENT = insetForReserved(*COMP_OUTER, INITIAL_RES);
        if (!fitsSizeHints(OTHER, COMP_CLIENT))
            continue;

        setGeomWithTransition(OTHER, COMP_CLIENT);
        OW->backend().setTiledEdges(tiledEdgesForBox(*COMP_OUTER, AREA));
        OTHER->damageEntire();
        syncTiledRecord(OTHER, INITIAL_RES, AREA);
    }

    // Only un-maximize and split the single highest Z-order maximized sibling.
    std::ranges::sort(maximizedCandidates, [](const auto& a, const auto& b) { return a.first > b.first; });
    for (const auto& [_, OTHER] : maximizedCandidates) {
        const auto OW          = OTHER->window();
        const auto INITIAL_RES = reservedExtents(OTHER);
        const auto COMP_OUTER  = computeComplement(AREA, true);
        if (!COMP_OUTER || !fitsSizeHints(OTHER, insetForReserved(*COMP_OUTER, INITIAL_RES)))
            continue;

        Fullscreen::controller()->setFullscreenMode(OW, Fullscreen::FSMODE_NONE, std::nullopt, std::nullopt);
        const CBox OTHER_PRE   = OTHER->position();
        const auto OTHER_RES   = reservedExtents(OTHER);
        const CBox COMP_CLIENT = insetForReserved(*COMP_OUTER, OTHER_RES);
        if (!fitsSizeHints(OTHER, COMP_CLIENT)) {
            Fullscreen::controller()->setFullscreenMode(OW, Fullscreen::FSMODE_MAXIMIZED, std::nullopt, std::nullopt);
            continue;
        }
        setTargetGeom(COMP_CLIENT, OTHER);
        OW->backend().setTiledEdges(tiledEdgesForBox(*COMP_OUTER, AREA));
        OTHER->damageEntire();
        m_tiledTargets[OTHER] = {
            .preTileBox = OTHER_PRE,
            .tiledBox   = OTHER->position(),
            .relArea    = relativeToArea(OTHER->position().copy().addExtents(OTHER_RES), AREA),
        };
        raisePair(OW, WIN);
        break;
    }
}

bool CDefaultFloatingAlgorithm::trySwapOppositeHalf(const SP<CSpace>& space, const SP<ITarget>& target, const CBox& area, eFloatingSnap snap) {
    if (snap != FLOATING_SNAP_LEFT && snap != FLOATING_SNAP_RIGHT)
        return false;

    const auto WIN = target->window();
    if (Fullscreen::controller()->isFullscreen(WIN))
        return false;

    const auto SELF_IT = m_tiledTargets.find(target);
    if (SELF_IT == m_tiledTargets.end() || !boxMatchesWithin(target->position(), SELF_IT->second.tiledBox, EDGE_TILE_MATCH_TOLERANCE))
        return false;

    const auto SELF_RES    = reservedExtents(target);
    const CBox SELF_OUTER  = target->position().copy().addExtents(SELF_RES);
    const bool GOING_RIGHT = snap == FLOATING_SNAP_RIGHT;
    if (!isFullHeightColumn(SELF_OUTER, area) || !touchesEdge(SELF_OUTER, area, GOING_RIGHT))
        return false;

    SP<ITarget> partner;
    ptrdiff_t   bestZ = -2;
    for (const auto& weakT : space->targets()) {
        const auto T = weakT.lock();
        if (!isActiveTiledSibling(T, target))
            continue;
        const CBox OUTER = T->position().addExtents(reservedExtents(T));
        if (!isFullHeightColumn(OUTER, area) || !touchesEdge(OUTER, area, !GOING_RIGHT))
            continue;
        const ptrdiff_t Z = windowZOrder(T->window());
        if (!partner || Z >= bestZ) {
            partner = T;
            bestZ   = Z;
        }
    }
    if (!partner)
        return false;

    const double SELF_W      = std::clamp(std::round(SELF_OUTER.w), SPLIT_MIN_CLIENT_SIZE, area.w - SPLIT_MIN_CLIENT_SIZE);
    const double PARTNER_W   = area.w - SELF_W;
    const CBox   NEW_SELF    = GOING_RIGHT ? CBox{area.x + PARTNER_W, area.y, SELF_W, area.h} : CBox{area.x, area.y, SELF_W, area.h};
    const CBox   NEW_PARTNER = GOING_RIGHT ? CBox{area.x, area.y, PARTNER_W, area.h} : CBox{area.x + SELF_W, area.y, PARTNER_W, area.h};

    const auto   PARTNER_RES    = reservedExtents(partner);
    const CBox   SELF_CLIENT    = insetForReserved(NEW_SELF, SELF_RES);
    const CBox   PARTNER_CLIENT = insetForReserved(NEW_PARTNER, PARTNER_RES);
    if (!fitsSizeHints(target, SELF_CLIENT) || !fitsSizeHints(partner, PARTNER_CLIENT))
        return false;

    setTargetGeom(SELF_CLIENT, target);
    WIN->backend().setTiledEdges(tiledEdgesForBox(NEW_SELF, area));
    target->damageEntire();
    syncTiledRecord(target, SELF_RES, area);

    setTargetGeom(PARTNER_CLIENT, partner);
    partner->window()->backend().setTiledEdges(tiledEdgesForBox(NEW_PARTNER, area));
    partner->damageEntire();
    syncTiledRecord(partner, PARTNER_RES, area);

    raisePair(partner->window(), WIN);
    return true;
}

bool CDefaultFloatingAlgorithm::snapTarget(SP<ITarget> target, eFloatingSnap snap) {
    pruneExpiredTargets();

    if (!target || !target->window() || !m_parent || !m_parent->space())
        return false;

    const auto WIN   = target->window();
    const auto SPACE = m_parent->space();
    const CBox AREA  = SPACE->workArea(true);
    if (AREA.empty())
        return false;

    if (snap == FLOATING_SNAP_DOWN) {
        if (Fullscreen::controller()->isFullscreen(WIN)) {
            Fullscreen::controller()->setFullscreenMode(WIN, Fullscreen::FSMODE_NONE, std::nullopt, std::nullopt);
            return true;
        }
        if (const auto IT = m_tiledTargets.find(target); IT != m_tiledTargets.end()) {
            const SEdgeTileData RECORD = IT->second;
            const CBox          POS    = target->position();
            m_tiledTargets.erase(IT);
            WIN->backend().setTiledEdges(Desktop::View::TILED_EDGE_NONE);
            if (RECORD.preTileBox.w > 0 && RECORD.preTileBox.h > 0) {
                const bool MATCHED        = boxMatchesWithin(POS, RECORD.tiledBox, EDGE_TILE_MATCH_TOLERANCE);
                const CBox DEPARTED_OUTER = POS.copy().addExtents(reservedExtents(target));
                const CBox RESTORE_BOX    = fitBoxInWorkArea(RECORD.preTileBox, target);
                WIN->abortSizeChangeAnimation(false);
                auto cap = WIN->captureSizeChangeSnapshot();
                setTargetGeom(RESTORE_BOX, target);
                if (cap.has_value())
                    WIN->beginSizeChangeTransition(std::move(*cap));
                if (MATCHED)
                    reclaimSubdividedColumn(target, DEPARTED_OUTER);
            }
            return true;
        }
        WIN->setMinimized(true);
        return true;
    }

    if (snap == FLOATING_SNAP_UP) {
        static auto PALLOWPINFULLSCREEN = CConfigValue<Config::BOOL>("binds:allow_pin_fullscreen");
        if ((WIN->m_state & Desktop::View::WINDOW_STATE_PINNED) && !*PALLOWPINFULLSCREEN)
            return false;
        if (Fullscreen::controller()->getFullscreenModes(WIN).internal == Fullscreen::FSMODE_MAXIMIZED)
            return true;
        applyEdgeSnap(target, {.box = AREA, .maximize = true}, target->position());
        return true;
    }

    if (isFixedSize(target))
        return false;

    if (trySwapOppositeHalf(SPACE, target, AREA, snap))
        return true;

    const auto ZONE = zoneForSnap(SPACE, target, AREA, snap);
    if (!ZONE.box)
        return false;

    applyEdgeSnap(target, ZONE, target->position());
    return true;
}

uint8_t CDefaultFloatingAlgorithm::resizeDragBegan(SP<ITarget> target, eRectCorner corner, const Vector2D& pointer, bool forcedEdge) {
    if (m_splitResize.active)
        resizeDragEnded(m_splitResize.target.lock());

    pruneExpiredTargets();

    if (!target || !target->window() || !m_parent || !m_parent->space())
        return 0;

    const auto IT = m_tiledTargets.find(target);
    if (IT == m_tiledTargets.end() || !boxMatchesWithin(target->position(), IT->second.tiledBox, EDGE_TILE_MATCH_TOLERANCE))
        return 0;

    const auto SPACE = m_parent->space();
    const CBox AREA  = SPACE->workArea(true);
    if (AREA.empty())
        return 0;

    const auto makeMember = [](const SP<ITarget>& t) {
        const auto     RES = reservedExtents(t);
        const Vector2D LO  = t->minSize().value_or(Vector2D{MIN_FLOATING_DIM, MIN_FLOATING_DIM}).getComponentMax({MIN_FLOATING_DIM, MIN_FLOATING_DIM});
        const Vector2D HI  = t->maxSize().value_or(Math::VECTOR2D_MAX).getComponentMax(LO);
        return SSplitResizeMember{
            .target        = t,
            .startOuter    = t->position().addExtents(RES),
            .reserved      = RES,
            .minClientSize = LO,
            .maxClientSize = HI,
        };
    };

    const auto                      SELF_MEMBER = makeMember(target);
    const CBox                      SELF_OUTER  = SELF_MEMBER.startOuter;

    std::vector<SSplitResizeMember> candidates;
    for (const auto& weakT : SPACE->targets()) {
        const auto T = weakT.lock();
        if (isActiveTiledSibling(T, target))
            candidates.push_back(makeMember(T));
    }

    if (candidates.empty())
        return 0;

    const auto hasTarget = [](const std::vector<SSplitResizeMember>& list, const SP<ITarget>& t) {
        return std::ranges::any_of(list, [&](const SSplitResizeMember& m) { return m.target.lock() == t; });
    };

    // Collect connected tiled siblings on both sides of an interior horizontal or vertical seam.
    const auto collectAxis = [&](bool xAxis, bool highEdge, double& outSeam, std::vector<SSplitResizeMember>& outBefore, std::vector<SSplitResizeMember>& outAfter) -> bool {
        const auto   posA = [&](const CBox& b) { return xAxis ? b.x : b.y; };
        const auto   lenA = [&](const CBox& b) { return xAxis ? b.w : b.h; };
        const auto   posB = [&](const CBox& b) { return xAxis ? b.y : b.x; };
        const auto   lenB = [&](const CBox& b) { return xAxis ? b.h : b.w; };
        const auto   ptrA = xAxis ? pointer.x : pointer.y;
        const auto   ptrB = xAxis ? pointer.y : pointer.x;

        const double SEAM        = highEdge ? (posA(SELF_OUTER) + lenA(SELF_OUTER)) : posA(SELF_OUTER);
        const bool   INTERIOR    = SEAM > posA(AREA) + SPLIT_SEAM_TOLERANCE && SEAM < posA(AREA) + lenA(AREA) - SPLIT_SEAM_TOLERANCE;
        const bool ON_CROSS_EDGE = std::abs(ptrB - posB(SELF_OUTER)) <= SPLIT_BORDER_EDGE_SLOP || std::abs(ptrB - (posB(SELF_OUTER) + lenB(SELF_OUTER))) <= SPLIT_BORDER_EDGE_SLOP;
        if (!INTERIOR || (!forcedEdge && ON_CROSS_EDGE && std::abs(ptrA - SEAM) > SPLIT_SEAM_GRAB_SLOP))
            return false;

        std::vector<SSplitResizeMember> beforeSide;
        std::vector<SSplitResizeMember> afterSide;
        (highEdge ? beforeSide : afterSide).push_back(SELF_MEMBER);

        double spanMin = posB(SELF_OUTER);
        double spanMax = spanMin + lenB(SELF_OUTER);
        bool   added   = true;
        while (added) {
            added = false;
            for (const auto& c : candidates) {
                const auto CT = c.target.lock();
                if (!CT || hasTarget(beforeSide, CT) || hasTarget(afterSide, CT))
                    continue;
                const double OVERLAP = std::min(spanMax, posB(c.startOuter) + lenB(c.startOuter)) - std::max(spanMin, posB(c.startOuter));
                if (OVERLAP <= SPLIT_MIN_SPAN_OVERLAP)
                    continue;
                if (std::abs((posA(c.startOuter) + lenA(c.startOuter)) - SEAM) <= SPLIT_SEAM_TOLERANCE) {
                    beforeSide.push_back(c);
                } else if (std::abs(posA(c.startOuter) - SEAM) <= SPLIT_SEAM_TOLERANCE) {
                    afterSide.push_back(c);
                } else {
                    continue;
                }
                spanMin = std::min(spanMin, posB(c.startOuter));
                spanMax = std::max(spanMax, posB(c.startOuter) + lenB(c.startOuter));
                added   = true;
            }
        }

        if (beforeSide.empty() || afterSide.empty())
            return false;

        outSeam   = SEAM;
        outBefore = std::move(beforeSide);
        outAfter  = std::move(afterSide);
        return true;
    };

    SSplitResizeState state;
    state.target = target;

    if (edgeLeft(corner) || edgeRight(corner))
        state.hasX = collectAxis(true, edgeRight(corner), state.startSeamX, state.leftSide, state.rightSide);

    if (edgeTop(corner) || edgeBottom(corner))
        state.hasY = collectAxis(false, edgeBottom(corner), state.startSeamY, state.topSide, state.bottomSide);

    if (!state.hasX && !state.hasY)
        return 0;

    state.active  = true;
    m_splitResize = std::move(state);

    for (const auto* list : {&m_splitResize.leftSide, &m_splitResize.rightSide, &m_splitResize.topSide, &m_splitResize.bottomSide}) {
        for (const auto& m : *list) {
            if (const auto T = m.target.lock(); T && T != target && T->window())
                T->window()->backend().setResizing(true);
        }
    }

    return (m_splitResize.hasX ? 1 : 0) | (m_splitResize.hasY ? 2 : 0);
}

bool CDefaultFloatingAlgorithm::resizeDragMoved(SP<ITarget> target, const Vector2D& delta, eRectCorner /*corner*/) {
    if (!m_splitResize.active || m_splitResize.target.lock() != target || !m_parent || !m_parent->space())
        return false;

    const CBox AREA = m_parent->space()->workArea(true);

    const auto clampSeam = [](bool xAxis, double startSeam, double deltaAxis, const std::vector<SSplitResizeMember>& beforeSide,
                              const std::vector<SSplitResizeMember>& afterSide) -> double {
        double lo     = -1e9;
        double hi     = 1e9;
        auto   bounds = [&](const SSplitResizeMember& m, double& outMinLen, double& outMaxLen) {
            const double PAD   = xAxis ? (m.reserved.topLeft.x + m.reserved.bottomRight.x) : (m.reserved.topLeft.y + m.reserved.bottomRight.y);
            const double MIN_C = xAxis ? m.minClientSize.x : m.minClientSize.y;
            const double MAX_C = xAxis ? m.maxClientSize.x : m.maxClientSize.y;
            const double FLOOR = std::min(SPLIT_MIN_CLIENT_SIZE, MAX_C);
            outMinLen          = std::max(MIN_C, FLOOR) + PAD;
            outMaxLen          = MAX_C < 1e8 ? (MAX_C + PAD) : 1e9;
        };
        for (const auto& m : beforeSide) {
            double minLen = 0.0, maxLen = 0.0;
            bounds(m, minLen, maxLen);
            const double ORIGIN = xAxis ? m.startOuter.x : m.startOuter.y;
            lo                  = std::max(lo, ORIGIN + minLen);
            hi                  = std::min(hi, ORIGIN + maxLen);
        }
        for (const auto& m : afterSide) {
            double minLen = 0.0, maxLen = 0.0;
            bounds(m, minLen, maxLen);
            const double FAR = xAxis ? (m.startOuter.x + m.startOuter.w) : (m.startOuter.y + m.startOuter.h);
            hi               = std::min(hi, FAR - minLen);
            lo               = std::max(lo, FAR - maxLen);
        }
        return lo <= hi ? std::round(std::clamp(startSeam + deltaAxis, lo, hi)) : startSeam;
    };

    const double SEAM_X = m_splitResize.hasX ? clampSeam(true, m_splitResize.startSeamX, delta.x, m_splitResize.leftSide, m_splitResize.rightSide) : m_splitResize.startSeamX;
    const double SEAM_Y = m_splitResize.hasY ? clampSeam(false, m_splitResize.startSeamY, delta.y, m_splitResize.topSide, m_splitResize.bottomSide) : m_splitResize.startSeamY;

    struct SUpdatedOuter {
        SP<ITarget> target;
        CBox        outer;
        SBoxExtents reserved;
    };
    std::vector<SUpdatedOuter> updates;
    const auto                 findOrAdd = [&](const SSplitResizeMember& m) -> SUpdatedOuter* {
        const auto T = m.target.lock();
        if (!T)
            return nullptr;
        for (auto& u : updates) {
            if (u.target == T)
                return &u;
        }
        updates.push_back({.target = T, .outer = m.startOuter, .reserved = m.reserved});
        return &updates.back();
    };

    if (m_splitResize.hasX) {
        for (const auto& m : m_splitResize.leftSide) {
            if (auto* u = findOrAdd(m))
                u->outer.w = std::max(1.0, SEAM_X - u->outer.x);
        }
        for (const auto& m : m_splitResize.rightSide) {
            if (auto* u = findOrAdd(m)) {
                const double RIGHT = u->outer.x + u->outer.w;
                u->outer.x         = SEAM_X;
                u->outer.w         = std::max(1.0, RIGHT - SEAM_X);
            }
        }
    }

    if (m_splitResize.hasY) {
        for (const auto& m : m_splitResize.topSide) {
            if (auto* u = findOrAdd(m))
                u->outer.h = std::max(1.0, SEAM_Y - u->outer.y);
        }
        for (const auto& m : m_splitResize.bottomSide) {
            if (auto* u = findOrAdd(m)) {
                const double BOT = u->outer.y + u->outer.h;
                u->outer.y       = SEAM_Y;
                u->outer.h       = std::max(1.0, BOT - SEAM_Y);
            }
        }
    }

    const auto                             MONITOR = (m_parent && m_parent->space() && m_parent->space()->workspace()) ? m_parent->space()->workspace()->m_monitor.lock() : nullptr;
    const Monitor::CLayoutTransactionScope txScope(MONITOR);
    for (const auto& u : updates) {
        setTargetGeom(insetForReserved(u.outer, u.reserved), u.target);
        u.target->warpPositionSize();
        u.target->damageEntire();
        syncTiledRecord(u.target, u.reserved, AREA);
    }

    return true;
}

void CDefaultFloatingAlgorithm::resizeDragEnded(SP<ITarget> target) {
    if (!m_splitResize.active)
        return;

    for (const auto* list : {&m_splitResize.leftSide, &m_splitResize.rightSide, &m_splitResize.topSide, &m_splitResize.bottomSide}) {
        for (const auto& m : *list) {
            if (const auto T = m.target.lock(); T && T != target && T->window())
                T->window()->backend().setResizing(false);
        }
    }

    m_splitResize = {};
}

std::optional<CBox> CDefaultFloatingAlgorithm::dragPreview() const {
    if (!m_previewGoalBox || m_previewTarget.expired())
        return std::nullopt;

    return m_previewGoalBox;
}

std::optional<SDragPreviewState> CDefaultFloatingAlgorithm::dragPreviewState() const {
    if (m_previewGoalBox && m_previewTarget.expired())
        return std::nullopt;

    const float ALPHA      = m_previewAlpha->value();
    const float GOAL_ALPHA = m_previewAlpha->goal();
    if (ALPHA <= 0.F && GOAL_ALPHA <= 0.F)
        return std::nullopt;

    return SDragPreviewState{
        .box       = {m_previewPos->value(), m_previewSize->value()},
        .goalBox   = {m_previewPos->goal(), m_previewSize->goal()},
        .alpha     = ALPHA,
        .goalAlpha = GOAL_ALPHA,
    };
}

bool CDefaultFloatingAlgorithm::isActiveTiledSibling(const SP<ITarget>& t, const SP<ITarget>& exclude) const {
    if (!t || t == exclude || !t->floating())
        return false;
    const auto W = t->window();
    if (!W || !W->mapped() || W->isHidden() || (W->m_state & Desktop::View::WINDOW_STATE_PINNED) || Fullscreen::controller()->isFullscreen(W))
        return false;
    const auto IT = m_tiledTargets.find(t);
    return IT != m_tiledTargets.end() && boxMatchesWithin(t->position(), IT->second.tiledBox, EDGE_TILE_MATCH_TOLERANCE);
}

void CDefaultFloatingAlgorithm::syncTiledRecord(const SP<ITarget>& t, const SBoxExtents& reserved, const CBox& area) {
    const auto IT = m_tiledTargets.find(t);
    if (IT == m_tiledTargets.end())
        return;
    const CBox TILED_BOX = t->position();
    IT->second.tiledBox  = TILED_BOX;
    if (area.w > 0.0 && area.h > 0.0)
        IT->second.relArea = relativeToArea(TILED_BOX.copy().addExtents(reserved), area);
}

void CDefaultFloatingAlgorithm::reclaimSubdividedColumn(const SP<ITarget>& departed, const CBox& departedOuter) {
    const auto SPACE = m_parent ? m_parent->space() : nullptr;
    if (!SPACE)
        return;

    const CBox AREA = SPACE->workArea(true);
    if (AREA.empty() || departedOuter.h >= AREA.h - SPLIT_MIN_CLIENT_SIZE)
        return;

    SP<ITarget> partner;
    CBox        partnerOuter;
    SBoxExtents partnerRes;
    int         matches = 0;

    for (const auto& weakT : SPACE->targets()) {
        const auto T = weakT.lock();
        if (!isActiveTiledSibling(T, departed))
            continue;

        const auto RES   = reservedExtents(T);
        const CBox OUTER = T->position().addExtents(RES);
        if (std::abs(OUTER.x - departedOuter.x) > SPLIT_SEAM_TOLERANCE || std::abs(OUTER.w - departedOuter.w) > SPLIT_SEAM_TOLERANCE)
            continue;

        const bool TOUCHES_ABOVE = std::abs((OUTER.y + OUTER.h) - departedOuter.y) <= SPLIT_SEAM_TOLERANCE;
        const bool TOUCHES_BELOW = std::abs(OUTER.y - (departedOuter.y + departedOuter.h)) <= SPLIT_SEAM_TOLERANCE;
        if (!TOUCHES_ABOVE && !TOUCHES_BELOW)
            continue;

        partner      = T;
        partnerOuter = OUTER;
        partnerRes   = RES;
        ++matches;
    }

    if (matches != 1 || !partner)
        return;

    const double NEW_Y = std::min(partnerOuter.y, departedOuter.y);
    const double NEW_B = std::max(partnerOuter.y + partnerOuter.h, departedOuter.y + departedOuter.h);
    const CBox   UNION_OUTER{partnerOuter.x, NEW_Y, partnerOuter.w, std::max(1.0, NEW_B - NEW_Y)};
    const CBox   NEW_CLIENT = insetForReserved(UNION_OUTER, partnerRes);
    if (!fitsSizeHints(partner, NEW_CLIENT))
        return;

    setTargetGeom(NEW_CLIENT, partner);
    partner->window()->backend().setTiledEdges(tiledEdgesForBox(UNION_OUTER, AREA));
    partner->damageEntire();
    syncTiledRecord(partner, partnerRes, AREA);
}
