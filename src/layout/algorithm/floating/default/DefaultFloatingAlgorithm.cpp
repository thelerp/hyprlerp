#include "DefaultFloatingAlgorithm.hpp"
#include "../../../../output/Damage.hpp"
#include "FloatingInternal.hpp"

#include "../../Algorithm.hpp"

#include "../../../target/WindowTarget.hpp"
#include "../../../space/Space.hpp"

#include "../../../../animation/AnimationManager.hpp"
#include "../../../../config/ConfigManager.hpp"
#include "../../../../config/ConfigValue.hpp"
#include "../../../../config/shared/animation/AnimationTree.hpp"
#include "../../../../desktop/rule/windowRule/WindowRuleApplicator.hpp"
#include "../../../../desktop/state/WindowState.hpp"
#include "../../../../desktop/view/window/Window.hpp"
#include "../../../../event/EventBus.hpp"
#include "../../../../fullscreen/FullscreenController.hpp"
#include "../../../../fullscreen/handler/FullscreenHandler.hpp"
#include "../../../../output/Monitor.hpp"
#include "../../../../protocols/SessionManagement.hpp"
#include "../../../../render/Renderer.hpp"
#include "../../../../state/MonitorState.hpp"
#include "../../../../desktop/view/window/Window.hpp"

#include <algorithm>
#include <cmath>

using namespace Layout;
using namespace Layout::Floating;
using namespace Layout::Floating::Detail;

CDefaultFloatingAlgorithm::CDefaultFloatingAlgorithm() {
    if (Event::bus()) {
        m_windowCloseListener = Event::bus()->m_events.window.close.listen([this](PHLWINDOW window) { recordTargetSize(window); });

        m_exitListener = Event::bus()->m_events.exit.listen([this] {
            flushSpaceTargets();
            flushRememberedSizes();
        });
    }

    if (Animation::mgr() && Config::animationTree()) {
        Animation::mgr()->createAnimation(Vector2D{}, m_previewPos, Config::animationTree()->getAnimationPropertyConfig("windowsMove"), AVARDAMAGE_NONE);
        Animation::mgr()->createAnimation(Vector2D{}, m_previewSize, Config::animationTree()->getAnimationPropertyConfig("windowsMove"), AVARDAMAGE_NONE);
        Animation::mgr()->createAnimation(0.F, m_previewAlpha, Config::animationTree()->getAnimationPropertyConfig("fadeIn"), AVARDAMAGE_NONE);

        const auto DAMAGE_CB = [this](auto) { damagePreview(); };
        m_previewPos->setUpdateCallback(DAMAGE_CB);
        m_previewSize->setUpdateCallback(DAMAGE_CB);
        m_previewAlpha->setUpdateCallback(DAMAGE_CB);
    }
}

CDefaultFloatingAlgorithm::~CDefaultFloatingAlgorithm() {
    try {
        if (!m_previewDamagedBox.empty() && Render::renderer() && (!Core::compositor() || !Core::compositor()->m_isShuttingDown))
            Monitor::Damage::box(m_previewDamagedBox);
        if (Core::compositor() && Core::compositor()->m_isShuttingDown) {
            flushSpaceTargets();
            flushRememberedSizes();
        }
    } catch (...) { ; }
}

void CDefaultFloatingAlgorithm::flushSpaceTargets() {
    if (!m_parent || !m_parent->space())
        return;

    for (const auto& weakTarget : m_parent->space()->targets()) {
        const auto TARGET = weakTarget.lock();
        if (TARGET && TARGET->floating())
            recordTargetSize(TARGET->window());
    }
}

void CDefaultFloatingAlgorithm::initAreaIfUnset() {
    if (m_haveArea)
        return;

    const auto AREA = m_parent->space()->workArea(true);
    if (AREA.empty())
        return;

    const auto WORKSPACE = m_parent->space()->workspace();
    const auto MONITOR   = WORKSPACE ? WORKSPACE->m_monitor.lock() : nullptr;

    m_haveArea      = true;
    m_area          = AREA;
    m_areaMonOrigin = MONITOR ? MONITOR->m_position : AREA.pos();
    m_areaMonSize   = MONITOR ? MONITOR->m_size : AREA.size();
}

