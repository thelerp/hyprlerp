#include "DragController.hpp"
#include "../../desktop/view/window/WindowEffectsController.hpp"
#include "../../desktop/view/window/WindowGroupMembership.hpp"
#include "../../desktop/view/window/WindowPresentation.hpp"

#include "../LayoutManager.hpp"
#include "../algorithm/Algorithm.hpp"
#include "../algorithm/FloatingAlgorithm.hpp"
#include "../space/Space.hpp"
#include "../target/WindowTarget.hpp"

#include "../../ipc/s2/S2.hpp"
#include "../../seat/SeatManager.hpp"
#include "../../eventLoop/EventLoopManager.hpp"
#include "../../pointer/PointerManager.hpp"
#include "../../pointer/cursor/CursorShapeOverrideController.hpp"
#include "../../fullscreen/FullscreenController.hpp"
#include "../../desktop/state/FocusState.hpp"
#include "../../desktop/state/WindowState.hpp"
#include "../../desktop/view/Group.hpp"
#include "../../state/MonitorState.hpp"
#include "../../desktop/view/window/Window.hpp"
#include "../../desktop/state/ViewState.hpp"
#include "../../keybinds/Manager.hpp"

#include <cmath>
#include <limits>
#include <hyprutils/utils/ScopeGuard.hpp>
#include <string_view>

using namespace Layout;
using namespace Layout::Supplementary;

static bool isResizeMode(eMouseBindMode mode) {
    return mode == MBIND_RESIZE || mode == MBIND_RESIZE_FORCE_RATIO || mode == MBIND_RESIZE_BLOCK_RATIO;
}

// Client-initiated xdg_toplevel.move (e.g. GPUI apps that start move on press) needs a small
// motion threshold so stationary clicks don't unmaximize or flash a grab cursor.
static int64_t effectiveDragThreshold(int64_t configured, bool exclusiveDeviceGrab, eMouseBindMode mode) {
    return (exclusiveDeviceGrab && mode == MBIND_MOVE) ? std::max<int64_t>(configured, 4) : configured;
}

static std::string_view cursorForResizeEdge(eRectCorner edge) {
    if (edgeTop(edge) && edgeLeft(edge))
        return "nw-resize";
    if (edgeTop(edge) && edgeRight(edge))
        return "ne-resize";
    if (edgeBottom(edge) && edgeRight(edge))
        return "se-resize";
    if (edgeBottom(edge) && edgeLeft(edge))
        return "sw-resize";
    if (edgeTop(edge))
        return "n-resize";
    if (edgeBottom(edge))
        return "s-resize";
    if (edgeLeft(edge))
        return "w-resize";
    if (edgeRight(edge))
        return "e-resize";

    return "se-resize";
}

static void setClientResizingState(SP<ITarget> target, bool resizing) {
    if (!target || !target->window())
        return;

    target->window()->backend().setResizing(resizing);
}

static void emitWindowGeom(const SP<ITarget>& target) {
    if (IPC::Socket2::sock() && target && target->window())
        IPC::Socket2::sock()->postEvent({"windowgeom", std::format("{:x}", rc<uintptr_t>(target->window().get()))});
}

static IFloatingAlgorithm* floatingAlgoOf(const SP<ITarget>& target) {
    if (!target->space() || !target->space()->algorithm())
        return nullptr;

    return target->space()->algorithm()->floatingAlgo().get();
}

static constexpr auto RESIZE_GATE_TIMEOUT = std::chrono::milliseconds(100);

CDragStateController::~CDragStateController() {
    if (m_resizeTimeoutTimer) {
        m_resizeTimeoutTimer->cancel();
        if (EventLoop::mgr())
            EventLoop::mgr()->removeTimer(m_resizeTimeoutTimer);
    }
}

void CDragStateController::clearResizeGate() {
    m_pendingResizePos.reset();
    m_lastResizeTime.reset();
    m_lastApplyTime.reset();
    m_lastMotionSampleTime.reset();
    m_totalMotionDeltaMs = 0.0;
    m_resizeReplayLock.reset();
    if (m_resizeTimeoutTimer)
        m_resizeTimeoutTimer->updateTimeout(std::nullopt);
}

void CDragStateController::armResizeTimeout(Time::steady_dur timeout) {
    if (!m_resizeTimeoutTimer) {
        m_resizeTimeoutTimer = makeShared<EventLoop::CEventLoopTimer>(timeout, [this](SP<EventLoop::CEventLoopTimer>, void*) { onResizeTimeout(); }, nullptr);
        if (EventLoop::mgr())
            EventLoop::mgr()->addTimer(m_resizeTimeoutTimer);
        return;
    }

    m_resizeTimeoutTimer->updateTimeout(timeout);
}

