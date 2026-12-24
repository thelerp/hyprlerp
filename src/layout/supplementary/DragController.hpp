#pragma once

#include "../target/Target.hpp"
#include "../../keybinds/MouseBindMode.hpp"
#include "../../helpers/signal/Signal.hpp"
#include "../../helpers/time/Time.hpp"

#include <optional>

namespace EventLoop {
    class CEventLoopTimer;
    struct SEventLoopDoLaterLock;
}
class CMonitorWindowTransactionTest;
class CWindowTargetAndDragTest;

namespace Layout {
    enum eRectCorner : uint8_t;
}

namespace Layout::Supplementary {

    // DragStateController contains logic to begin and end a drag, which shouldn't be part of the layout's job. It's stuff like
    // toggling float when dragging tiled, remembering sizes, checking deltas, etc.
    class CDragStateController {
      public:
        CDragStateController() = default;
        ~CDragStateController();

        void           dragBegin(SP<ITarget> target, eMouseBindMode mode, std::optional<Layout::eRectCorner> forcedEdge = std::nullopt, bool exclusiveDeviceGrab = false);
        bool           dragEnd();

        void           mouseMove(const Vector2D& mousePos);
        void           onWindowCommitted(PHLWINDOW window);
        eMouseBindMode mode() const;
        bool           wasDraggingWindow() const;
        bool           dragThresholdReached() const;
        void           resetDragThresholdReached();
        bool           draggingTiled() const;
        bool           exclusiveDeviceGrab() const;

        /*
            Called to try to pick up window for dragging.
            Updates drag related variables and floats window if threshold reached.
            Return true to reject
        */
        bool        updateDragWindow();

        SP<ITarget> target() const;
        bool        isDeferringMoveUpdates(const SP<ITarget>& target) const;

        struct {
            CSignalT<> motion;
            CSignalT<> ended;
        } m_events;

      private:
        void mouseMoveInternal(const Vector2D& mousePos, bool bypassThrottle, bool bypassGate, bool armTimeout = true);
        void armResizeTimeout(Time::steady_dur timeout = std::chrono::milliseconds(100));
        void onResizeTimeout();
        void clearResizeGate();
        friend class ::CMonitorWindowTransactionTest;
        friend class ::CWindowTargetAndDragTest;

        WP<ITarget>                          m_target;
        WP<ITarget>                          m_deferringMoveUpdatesFor;

        eMouseBindMode                       m_dragMode             = MBIND_INVALID;
        bool                                 m_wasDraggingWindow    = false;
        bool                                 m_dragThresholdReached = false;
        bool                                 m_draggingTiled        = false;
        bool                                 m_exclusiveDeviceGrab  = false;
        bool                                 m_splitResizeActive    = false;

        int                                  m_mouseMoveEventCount = 0;
        Vector2D                             m_dragHotspot;
        Vector2D                             m_beginDragXY;
        Vector2D                             m_beginDragUntransformedXY;
        Vector2D                             m_lastDragXY;
        Vector2D                             m_beginDragPositionXY;
        Vector2D                             m_beginDragSizeXY;
        Vector2D                             m_draggingWindowOriginalFloatSize;
        Layout::eRectCorner                  m_grabbedCorner = sc<Layout::eRectCorner>(0) /* CORNER_NONE */;
        std::optional<Layout::eRectCorner>   m_forcedGrabbedCorner;

        std::optional<Vector2D>              m_pendingResizePos;
        std::optional<Time::steady_tp>       m_lastResizeTime;
        std::optional<Time::steady_tp>       m_lastApplyTime;
        std::optional<Time::steady_tp>       m_lastMotionSampleTime;
        double                               m_totalMotionDeltaMs = 0.0;
        std::optional<Time::steady_tp>       m_lastGeomEvent;
        UP<EventLoop::SEventLoopDoLaterLock> m_resizeReplayLock;
        SP<EventLoop::CEventLoopTimer>       m_resizeTimeoutTimer;
    };
};