void CDefaultFloatingAlgorithm::recordTargetSize(const PHLWINDOW& window) {
    if (!window || window->m_workspace != m_parent->space()->workspace())
        return;

    if (!window->mapped() || (window->isHidden() && !window->isMinimized()) || !window->isFloating() || Fullscreen::controller()->isFullscreen(window))
        return;

    const auto TARGET = window->layoutTarget();
    if (!isEligibleForAutoFloating(window) || m_tiledTargets.contains(TARGET))
        return;

    const auto IT = m_datas.find(TARGET);
    recordRememberedSize(window->metadata().initialAppID(), IT != m_datas.end() && IT->second.fullSize ? *IT->second.fullSize : TARGET->position().size());
    if (PROTO::sessionManagement)
        PROTO::sessionManagement->recordWindowState(window);
}

void CDefaultFloatingAlgorithm::newTarget(SP<ITarget> target) {
    initAreaIfUnset();

    const auto WORK_AREA    = m_parent->space()->workArea(true);
    const auto DESIRED_GEOM = target->desiredGeometry();
    const auto MONITOR_POS  = m_parent->space()->workspace()->m_monitor->logicalBox().pos();

    CBox       windowGeometry;

    if (!DESIRED_GEOM) {
        switch (DESIRED_GEOM.error()) {
            case GEOMETRY_INVALID_DESIRED: {
                // if the desired is invalid, we hide the window.
                if (target->type() == TARGET_TYPE_WINDOW)
                    dynamicPointerCast<CWindowTarget>(target)->window()->setHidden(true);
                return;
            }
            case GEOMETRY_NO_DESIRED: {
                // add a default geom
                windowGeometry = CBox{WORK_AREA.middle() - DEFAULT_SIZE / 2.F, DEFAULT_SIZE};
                break;
            }
        }
    } else {
        if (DESIRED_GEOM->pos)
            windowGeometry = CBox{DESIRED_GEOM->pos.value(), DESIRED_GEOM->size};
        else
            windowGeometry = CBox{WORK_AREA.middle() - DESIRED_GEOM->size / 2.F, DESIRED_GEOM->size};
    }

    bool posOverridden = false;

    if (target->window() && (target->window()->m_state & Desktop::View::WINDOW_STATE_FIRST_MAP)) {
        const auto WINDOW = target->window();

        // set this here so that expressions can use it. This could be wrong of course.
        WINDOW->sizeAnimation()->setValueAndWarp(DESIRED_GEOM ? DESIRED_GEOM->size : DEFAULT_SIZE);

        if (const auto SESSION_BOX = PROTO::sessionManagement ? PROTO::sessionManagement->takeFloatingBoxRestore(WINDOW) : std::nullopt) {
            windowGeometry = fitBoxInWorkArea(CBox{SESSION_BOX->pos() + MONITOR_POS, SESSION_BOX->size()}, target, true);
            posOverridden  = true;
            WINDOW->sizeAnimation()->setValueAndWarp(windowGeometry.size());
        }

        if (WINDOW->m_ruleApplicator->static_.size) {
            const auto COMPUTED = WINDOW->calculateExpression(*WINDOW->m_ruleApplicator->static_.size);
            if (!COMPUTED)
                LOG(Log::ERR, "failed to parse {} as an expression", WINDOW->m_ruleApplicator->static_.size->toString());
            else {
                windowGeometry.w = COMPUTED->x;
                windowGeometry.h = COMPUTED->y;

                // update the size for position expressions to use.
                WINDOW->sizeAnimation()->setValueAndWarp(*COMPUTED);
            }
        }

        if (WINDOW->m_ruleApplicator->static_.position) {
            const auto COMPUTED = WINDOW->calculateExpression(*WINDOW->m_ruleApplicator->static_.position);
            if (!COMPUTED)
                LOG(Log::ERR, "failed to parse {} as an expression", WINDOW->m_ruleApplicator->static_.position->toString());
            else {
                windowGeometry.x = COMPUTED->x + MONITOR_POS.x;
                windowGeometry.y = COMPUTED->y + MONITOR_POS.y;
                posOverridden    = true;
            }
        }

        if (WINDOW->m_ruleApplicator->static_.center.value_or(false)) {
            const auto POS   = WORK_AREA.middle() - windowGeometry.size() / 2.f;
            windowGeometry.x = POS.x;
            windowGeometry.y = POS.y;
            posOverridden    = true;
        }
    } else if (target->lastFloatingSize().x > 5 && target->lastFloatingSize().y > 5) {
        windowGeometry.w = target->lastFloatingSize().x;
        windowGeometry.h = target->lastFloatingSize().y;
    }

    if (!posOverridden && (!DESIRED_GEOM || !DESIRED_GEOM->pos))
        windowGeometry = CBox{WORK_AREA.middle() - windowGeometry.size() / 2.F, windowGeometry.size()};

    const std::optional<Vector2D> DESIRED_SIZE   = DESIRED_GEOM ? std::optional<Vector2D>{DESIRED_GEOM->size} : std::nullopt;
    const bool                    HAS_CLIENT_POS = DESIRED_GEOM && DESIRED_GEOM->pos;
    if (const auto PLACED = placeNewTarget(target, DESIRED_SIZE, HAS_CLIENT_POS, posOverridden); PLACED)
        target->setPositionGlobal(*PLACED);
    else {
        static auto PFORCEONSCREEN = CConfigValue<Config::INTEGER>("misc:new_float_force_onscreen");
        CBox        finalGeometry;
        switch (*PFORCEONSCREEN) {
            default:
            case 0: finalGeometry = windowGeometry; break;
            case 1: finalGeometry = fitBoxInWorkArea(windowGeometry, target, false); break;
            case 2: finalGeometry = fitBoxInWorkArea(windowGeometry, target, true); break;
        }

        const bool OVERRIDE_REDIRECT = target->window() && target->window()->backend().traits().overrideRedirect;
        if (!posOverridden && DESIRED_GEOM && DESIRED_GEOM->pos && !OVERRIDE_REDIRECT)
            setPositionGlobal(target, finalGeometry);
        else
            target->setPositionGlobal(finalGeometry);
    }

    // TODO: not very OOP, is it?
    if (const auto WTARGET = dynamicPointerCast<CWindowTarget>(target); WTARGET) {
        const auto PWINDOW = WTARGET->window();
        const auto TRAITS  = PWINDOW->backend().traits();

        if (TRAITS.suggestsNoBorder || (PWINDOW->backend().isX11() && TRAITS.overrideRedirect))
            PWINDOW->finishAnimation();

        if (!TRAITS.overrideRedirect)
            Desktop::windowState()->raise(PWINDOW);
        else
            PWINDOW->acknowledgeClientGeometry(PWINDOW->geometricBox(Desktop::View::IGeometric::GEOMETRIC_GOAL));
    }

    // Ensure that the target is in the datas map in case setting geometry didn't trigger an update
    updateTarget(target);
}