void CDragStateController::onResizeTimeout() {
    if (!isResizeMode(m_dragMode) || !m_pendingResizePos.has_value() || m_target.expired())
        return;

    const auto POS = *m_pendingResizePos;
    m_pendingResizePos.reset();
    mouseMoveInternal(POS, true, true);
}

void CDragStateController::onWindowCommitted(PHLWINDOW window) {
    if (!window || !isResizeMode(m_dragMode) || !m_pendingResizePos.has_value())
        return;

    const auto TARGET = m_target.lock();
    if (!TARGET || TARGET->window() != window)
        return;

    if (m_resizeReplayLock)
        return;

    m_resizeReplayLock = EventLoop::mgr()->doLaterLock([this] {
        m_resizeReplayLock.reset();
        onResizeTimeout();
    });
}

SP<ITarget> CDragStateController::target() const {
    return m_target.lock();
}

bool CDragStateController::isDeferringMoveUpdates(const SP<ITarget>& target) const {
    return target && m_deferringMoveUpdatesFor.lock() == target;
}

eMouseBindMode CDragStateController::mode() const {
    return m_dragMode;
}

bool CDragStateController::wasDraggingWindow() const {
    return m_wasDraggingWindow;
}

bool CDragStateController::dragThresholdReached() const {
    return m_dragThresholdReached;
}

void CDragStateController::resetDragThresholdReached() {
    m_dragThresholdReached = false;
}

bool CDragStateController::draggingTiled() const {
    return m_draggingTiled;
}

bool CDragStateController::exclusiveDeviceGrab() const {
    return m_exclusiveDeviceGrab && !m_target.expired();
}

bool CDragStateController::updateDragWindow() {
    const auto  DRAGGINGTARGET = m_target.lock();
    const bool  WAS_FULLSCREEN = DRAGGINGTARGET->window() ? Fullscreen::controller()->isFullscreen(DRAGGINGTARGET->window()) : false;
    static auto PDRAGCENTER    = CConfigValue<Config::BOOL>("binds:drag_center_window");

    // geometry before we un-fullscreen / untile, needed to map the grab point onto the new window
    const CBox PRE_DRAG_BOX = DRAGGINGTARGET->position();

    // places the window under the cursor after its geometry changed. Without drag_center_window, the
    // grab point keeps its relative position: grabbing 80% across the fullscreen surface leaves the
    // cursor 80% across the restored window
    const auto MAPDRAGHOTSPOT = [this](const SP<ITarget>& target, const CBox& oldBox) {
        const auto MOUSECOORDS = Input::mgr()->getMouseCoordsInternal();
        const auto NEWSIZE     = target->position().size();
        const auto OLDSIZE     = oldBox.size();

        if (*PDRAGCENTER)
            m_dragHotspot = NEWSIZE / 2.F;
        else {
            const Vector2D REL = {OLDSIZE.x > 0 ? (MOUSECOORDS.x - oldBox.pos().x) / OLDSIZE.x : 0.5, OLDSIZE.y > 0 ? (MOUSECOORDS.y - oldBox.pos().y) / OLDSIZE.y : 0.5};

            m_dragHotspot = REL.clamp(Vector2D{0.F, 0.F}, Vector2D{1.F, 1.F}) * NEWSIZE;
            // Keep top headerbar drags anchored at the exact vertical pixel inside the bar.
            const double LOCAL_Y = MOUSECOORDS.y - oldBox.pos().y;
            if (LOCAL_Y >= 0.0 && LOCAL_Y < NEWSIZE.y * 0.25)
                m_dragHotspot.y = LOCAL_Y;
        }

        const CBox BOX = {MOUSECOORDS - m_dragHotspot, NEWSIZE};
        if (target->floating())
            Layout::mgr()->setTargetGeom(BOX, target);
        else
            target->setPositionGlobal(BOX);
    };

    if (m_dragThresholdReached) {
        if (WAS_FULLSCREEN) {
            LOG(Log::DEBUG, "Dragging a fullscreen window");
            Fullscreen::controller()->setFullscreenMode(DRAGGINGTARGET->window(), Fullscreen::FSMODE_NONE);
        }

        const auto PWORKSPACE     = DRAGGINGTARGET->workspace();
        const auto DRAGGINGWINDOW = DRAGGINGTARGET->window();

        if (Fullscreen::controller()->hasFullscreen(PWORKSPACE) && (!DRAGGINGTARGET->floating() || !DRAGGINGWINDOW->isAllowedOverFullscreen())) {
            LOG(Log::DEBUG, "Rejecting drag on a fullscreen workspace. (window under fullscreen)");
            dragEnd();
            return true;
        }
    }

    m_draggingTiled                   = false;
    m_draggingWindowOriginalFloatSize = DRAGGINGTARGET->lastFloatingSize();

    if (WAS_FULLSCREEN && DRAGGINGTARGET->floating() && m_dragThresholdReached) {
        MAPDRAGHOTSPOT(DRAGGINGTARGET, PRE_DRAG_BOX);
    } else if (!DRAGGINGTARGET->floating() && m_dragMode == MBIND_MOVE) {
        Vector2D MINSIZE = DRAGGINGTARGET->minSize().value_or(Vector2D{MIN_WINDOW_SIZE, MIN_WINDOW_SIZE});
        DRAGGINGTARGET->rememberFloatingSize((DRAGGINGTARGET->position().size() * 0.8489).clamp(MINSIZE, Vector2D{}).floor());

        if (m_dragThresholdReached) {
            Layout::mgr()->changeFloatingMode(DRAGGINGTARGET);
            m_draggingTiled = true;

            MAPDRAGHOTSPOT(DRAGGINGTARGET, PRE_DRAG_BOX);
        }
    }

    if (const auto ALGO = floatingAlgoOf(DRAGGINGTARGET); ALGO && m_dragThresholdReached && m_dragMode == MBIND_MOVE && !m_draggingTiled && DRAGGINGTARGET->floating())
        ALGO->dragBegan(DRAGGINGTARGET, Input::mgr()->getMouseCoordsInternal());

    const auto DRAG_ORIGINAL_BOX = DRAGGINGTARGET->position();

    m_beginDragXY              = Input::mgr()->getMouseCoordsInternal();
    m_beginDragUntransformedXY = Pointer::mgr()->untransformedPosition();
    m_beginDragPositionXY      = DRAG_ORIGINAL_BOX.pos();
    m_beginDragSizeXY          = DRAG_ORIGINAL_BOX.size();
    m_lastDragXY               = m_beginDragXY;
    m_dragHotspot              = m_beginDragXY - m_beginDragPositionXY;

    return false;
}

