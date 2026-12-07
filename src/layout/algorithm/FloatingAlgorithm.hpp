#pragma once

#include "../../helpers/math/Math.hpp"
#include "../../helpers/memory/Memory.hpp"

#include "ModeAlgorithm.hpp"
#include <hyprutils/math/Box.hpp>
#include <optional>

#include <optional>

namespace Layout {

    class ITarget;
    class CAlgorithm;

    struct SDragPreviewState {
        CBox  box;
        CBox  goalBox;
        float alpha     = 0;
        float goalAlpha = 0;
    };

    enum eFloatingSnap : uint8_t {
        FLOATING_SNAP_LEFT = 0,
        FLOATING_SNAP_RIGHT,
        FLOATING_SNAP_UP,
        FLOATING_SNAP_DOWN,
        FLOATING_SNAP_TOP_LEFT,
        FLOATING_SNAP_TOP_RIGHT,
        FLOATING_SNAP_BOTTOM_LEFT,
        FLOATING_SNAP_BOTTOM_RIGHT,
    };

    class IFloatingAlgorithm : public IModeAlgorithm {
      public:
        virtual ~IFloatingAlgorithm() = default;

        // a target is being moved by a delta
        virtual void moveTarget(const Vector2D& Δ, SP<ITarget> target) = 0;

        // a target is moved to a pos x size
        virtual void                             setTargetGeom(const CBox& geom, SP<ITarget> target) = 0;

        // Update cached geometry after geometry changes/initialization/transfers/swaps; implementations must not move the target.
        virtual void                             updateTarget(SP<ITarget> target);

        virtual void                             recenter(SP<ITarget> t);

        virtual void                             recalculate(eRecalculateReason reason = RECALCULATE_REASON_UNKNOWN);

        virtual std::optional<CBox>              getFloatingRestoreBox(SP<ITarget> target) const;

        virtual void                             dragBegan(SP<ITarget> target, const Vector2D& pointer);
        virtual void                             dragMoved(SP<ITarget> target, const Vector2D& pointer);
        virtual void                             dragEnded(SP<ITarget> target, const Vector2D& pointer);
        virtual bool                             snapTarget(SP<ITarget> target, eFloatingSnap snap);
        virtual uint8_t                          resizeDragBegan(SP<ITarget> target, eRectCorner corner, const Vector2D& pointer, bool forcedEdge);
        virtual bool                             resizeDragMoved(SP<ITarget> target, const Vector2D& delta, eRectCorner corner);
        virtual void                             resizeDragEnded(SP<ITarget> target);
        virtual std::optional<CBox>              dragPreview() const;
        virtual std::optional<SDragPreviewState> dragPreviewState() const;

      protected:
        IFloatingAlgorithm() = default;

        friend class Layout::CAlgorithm;
    };
}