void CDefaultFloatingAlgorithm::movedTarget(SP<ITarget> target, std::optional<Vector2D> focalPoint) {
    initAreaIfUnset();

    if (target->window() && (target->window()->m_state & Desktop::View::WINDOW_STATE_PINNED)) {
        // check if we intersect at all.

        const auto BOX = target->position();

        if (!m_parent->space() || !m_parent->space()->workspace() || !m_parent->space()->workspace()->m_monitor)
            return;

        const auto THIS_BOX = m_parent->space()->workspace()->m_monitor->logicalBox();

        if (!THIS_BOX.intersection(BOX).empty()) {
            // Update the m_datas cache without repositioning
            updateTarget(target);
            return;
        }
    }

    auto       LAST_SIZE    = target->lastFloatingSize();
    const auto CURRENT_SIZE = target->position().size();

    // ignore positioning a dragged target
    if (Layout::mgr()->dragController()->target() == target)
        return;

    if (LAST_SIZE.x < 5 || LAST_SIZE.y < 5) {
        const auto DESIRED = target->desiredGeometry();
        LAST_SIZE          = DESIRED ? DESIRED->size : DEFAULT_SIZE;
    }

    CBox wantPos;

    if (target->wasTiling()) {
        if (const auto SAVED = takeSavedFloatingBox(target)) {
            const Vector2D MON_ORIGIN = monitorOriginFor(m_parent ? m_parent->space() : nullptr, target);
            wantPos                   = CBox{MON_ORIGIN + SAVED->pos(), SAVED->size()};
        } else {
            // Avoid floating toggles that don't change size, they aren't easily visible to the user
            if (std::abs(LAST_SIZE.x - CURRENT_SIZE.x) < 5 && std::abs(LAST_SIZE.y - CURRENT_SIZE.y) < 5)
                LAST_SIZE += Vector2D{10, 10};

            // calculate new position
            const auto OLD_CENTER = target->position().middle();

            // put around the current center
            wantPos = CBox{OLD_CENTER - LAST_SIZE / 2.F, LAST_SIZE};
        }
    } else {
        // calculate new position
        const auto THIS_MON_POS = m_parent->space()->workspace()->m_monitor->m_position;
        const auto OLD_POS      = target->position().pos();
        const auto MON_FROM_OLD = State::monitorState()->query().vec(OLD_POS).run();
        const auto NEW_POS      = MON_FROM_OLD ? OLD_POS - MON_FROM_OLD->m_position + THIS_MON_POS : OLD_POS;

        wantPos = CBox{NEW_POS, LAST_SIZE};
    }

    setPositionGlobal(target, wantPos);

    // Update the m_datas cache even if the geometry didn't change
    updateTarget(target);
}