void CDragStateController::dragBegin(SP<ITarget> target, eMouseBindMode mode, std::optional<eRectCorner> forcedEdge, bool exclusiveDeviceGrab) {
    clearResizeGate();

    m_target            = target;
    m_dragMode          = mode;
    m_draggingTiled     = false;
    m_splitResizeActive = false;
    m_lastGeomEvent.reset();
    m_forcedGrabbedCorner = forcedEdge;
    m_exclusiveDeviceGrab = exclusiveDeviceGrab;
    m_grabbedCorner       = CORNER_NONE;

    const auto  DRAGGINGTARGET = m_target.lock();
    static auto PDRAGTHRESHOLD = CConfigValue<Config::INTEGER>("binds:drag_threshold");

    m_mouseMoveEventCount = 1;
    m_beginDragSizeXY     = Vector2D();

    // Window will be floating. Let's check if it's valid. It should be, but I don't like crashing.
    if (!validMapped(DRAGGINGTARGET->window())) {
        LOG(Log::ERR, "Dragging attempted on an invalid window (not mapped)");
        dragEnd();
        return;
    }

    if (!DRAGGINGTARGET->workspace()) {
        LOG(Log::ERR, "Dragging attempted on an invalid window (no workspace)");
        dragEnd();
        return;
    }

    // Try to pick up dragged window now if drag_threshold is disabled
    // or at least update dragging related variables for the cursors
    m_dragThresholdReached = effectiveDragThreshold(*PDRAGTHRESHOLD, m_exclusiveDeviceGrab, m_dragMode) <= 0;
    if (updateDragWindow())
        return;

    if (isResizeMode(m_dragMode)) {
        // get the grab corner
        static auto RESIZECORNER = CConfigValue<Config::INTEGER>("general:resize_corner");
        if (m_forcedGrabbedCorner && *m_forcedGrabbedCorner != CORNER_NONE) {
            m_grabbedCorner = *m_forcedGrabbedCorner;
            Pointer::Cursor::overrideController()->setOverride(std::string{cursorForResizeEdge(m_grabbedCorner)}, Pointer::Cursor::CURSOR_OVERRIDE_SPECIAL_ACTION);
        } else if (*RESIZECORNER != 0 && *RESIZECORNER <= 4 && DRAGGINGTARGET->floating()) {
            switch (*RESIZECORNER) {
                case 1:
                    m_grabbedCorner = CORNER_TOPLEFT;
                    Pointer::Cursor::overrideController()->setOverride("nw-resize", Pointer::Cursor::CURSOR_OVERRIDE_SPECIAL_ACTION);
                    break;
                case 2:
                    m_grabbedCorner = CORNER_TOPRIGHT;
                    Pointer::Cursor::overrideController()->setOverride("ne-resize", Pointer::Cursor::CURSOR_OVERRIDE_SPECIAL_ACTION);
                    break;
                case 3:
                    m_grabbedCorner = CORNER_BOTTOMRIGHT;
                    Pointer::Cursor::overrideController()->setOverride("se-resize", Pointer::Cursor::CURSOR_OVERRIDE_SPECIAL_ACTION);
                    break;
                case 4:
                    m_grabbedCorner = CORNER_BOTTOMLEFT;
                    Pointer::Cursor::overrideController()->setOverride("sw-resize", Pointer::Cursor::CURSOR_OVERRIDE_SPECIAL_ACTION);
                    break;
            }
        } else if (m_beginDragXY.x < m_beginDragPositionXY.x + m_beginDragSizeXY.x / 2.F) {
            if (m_beginDragXY.y < m_beginDragPositionXY.y + m_beginDragSizeXY.y / 2.F) {
                m_grabbedCorner = CORNER_TOPLEFT;
                Pointer::Cursor::overrideController()->setOverride("nw-resize", Pointer::Cursor::CURSOR_OVERRIDE_SPECIAL_ACTION);
            } else {
                m_grabbedCorner = CORNER_BOTTOMLEFT;
                Pointer::Cursor::overrideController()->setOverride("sw-resize", Pointer::Cursor::CURSOR_OVERRIDE_SPECIAL_ACTION);
            }
        } else {
            if (m_beginDragXY.y < m_beginDragPositionXY.y + m_beginDragSizeXY.y / 2.F) {
                m_grabbedCorner = CORNER_TOPRIGHT;
                Pointer::Cursor::overrideController()->setOverride("ne-resize", Pointer::Cursor::CURSOR_OVERRIDE_SPECIAL_ACTION);
            } else {
                m_grabbedCorner = CORNER_BOTTOMRIGHT;
                Pointer::Cursor::overrideController()->setOverride("se-resize", Pointer::Cursor::CURSOR_OVERRIDE_SPECIAL_ACTION);
            }
        }
    } else if (m_dragThresholdReached) {
        Pointer::Cursor::overrideController()->setOverride("grabbing", Pointer::Cursor::CURSOR_OVERRIDE_SPECIAL_ACTION);
    }

    if (m_exclusiveDeviceGrab)
        Seat::mgr()->setPointerFocus(nullptr, {});

    DRAGGINGTARGET->damageEntire();

    Keybinds::mgr()->shadowBinds();

    if (DRAGGINGTARGET->window()) {
        Desktop::focusState()->rawWindowFocus(DRAGGINGTARGET->window(), Desktop::FOCUS_REASON_DESKTOP_STATE_CHANGE);
        Desktop::windowState()->raise(DRAGGINGTARGET->window());
    }

    if (isResizeMode(m_dragMode)) {
        setClientResizingState(DRAGGINGTARGET, true);
        if (DRAGGINGTARGET->floating()) {
            if (const auto ALGO = floatingAlgoOf(DRAGGINGTARGET)) {
                const uint8_t AXES  = ALGO->resizeDragBegan(DRAGGINGTARGET, m_grabbedCorner, m_beginDragXY, m_forcedGrabbedCorner.has_value());
                m_splitResizeActive = AXES != 0;
                if (AXES == 1)
                    Pointer::Cursor::overrideController()->setOverride("ew-resize", Pointer::Cursor::CURSOR_OVERRIDE_SPECIAL_ACTION);
                else if (AXES == 2)
                    Pointer::Cursor::overrideController()->setOverride("ns-resize", Pointer::Cursor::CURSOR_OVERRIDE_SPECIAL_ACTION);
            }
        }
    }
}
bool CDragStateController::dragEnd() {
    auto draggingTarget = m_target.lock();

    if (!draggingTarget) {
        clearResizeGate();
        return false;
    }

    const auto PENDING_RESIZE_POS = m_pendingResizePos;
    clearResizeGate();
    if (isResizeMode(m_dragMode) && PENDING_RESIZE_POS.has_value() && validMapped(draggingTarget->window())) {
        mouseMoveInternal(*PENDING_RESIZE_POS, true, true, false);
        draggingTarget = m_target.lock();
        if (!draggingTarget)
            return true;
    }

    // Consume the last motion's deferred warp before drop handling can replace its geometry.
    if (const auto WINDOW = draggingTarget->window(); validMapped(WINDOW)) {
        if (const auto GROUP = WINDOW->grouping().group()) {
            const auto WINDOWS = GROUP->windows();
            for (const auto& member : WINDOWS) {
                if (const auto W = member.lock(); validMapped(W))
                    W->flushPendingGeometry();

                if (m_target.lock() != draggingTarget)
                    return true;
            }
        } else
            WINDOW->flushPendingGeometry();
    }

    if (m_target.lock() != draggingTarget)
        return true;

    const bool                    HAD_EXCLUSIVE_GRAB = m_exclusiveDeviceGrab;
    Hyprutils::Utils::CScopeGuard notifyEnded([this, HAD_EXCLUSIVE_GRAB] {
        m_events.ended.emit();
        if (HAD_EXCLUSIVE_GRAB && !m_exclusiveDeviceGrab && Input::mgr() && Input::mgr()->anyHidHasCap(HID_INPUT_CAPABILITY_POINTER))
            Input::mgr()->simulateMouseMovement();
    });

    m_mouseMoveEventCount = 1;

    if (!validMapped(draggingTarget->window())) {
        if (draggingTarget->window()) {
            Pointer::Cursor::overrideController()->unsetOverride(Pointer::Cursor::CURSOR_OVERRIDE_SPECIAL_ACTION);
            m_target.reset();
        }
        m_dragMode            = MBIND_INVALID;
        m_exclusiveDeviceGrab = false;
        m_forcedGrabbedCorner.reset();
        return true;
    }

    Pointer::Cursor::overrideController()->unsetOverride(Pointer::Cursor::CURSOR_OVERRIDE_SPECIAL_ACTION);
    m_target.reset();
    m_wasDraggingWindow = true;

    if (const auto ALGO = floatingAlgoOf(draggingTarget); ALGO && draggingTarget->floating()) {
        if (m_dragMode == MBIND_MOVE && !m_draggingTiled && m_dragThresholdReached)
            ALGO->dragEnded(draggingTarget, Input::mgr()->getMouseCoordsInternal());
        else if (m_splitResizeActive)
            ALGO->resizeDragEnded(draggingTarget);
    }
    m_splitResizeActive = false;

    if (m_dragThresholdReached && m_dragMode == MBIND_MOVE && draggingTarget->window()) {
        draggingTarget->damageEntire();

        const auto DRAGGING_WINDOW = draggingTarget->window();

        const auto MOUSECOORDS = Input::mgr()->getMouseCoordsInternal();
        PHLWINDOW  pWindow =
            Desktop::viewState()->hitTest().windowAt(MOUSECOORDS, Desktop::View::RESERVED_EXTENTS | Desktop::View::INPUT_EXTENTS | Desktop::View::ALLOW_FLOATING, DRAGGING_WINDOW);

        if (pWindow) {
            if (pWindow->presentation().checkInputOnDecorations(INPUT_TYPE_DRAG_END, MOUSECOORDS, DRAGGING_WINDOW)) {
                m_wasDraggingWindow   = false;
                m_dragMode            = MBIND_INVALID;
                m_exclusiveDeviceGrab = false;
                m_forcedGrabbedCorner.reset();
                return true;
            }

            const bool  FLOATEDINTOTILED = !pWindow->isFloating() && !m_draggingTiled;
            static auto PDRAGINTOGROUP   = CConfigValue<Config::INTEGER>("group:drag_into_group");

            if (pWindow->grouping().group() && DRAGGING_WINDOW->grouping().canBeGroupedInto(pWindow->grouping().group()) && *PDRAGINTOGROUP == 1 && !FLOATEDINTOTILED) {
                pWindow->grouping().group()->add(DRAGGING_WINDOW);
                // fix the draggingTarget, now it's DRAGGING_WINDOW
                draggingTarget = DRAGGING_WINDOW->windowTarget();
            }
        }
    }

    if (const auto W = draggingTarget->window(); W) {
        W->effects().resetMotionBlur();
        W->presentation().clearFloatingOffset();
    }

    if (m_draggingTiled) {
        // make sure to check if we are floating because drag into group could make us tiled already
        if (draggingTarget->floating())
            Layout::mgr()->changeFloatingMode(draggingTarget);

        draggingTarget->rememberFloatingSize(m_draggingWindowOriginalFloatSize);
    }

    draggingTarget->damageEntire();

    const bool KEEP_RESTORE_BOX = !m_dragThresholdReached ||
        (draggingTarget->floating() && draggingTarget->window() && Fullscreen::controller()->isFullscreen(draggingTarget->window(), Fullscreen::FSMODE_MAXIMIZED));
    if (!KEEP_RESTORE_BOX)
        Layout::mgr()->setTargetGeom(draggingTarget->position(), draggingTarget);

    Desktop::focusState()->fullWindowFocus(draggingTarget->window(), Desktop::FOCUS_REASON_DESKTOP_STATE_CHANGE);

    if (m_dragThresholdReached && draggingTarget->floating())
        emitWindowGeom(draggingTarget);

    m_wasDraggingWindow     = false;
    const bool        WAS_RESIZE    = isResizeMode(m_dragMode);
    const eRectCorner RESIZE_CORNER = m_grabbedCorner;
    if (WAS_RESIZE)
        setClientResizingState(draggingTarget, false);

    m_dragMode            = MBIND_INVALID;
    m_exclusiveDeviceGrab = false;
    m_draggingTiled       = false;
    m_splitResizeActive   = false;
    m_lastGeomEvent.reset();
    m_forcedGrabbedCorner.reset();

    if (WAS_RESIZE && draggingTarget->floating() && draggingTarget->window()) {
        using Anchor = Desktop::View::WindowGeometry::eFloatingSizeAnchor;
        Anchor anchor = Anchor::TOP_LEFT;
        if (edgeLeft(RESIZE_CORNER) && edgeTop(RESIZE_CORNER))
            anchor = Anchor::BOTTOM_RIGHT;
        else if (edgeLeft(RESIZE_CORNER))
            anchor = Anchor::TOP_RIGHT;
        else if (edgeTop(RESIZE_CORNER))
            anchor = Anchor::BOTTOM_LEFT;
        draggingTarget->window()->reconcileFloatingCommittedSize(anchor);
    }
    return true;
}

