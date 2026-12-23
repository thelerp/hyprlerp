#pragma once

#include "../../FloatingAlgorithm.hpp"
#include "../../../../helpers/AnimatedVariable.hpp"
#include "../../../../helpers/signal/Signal.hpp"

#include <map>
#include <optional>

namespace Layout {
    class CAlgorithm;
}

namespace Layout::Floating {
    class CDefaultFloatingAlgorithm : public IFloatingAlgorithm {
      public:
        CDefaultFloatingAlgorithm();
        virtual ~CDefaultFloatingAlgorithm();

        virtual void                             newTarget(SP<ITarget> target) override;
        virtual void                             movedTarget(SP<ITarget> target, std::optional<Vector2D> focalPoint = std::nullopt) override;
        virtual void                             removeTarget(SP<ITarget> target) override;

        virtual void                             resizeTarget(const Vector2D& Δ, SP<ITarget> target, eRectCorner corner = CORNER_NONE) override;
        virtual void                             moveTarget(const Vector2D& Δ, SP<ITarget> target) override;

        virtual void                             setTargetGeom(const CBox& geom, SP<ITarget> target) override;

        virtual void                             swapTargets(SP<ITarget> a, SP<ITarget> b) override;
        virtual void                             moveTargetInDirection(SP<ITarget> t, Math::eDirection dir, bool silent) override;

        virtual void                             updateTarget(SP<ITarget> target) override;

        virtual void                             recenter(SP<ITarget> t) override;
        virtual void                             recalculate(eRecalculateReason reason = RECALCULATE_REASON_UNKNOWN);
        virtual std::optional<CBox>              getFloatingRestoreBox(SP<ITarget> target) const override;

        virtual void                             dragBegan(SP<ITarget> target, const Vector2D& pointer);
        virtual void                             dragMoved(SP<ITarget> target, const Vector2D& pointer);
        virtual void                             dragEnded(SP<ITarget> target, const Vector2D& pointer);
        virtual bool                             snapTarget(SP<ITarget> target, eFloatingSnap snap) override;
        virtual uint8_t                          resizeDragBegan(SP<ITarget> target, eRectCorner corner, const Vector2D& pointer, bool forcedEdge);
        virtual bool                             resizeDragMoved(SP<ITarget> target, const Vector2D& delta, eRectCorner corner);
        virtual void                             resizeDragEnded(SP<ITarget> target);
        virtual std::optional<CBox>              dragPreview() const;
        virtual std::optional<SDragPreviewState> dragPreviewState() const;

      private:
        struct SEdgeZoneResult {
            std::optional<CBox> box;
            bool                maximize   = false;
            uint8_t             tiledEdges = 0;
        };

        struct SWindowData {
            CBox                    lastBox;
            std::optional<Vector2D> fullSize;
            std::optional<CBox>     savedLocalBox; // monitor-origin-relative box preserved across clamping
            std::optional<Vector2D> savedRelPos;   // working-area fractional origin preserved across resolution changes
            std::optional<Vector2D> savedAreaSize; // working-area size when savedLocalBox and savedRelPos were captured
        };

        struct SEdgeTileData {
            CBox preTileBox;
            CBox tiledBox;
            CBox relArea;
        };

        struct SSplitResizeMember {
            WP<ITarget> target;
            CBox        startOuter;
            SBoxExtents reserved;
            Vector2D    minClientSize;
            Vector2D    maxClientSize;
        };

        struct SSplitResizeState {
            bool                            active     = false;
            bool                            hasX       = false;
            bool                            hasY       = false;
            double                          startSeamX = 0.0;
            double                          startSeamY = 0.0;
            WP<ITarget>                     target;
            std::vector<SSplitResizeMember> leftSide;
            std::vector<SSplitResizeMember> rightSide;
            std::vector<SSplitResizeMember> topSide;
            std::vector<SSplitResizeMember> bottomSide;
        };

        CBox                                 fitBoxInWorkArea(const CBox& box, SP<ITarget> t, bool fully = true);
        std::optional<CBox>                  placeNewTarget(SP<ITarget> target, const std::optional<Vector2D>& desiredSize, bool hasClientPos, bool posOverridden);
        void                                 recordTargetSize(const PHLWINDOW& window);
        void                                 flushSpaceTargets();
        void                                 initAreaIfUnset();
        void                                 pruneExpiredTargets();
        bool                                 isActiveTiledSibling(const SP<ITarget>& t, const SP<ITarget>& exclude) const;
        void                                 syncTiledRecord(const SP<ITarget>& t, const SBoxExtents& reserved, const CBox& area);
        void                                 reclaimSubdividedColumn(const SP<ITarget>& departed, const CBox& departedOuter);

        SEdgeZoneResult                      evaluateEdgeZone(const SP<ITarget>& target, const Vector2D& pointer) const;
        SEdgeZoneResult                      zoneForSnap(const SP<CSpace>& space, const SP<ITarget>& target, const CBox& area, eFloatingSnap snap) const;
        bool                                 trySwapOppositeHalf(const SP<CSpace>& space, const SP<ITarget>& target, const CBox& area, eFloatingSnap snap);
        void                                 applyEdgeSnap(const SP<ITarget>& target, const SEdgeZoneResult& zone, const CBox& preTileBox);
        void                                 setPreviewGoal(const std::optional<CBox>& box, const SP<ITarget>& target);
        void                                 resetPreview();
        void                                 damagePreview();

        CBox                                 setPositionGlobal(SP<ITarget> t, const CBox& box, uint8_t flags = TARGET_UPDATE_NONE);

        std::map<WP<ITarget>, SWindowData>   m_datas;
        std::map<WP<ITarget>, SEdgeTileData> m_tiledTargets;
        bool                                 m_haveArea = false;
        CBox                                 m_area;
        Vector2D                             m_areaMonOrigin;
        Vector2D                             m_areaMonSize;
        WP<ITarget>                          m_dragTarget;
        CBox                                 m_preDragBox;
        SSplitResizeState                    m_splitResize;
        PHLANIMVAR<Vector2D>                 m_previewPos;
        PHLANIMVAR<Vector2D>                 m_previewSize;
        PHLANIMVAR<float>                    m_previewAlpha;
        std::optional<CBox>                  m_previewGoalBox;
        WP<ITarget>                          m_previewTarget;
        CBox                                 m_previewDamagedBox;
        CHyprSignalListener                  m_windowCloseListener;
        CHyprSignalListener                  m_exitListener;
    };
};