void CDefaultFloatingAlgorithm::removeTarget(SP<ITarget> target) {
    const CBox POS = target->position();
    target->rememberFloatingSize(POS.size());

    if (!target->window() || !Fullscreen::controller()->isFullscreen(target->window())) {
        const Vector2D MON_ORIGIN = monitorOriginFor(m_parent ? m_parent->space() : nullptr, target);
        CBox           localBox{POS.pos() - MON_ORIGIN, POS.size()};
        if (const auto IT = m_datas.find(target); IT != m_datas.end() && IT->second.savedLocalBox)
            localBox = *IT->second.savedLocalBox;
        saveFloatingBox(target, localBox);
    }

    std::optional<CBox> departedTiledOuter;
    if (const auto IT = m_tiledTargets.find(target); IT != m_tiledTargets.end() && boxMatchesWithin(POS, IT->second.tiledBox, EDGE_TILE_MATCH_TOLERANCE))
        departedTiledOuter = POS.copy().addExtents(reservedExtents(target));

    m_datas.erase(target);
    m_tiledTargets.erase(target);

    if (departedTiledOuter)
        reclaimSubdividedColumn(target, *departedTiledOuter);

    if (m_dragTarget.lock() == target) {
        m_dragTarget.reset();
        m_preDragBox = {};
    }

    if (m_previewTarget.lock() == target)
        setPreviewGoal(std::nullopt, nullptr);

    if (m_splitResize.active) {
        const auto matches = [&](const auto& vec) { return std::ranges::any_of(vec, [&](const SSplitResizeMember& m) { return m.target.lock() == target; }); };
        if (m_splitResize.target.lock() == target || matches(m_splitResize.leftSide) || matches(m_splitResize.rightSide) || matches(m_splitResize.topSide) ||
            matches(m_splitResize.bottomSide))
            resizeDragEnded(m_splitResize.target.lock());
    }
}