void CDragStateController::mouseMove(const Vector2D& mousePos) {
    mouseMoveInternal(mousePos, false, false);
}

void CDragStateController::mouseMoveInternal(const Vector2D& mousePos, bool bypassThrottle, bool bypassGate, bool armTimeout) {
    if (m_target.expired())
        return;

    const auto  DRAGGINGTARGET = m_target.lock();
    static auto PDRAGTHRESHOLD = CConfigValue<Config::INTEGER>("binds:drag_threshold");

    // Window invalid or drag begin size 0,0 meaning we rejected it.
    if ((!validMapped(DRAGGINGTARGET->window()) || m_beginDragSizeXY == Vector2D())) {
        dragEnd();
        return;
    }

    // Yoink dragged window here instead if using drag_threshold and it has been reached
    const int64_t EFFECTIVE_THRESHOLD = effectiveDragThreshold(*PDRAGTHRESHOLD, m_exclusiveDeviceGrab, m_dragMode);
    if (EFFECTIVE_THRESHOLD > 0 && !m_dragThresholdReached) {
        if ((m_beginDragUntransformedXY.distanceSq(Pointer::mgr()->untransformedPosition()) <= std::pow(EFFECTIVE_THRESHOLD, 2) && m_beginDragXY == m_lastDragXY))
            return;
        m_dragThresholdReached = true;
        if (updateDragWindow())
            return;
        if (!isResizeMode(m_dragMode))
            Pointer::Cursor::overrideController()->setOverride("grabbing", Pointer::Cursor::CURSOR_OVERRIDE_SPECIAL_ACTION);
        m_events.motion.emit();
    }

    const auto  NOW         = Time::steadyNow();
    const auto  DELTA       = Vector2D(mousePos.x - m_beginDragXY.x, mousePos.y - m_beginDragXY.y);
    const auto  TICKDELTA   = Vector2D(mousePos.x - m_lastDragXY.x, mousePos.y - m_lastDragXY.y);
    const bool  RESIZE_MODE = isResizeMode(m_dragMode);
    const auto  DRAG_WINDOW = DRAGGINGTARGET->window();

    if (RESIZE_MODE && !bypassGate && DRAG_WINDOW && DRAG_WINDOW->backend().hasPendingResize() && m_lastResizeTime.has_value() &&
        NOW - *m_lastResizeTime < RESIZE_GATE_TIMEOUT) {
        m_pendingResizePos = mousePos;
        if (armTimeout && (!m_resizeTimeoutTimer || !m_resizeTimeoutTimer->armed()))
            armResizeTimeout(RESIZE_GATE_TIMEOUT);
        return;
    }

    static auto  SNAPENABLED = CConfigValue<Config::BOOL>("general:snap:enabled");

    const double TIMERDELTA_MS = m_lastApplyTime.has_value()
        ? std::chrono::duration<double, std::milli>(NOW - *m_lastApplyTime).count()
        : std::numeric_limits<double>::infinity();
    const double MSDELTA_MS = m_lastMotionSampleTime.has_value()
        ? std::chrono::duration<double, std::milli>(NOW - *m_lastMotionSampleTime).count()
        : 0.0;

    PHLMONITOR   rateMonitor = (DRAG_WINDOW && DRAG_WINDOW->m_monitor) ? DRAG_WINDOW->m_monitor.lock() : nullptr;
    if (!rateMonitor)
        rateMonitor = State::monitorState()->mostHzMonitor();
    const double REFRESH_HZ    = (rateMonitor && rateMonitor->m_refreshRate > 0.f) ? sc<double>(rateMonitor->m_refreshRate) : 60.0;
    const double MSMONITOR     = 1000.0 / REFRESH_HZ;
    bool         canSkipUpdate = true;

    m_lastMotionSampleTime = NOW;

    if (m_mouseMoveEventCount == 1)
        m_totalMotionDeltaMs = 0.0;

    if (MSMONITOR > 16.0) {
        m_totalMotionDeltaMs += MSDELTA_MS < MSMONITOR ? MSDELTA_MS : (m_totalMotionDeltaMs / sc<double>(m_mouseMoveEventCount));
        m_mouseMoveEventCount += 1;

        // check if time-window is enough to skip update on 60hz monitor
        canSkipUpdate = std::clamp(MSMONITOR - TIMERDELTA_MS, 0.0, MSMONITOR) > m_totalMotionDeltaMs / sc<double>(m_mouseMoveEventCount);
    }

    if (std::abs(TICKDELTA.x) < 1.f && std::abs(TICKDELTA.y) < 1.f)
        return;

    if (!bypassThrottle && TIMERDELTA_MS < MSMONITOR && canSkipUpdate && (m_dragMode != MBIND_MOVE)) {
        if (RESIZE_MODE) {
            m_pendingResizePos = mousePos;
            if (armTimeout) {
                const auto REMAINING_US = std::max<int64_t>(1000, sc<int64_t>(std::ceil((MSMONITOR - TIMERDELTA_MS) * 1000.0)));
                armResizeTimeout(std::chrono::microseconds(REMAINING_US));
            }
        }
        return;
    }

    if (RESIZE_MODE)
        m_pendingResizePos.reset();

    m_lastApplyTime = NOW;

    m_lastDragXY = mousePos;

    DRAGGINGTARGET->damageEntire();

    const auto MOTIONWINDOW = DRAGGINGTARGET->window();
    const bool TRACKMOTION  = validMapped(MOTIONWINDOW);
    CBox       previousFull;

    if (TRACKMOTION)
        previousFull = MOTIONWINDOW->getFullWindowBoundingBox();

    if (m_dragMode == MBIND_MOVE) {

        const Vector2D OLD_POS = DRAGGINGTARGET->position().pos();
        Vector2D       newPos  = mousePos - m_dragHotspot;
        Vector2D       newSize = DRAGGINGTARGET->position().size();

        if (*SNAPENABLED && !m_draggingTiled)
            Layout::mgr()->performSnap(newPos, newSize, DRAGGINGTARGET, MBIND_MOVE, -1, m_beginDragSizeXY);

        newPos = newPos.round();

        {
            m_deferringMoveUpdatesFor = DRAGGINGTARGET;
            Hyprutils::Utils::CScopeGuard clearDefer([this] { m_deferringMoveUpdatesFor.reset(); });

            if (DRAGGINGTARGET->floating())
                Layout::mgr()->setTargetGeom({newPos, newSize}, DRAGGINGTARGET);
            else
                DRAGGINGTARGET->setPositionGlobal({newPos, newSize});
        }

        if (const auto ALGO = floatingAlgoOf(DRAGGINGTARGET); ALGO && DRAGGINGTARGET->floating() && !m_draggingTiled && m_dragThresholdReached)
            ALGO->dragMoved(DRAGGINGTARGET, mousePos);

        DRAGGINGTARGET->warpPositionSize();

        const Vector2D MOVE_DELTA = DRAGGINGTARGET->position().pos() - OLD_POS;
        if (MOTIONWINDOW && MOVE_DELTA != Vector2D{}) {
            std::vector<PHLWINDOW> visited = {MOTIONWINDOW};
            std::vector<PHLWINDOW> stack   = MOTIONWINDOW->attachedModalChildren();
            while (!stack.empty()) {
                auto child = stack.back();
                stack.pop_back();
                if (!child || std::ranges::contains(visited, child))
                    continue;
                visited.emplace_back(child);

                if (const auto CHILD_TARGET = child->layoutTarget(); CHILD_TARGET && CHILD_TARGET->floating()) {
                    CBox childBox = CHILD_TARGET->position();
                    childBox.translate(MOVE_DELTA);
                    Layout::mgr()->setTargetGeom(childBox, CHILD_TARGET);
                    CHILD_TARGET->warpPositionSize();
                }

                for (const auto& grandChild : child->attachedModalChildren())
                    stack.emplace_back(grandChild);
            }
        }
    } else if (isResizeMode(m_dragMode)) {
        if (DRAGGINGTARGET->floating()) {
            const auto ALGO = floatingAlgoOf(DRAGGINGTARGET);
            if (!m_splitResizeActive || !ALGO || !ALGO->resizeDragMoved(DRAGGINGTARGET, DELTA, m_grabbedCorner)) {
                Vector2D MINSIZE = DRAGGINGTARGET->minSize().value_or(Vector2D{MIN_WINDOW_SIZE, MIN_WINDOW_SIZE});
                Vector2D MAXSIZE = DRAGGINGTARGET->maxSize().value_or(Math::VECTOR2D_MAX);

                Vector2D newSize = m_beginDragSizeXY;
                Vector2D newPos  = m_beginDragPositionXY;

                if (edgeRight(m_grabbedCorner))
                    newSize.x += DELTA.x;
                else if (edgeLeft(m_grabbedCorner))
                    newSize.x -= DELTA.x;

                if (edgeBottom(m_grabbedCorner))
                    newSize.y += DELTA.y;
                else if (edgeTop(m_grabbedCorner))
                    newSize.y -= DELTA.y;

                eMouseBindMode mode = m_dragMode;
                if (DRAGGINGTARGET->window() && DRAGGINGTARGET->window()->m_ruleApplicator->keepAspectRatio().valueOrDefault() && mode != MBIND_RESIZE_BLOCK_RATIO)
                    mode = MBIND_RESIZE_FORCE_RATIO;

                if (m_beginDragSizeXY.x >= 1 && m_beginDragSizeXY.y >= 1 && mode == MBIND_RESIZE_FORCE_RATIO) {

                    const float RATIO = m_beginDragSizeXY.y / m_beginDragSizeXY.x;

                    if (MINSIZE.x * RATIO > MINSIZE.y)
                        MINSIZE = Vector2D(MINSIZE.x, MINSIZE.x * RATIO);
                    else
                        MINSIZE = Vector2D(MINSIZE.y / RATIO, MINSIZE.y);

                    if (MAXSIZE.x * RATIO < MAXSIZE.y)
                        MAXSIZE = Vector2D(MAXSIZE.x, MAXSIZE.x * RATIO);
                    else
                        MAXSIZE = Vector2D(MAXSIZE.y / RATIO, MAXSIZE.y);

                    if (newSize.x * RATIO > newSize.y)
                        newSize = Vector2D(newSize.x, newSize.x * RATIO);
                    else
                        newSize = Vector2D(newSize.y / RATIO, newSize.y);
                }

                newSize = newSize.clamp(MINSIZE, MAXSIZE);

                if (edgeLeft(m_grabbedCorner))
                    newPos.x += (m_beginDragSizeXY - newSize).x;
                if (edgeTop(m_grabbedCorner))
                    newPos.y += (m_beginDragSizeXY - newSize).y;

                if (*SNAPENABLED) {
                    Layout::mgr()->performSnap(newPos, newSize, DRAGGINGTARGET, mode, m_grabbedCorner, m_beginDragSizeXY);
                    newSize = newSize.clamp(MINSIZE, MAXSIZE);
                }

                CBox wb = {newPos, newSize};
                wb.round();

                {
                    m_deferringMoveUpdatesFor = DRAGGINGTARGET;
                    Hyprutils::Utils::CScopeGuard clearDefer([this] { m_deferringMoveUpdatesFor.reset(); });
                    Layout::mgr()->setTargetGeom(wb, DRAGGINGTARGET);
                }
                DRAGGINGTARGET->warpPositionSize();
            }
        } else {
            Layout::mgr()->resizeTarget(TICKDELTA, DRAGGINGTARGET, m_grabbedCorner);
            DRAGGINGTARGET->warpPositionSize();
        }
    }

    if (TRACKMOTION)
        MOTIONWINDOW->effects().onPositionUpdate(previousFull, MOTIONWINDOW->getFullWindowBoundingBox(), Desktop::View::WINDOW_UPDATE_MOUSE);

    // a moved target follows the cursor, a resized one its middle point
    const Vector2D REFPOINT = m_dragMode == MBIND_MOVE ? mousePos : DRAGGINGTARGET->position().middle();

    const auto     PMONITOR = State::monitorState()->query().vec(REFPOINT).run();

    if (PMONITOR && PMONITOR->m_activeWorkspace && DRAGGINGTARGET->floating() /* If we're resizing a tiled target, don't do this */) {
        const auto OLD_SPACE = DRAGGINGTARGET->space();
        const auto WS        = PMONITOR->m_activeSpecialWorkspace ? PMONITOR->m_activeSpecialWorkspace : PMONITOR->m_activeWorkspace;
        if (WS->space() != OLD_SPACE) {
            DRAGGINGTARGET->assignToSpace(WS->space());

            if (const auto ALGO = floatingAlgoOf(DRAGGINGTARGET);
                ALGO && m_dragMode == MBIND_MOVE && !m_draggingTiled && m_dragThresholdReached && DRAGGINGTARGET->space() != OLD_SPACE) {
                ALGO->dragBegan(DRAGGINGTARGET, mousePos);
                ALGO->dragMoved(DRAGGINGTARGET, mousePos);
            }
        }
    }

    DRAGGINGTARGET->damageEntire();
    m_events.motion.emit();

    if (DRAGGINGTARGET->floating()) {
        const auto NOW = Time::steadyNow();
        if (!m_lastGeomEvent || NOW - *m_lastGeomEvent >= std::chrono::milliseconds(150)) {
            m_lastGeomEvent = NOW;
            emitWindowGeom(DRAGGINGTARGET);
        }
    }

    if (RESIZE_MODE && armTimeout) {
        m_lastResizeTime = Time::steadyNow();
        armResizeTimeout();
    }
}