void CDefaultFloatingAlgorithm::resizeTarget(const Vector2D& Δ, SP<ITarget> target, eRectCorner corner) {
    auto pos = target->position();
    pos.w += Δ.x;
    pos.h += Δ.y;
    pos.translate(-Δ / 2.F);
    if (const auto IT = m_datas.find(target); IT != m_datas.end()) {
        IT->second.savedLocalBox.reset();
        IT->second.savedRelPos.reset();
        IT->second.savedAreaSize.reset();
        IT->second.fullSize.reset();
    }
    setPositionGlobal(target, pos);

    if (Layout::mgr()->dragController()->target() == target)
        target->warpPositionSize();
}

void CDefaultFloatingAlgorithm::moveTarget(const Vector2D& Δ, SP<ITarget> target) {
    auto pos = target->position();
    pos.translate(Δ);
    if (const auto IT = m_datas.find(target); IT != m_datas.end()) {
        IT->second.savedLocalBox.reset();
        IT->second.savedRelPos.reset();
        IT->second.savedAreaSize.reset();
        IT->second.fullSize.reset();
    }
    setPositionGlobal(target, pos);

    if (Layout::mgr()->dragController()->target() == target)
        target->warpPositionSize();
}

void CDefaultFloatingAlgorithm::swapTargets(SP<ITarget> a, SP<ITarget> b) {
    auto posABackup = a->position();
    setPositionGlobal(a, b->position(), TARGET_UPDATE_NO_UPDATE_RESTORE_CACHE);
    setPositionGlobal(b, posABackup, TARGET_UPDATE_NO_UPDATE_RESTORE_CACHE);
}

void CDefaultFloatingAlgorithm::moveTargetInDirection(SP<ITarget> t, Math::eDirection dir, bool silent) {
    auto       pos  = t->position();
    auto       work = m_parent->space()->workArea(true);

    const auto EXTENTS = t->window() ? t->window()->getWindowExtentsUnified(Desktop::View::RESERVED_EXTENTS) : SBoxExtents{};

    switch (dir) {
        case Math::DIRECTION_LEFT: pos.x = work.x + EXTENTS.topLeft.x; break;
        case Math::DIRECTION_RIGHT: pos.x = work.x + work.w - pos.w - EXTENTS.bottomRight.x; break;
        case Math::DIRECTION_UP: pos.y = work.y + EXTENTS.topLeft.y; break;
        case Math::DIRECTION_DOWN: pos.y = work.y + work.h - pos.h - EXTENTS.bottomRight.y; break;
        default: LOG(Log::ERR, "Invalid direction in CDefaultFloatingAlgorithm::moveTargetInDirection"); break;
    }

    if (const auto IT = m_datas.find(t); IT != m_datas.end()) {
        IT->second.savedLocalBox.reset();
        IT->second.savedRelPos.reset();
        IT->second.savedAreaSize.reset();
        IT->second.fullSize.reset();
    }
    setPositionGlobal(t, pos);
    postWindowGeom(t);
}

void CDefaultFloatingAlgorithm::recenter(SP<ITarget> t) {
    if (!m_datas.contains(t)) {
        IFloatingAlgorithm::recenter(t);
        return;
    }

    setPositionGlobal(t, m_datas.at(t).lastBox);
    updateTarget(t);
    postWindowGeom(t);
}

void CDefaultFloatingAlgorithm::recalculate(eRecalculateReason reason) {
    IFloatingAlgorithm::recalculate(reason);

    const auto SPACE = m_parent->space();
    if (Fullscreen::controller()->hasFullscreen(SPACE->workspace(), true))
        return;

    m_defaultFullscreenHandler->syncTargetSizeAndPosition();

    const auto AREA = SPACE->workArea(true);
    if (AREA.empty())
        return;

    const auto     WORKSPACE  = SPACE->workspace();
    const auto     MONITOR    = WORKSPACE ? WORKSPACE->m_monitor.lock() : nullptr;
    const Vector2D MON_ORIGIN = MONITOR ? MONITOR->m_position : AREA.pos();
    const Vector2D MON_SIZE   = MONITOR ? MONITOR->m_size : AREA.size();

    if (!m_haveArea) {
        m_haveArea      = true;
        m_area          = AREA;
        m_areaMonOrigin = MON_ORIGIN;
        m_areaMonSize   = MON_SIZE;
        return;
    }

    if (AREA == m_area)
        return;

    const CBox     PREV_AREA       = m_area;
    const Vector2D PREV_MON_ORIGIN = m_areaMonOrigin;
    const Vector2D PREV_MON_SIZE   = m_areaMonSize;
    m_area                         = AREA;
    m_areaMonOrigin                = MON_ORIGIN;
    m_areaMonSize                  = MON_SIZE;

    const bool RESOLUTION_SWITCH = MON_SIZE != PREV_MON_SIZE || (AREA.w * 1.9 <= PREV_AREA.w && AREA.h * 1.9 <= PREV_AREA.h) ||
        (PREV_AREA.w * 1.9 <= AREA.w && PREV_AREA.h * 1.9 <= AREA.h);

    pruneExpiredTargets();

    for (const auto& weakTarget : SPACE->targets()) {
        const auto TARGET = weakTarget.lock();
        if (!TARGET || !TARGET->floating() || Layout::mgr()->dragController()->target() == TARGET)
            continue;

        const auto WINDOW = TARGET->window();
        if (!WINDOW || !WINDOW->mapped() || WINDOW->isHidden() || (WINDOW->m_state & Desktop::View::WINDOW_STATE_PINNED) || Fullscreen::controller()->isFullscreen(WINDOW))
            continue;

        const CBox POS      = TARGET->position();
        const auto RESERVED = reservedExtents(TARGET);

        if (const auto IT = m_tiledTargets.find(TARGET); IT != m_tiledTargets.end()) {
            if (boxMatchesWithin(POS, IT->second.tiledBox, EDGE_TILE_MATCH_TOLERANCE) && IT->second.relArea.w > 0.0) {
                const CBox& REL   = IT->second.relArea;
                const CBox  OUTER = CBox{AREA.x + (REL.x * AREA.w), AREA.y + (REL.y * AREA.h), REL.w * AREA.w, REL.h * AREA.h}.round();
                setTargetGeom(insetForReserved(OUTER, RESERVED), TARGET);
                IT->second.tiledBox = TARGET->position();
                continue;
            }
            m_tiledTargets.erase(IT);
        }

        const auto DATA            = m_datas.find(TARGET);
        const bool HAS_DATA        = DATA != m_datas.end();
        const bool HAS_SAVED       = HAS_DATA && DATA->second.savedLocalBox.has_value();
        const bool SAME_SAVED_AREA = HAS_DATA && DATA->second.savedAreaSize && *DATA->second.savedAreaSize == AREA.size();

        CBox       savedLocal;
        Vector2D   savedRel;
        Vector2D   savedAreaSz;
        CBox       desired;
        bool       useProportional = false;

        if (HAS_SAVED) {
            savedLocal  = *DATA->second.savedLocalBox;
            savedAreaSz = DATA->second.savedAreaSize.value_or(PREV_AREA.size());
            savedRel    = DATA->second.savedRelPos.value_or(Vector2D{
                savedLocal.x / std::max(1.0, savedAreaSz.x),
                savedLocal.y / std::max(1.0, savedAreaSz.y),
            });

            if (SAME_SAVED_AREA || (!RESOLUTION_SWITCH && !DATA->second.savedRelPos.has_value())) {
                desired = CBox{MON_ORIGIN + savedLocal.pos(), savedLocal.size()};
            } else {
                const Vector2D TARGET_SIZE = DATA->second.fullSize.value_or(savedLocal.size());
                desired                    = CBox{AREA.pos() + savedRel * AREA.size(), TARGET_SIZE};
                useProportional            = true;
            }
        } else {
            const Vector2D BASE_SIZE   = HAS_DATA ? DATA->second.fullSize.value_or(POS.size()) : POS.size();
            const Vector2D LOCAL_POS   = POS.pos() - MON_ORIGIN;
            const Vector2D PREV_OFFSET = PREV_AREA.pos() - PREV_MON_ORIGIN;
            const Vector2D REL_IN_PREV = {
                (LOCAL_POS.x - PREV_OFFSET.x) / std::max(1.0, PREV_AREA.w),
                (LOCAL_POS.y - PREV_OFFSET.y) / std::max(1.0, PREV_AREA.h),
            };

            savedLocal  = CBox{LOCAL_POS, BASE_SIZE};
            savedRel    = REL_IN_PREV;
            savedAreaSz = PREV_AREA.size();

            if (RESOLUTION_SWITCH) {
                desired         = CBox{AREA.pos() + REL_IN_PREV * AREA.size(), BASE_SIZE};
                useProportional = true;
            } else {
                desired = CBox{POS.pos(), BASE_SIZE};
            }
        }

        const CBox USABLE = insetForReserved(AREA, RESERVED);
        CBox       b{desired.pos(), Vector2D{std::min(desired.w, USABLE.w), std::min(desired.h, USABLE.h)}};

        const bool WAS_OFFSCREEN = useProportional &&
            (savedRel.x < 0.0 || savedRel.y < 0.0 || (savedRel.x * savedAreaSz.x + savedLocal.w > savedAreaSz.x + 1.0) ||
             (savedRel.y * savedAreaSz.y + savedLocal.h > savedAreaSz.y + 1.0));

        if (WAS_OFFSCREEN) {
            const double MIN_VIS_X = std::clamp(b.w / 4.0, 10.0, 75.0);
            const double MIN_VIS_Y = std::clamp(b.h / 4.0, 10.0, 75.0);
            const double MAX_OFF_X = std::max(0.0, b.w - MIN_VIS_X);
            const double MAX_OFF_Y = std::max(0.0, b.h - MIN_VIS_Y);
            b.x                    = std::clamp(b.x, USABLE.x - MAX_OFF_X, USABLE.x + USABLE.w - b.w + MAX_OFF_X);
            b.y                    = std::clamp(b.y, USABLE.y - MAX_OFF_Y, USABLE.y + USABLE.h - b.h + MAX_OFF_Y);
        } else {
            b.x = std::clamp(b.x, USABLE.x, std::max(USABLE.x, USABLE.x + USABLE.w - b.w));
            b.y = std::clamp(b.y, USABLE.y, std::max(USABLE.y, USABLE.y + USABLE.h - b.h));
        }
        b.round();

        if (b != POS)
            setPositionGlobal(TARGET, b, TARGET_UPDATE_NO_UPDATE_RESTORE_CACHE);

        if (HAS_DATA) {
            const CBox SAVED_IN_AREA  = CBox{MON_ORIGIN + savedLocal.pos(), savedLocal.size()}.round();
            const bool RESTORED_EXACT = (!useProportional && b == SAVED_IN_AREA && (!DATA->second.savedAreaSize || SAME_SAVED_AREA));

            if (RESTORED_EXACT) {
                DATA->second.savedLocalBox.reset();
                DATA->second.savedRelPos.reset();
                DATA->second.savedAreaSize.reset();
                DATA->second.fullSize.reset();
            } else {
                DATA->second.savedLocalBox = savedLocal;
                if (useProportional)
                    DATA->second.savedRelPos = savedRel;
                DATA->second.savedAreaSize = savedAreaSz;
                DATA->second.fullSize      = b.size() == savedLocal.size() ? std::nullopt : std::optional{savedLocal.size()};
            }
        }
    }
}

void CDefaultFloatingAlgorithm::pruneExpiredTargets() {
    std::erase_if(m_datas, [](const auto& kv) { return kv.first.expired(); });
    std::erase_if(m_tiledTargets, [](const auto& kv) { return kv.first.expired(); });
    pruneSavedFloatingBoxes();
}

void CDefaultFloatingAlgorithm::setTargetGeom(const CBox& geom, SP<ITarget> target) {
    const CBox PREV = target ? target->position() : CBox{};
    if (const auto IT = m_datas.find(target); IT != m_datas.end()) {
        IT->second.savedLocalBox.reset();
        IT->second.savedRelPos.reset();
        IT->second.savedAreaSize.reset();
        IT->second.fullSize.reset();
    }
    setPositionGlobal(target, geom);

    if (target && target->position() != PREV && !Layout::mgr()->dragController()->target())
        postWindowGeom(target);
}

void CDefaultFloatingAlgorithm::updateTarget(SP<ITarget> t) {
    m_datas[t].lastBox = t->position();
}

CBox CDefaultFloatingAlgorithm::setPositionGlobal(SP<ITarget> t, const CBox& box, uint8_t flags) {
    CBox       b = box.copy();

    const auto MIN_HINT = t->minSize();
    const auto MAX_HINT = t->maxSize();
    if (MIN_HINT || MAX_HINT) {
        const Vector2D LO   = MIN_HINT.value_or(Vector2D{1, 1}).getComponentMax({1, 1});
        const Vector2D HI   = MAX_HINT.value_or(Math::VECTOR2D_MAX).getComponentMax(LO);
        const Vector2D SIZE = b.size().clamp(LO, HI);
        if (SIZE != b.size())
            b = CBox{b.middle() - SIZE / 2.0, SIZE};
    }

    if (State::monitorState() && (!t->window() || !(t->window()->m_state & Desktop::View::WINDOW_STATE_PINNED))) {
        const auto   RESERVED = reservedExtents(t);
        const CBox   OUTER_B  = b.copy().addExtents(RESERVED);
        const double KX       = std::min(KEEP_ON_SCREEN_X, OUTER_B.w);
        const double KY       = std::min(KEEP_ON_SCREEN_Y, OUTER_B.h);

        const bool   REACHABLE = std::ranges::any_of(State::monitorState()->monitors(), [&](const auto& mon) {
            const CBox MON_AREA = mon->logicalBoxMinusReserved();
            return !MON_AREA.empty() && reachableIn(OUTER_B, MON_AREA, KX, KY);
        });

        if (const CBox AREA = m_parent->space()->workArea(true); !REACHABLE && !AREA.empty()) {
            const double MIN_X = AREA.x + KX - b.w;
            const double MAX_X = std::max(MIN_X, AREA.x + AREA.w - KX);
            const double MIN_Y = AREA.y + RESERVED.topLeft.y;
            const double MAX_Y = std::max(MIN_Y, AREA.y + AREA.h - KY);
            b.x                = std::clamp(b.x, MIN_X, MAX_X);
            b.y                = std::clamp(b.y, MIN_Y, MAX_Y);
        }
    }

    CBox       adjustedBox;

    const bool DRAGGING      = Layout::mgr() && Layout::mgr()->dragController() && Layout::mgr()->dragController()->target() == t;
    int        forceOnScreen = 0;
    if (!DRAGGING && Config::mgr()) {
        static auto PFORCEONSCREEN = CConfigValue<Config::INTEGER>("misc:float_force_onscreen");
        forceOnScreen              = *PFORCEONSCREEN;
    }

    switch (forceOnScreen) {
        // No no limits, we'll reach for the sky
        default:
        case 0: adjustedBox = b.copy(); break;

        // Must be partially visible
        case 1: adjustedBox = fitBoxInWorkArea(b, t, false); break;

        // Must be fully in-bounds
        case 2: adjustedBox = fitBoxInWorkArea(b, t, true); break;
    }

    t->setPositionGlobal(adjustedBox, flags);
    return adjustedBox;
}

std::optional<CBox> CDefaultFloatingAlgorithm::getFloatingRestoreBox(SP<ITarget> target) const {
    if (!m_datas.contains(target))
        return std::nullopt;
    return m_datas.at(target).lastBox;
}
