#pragma once

#include <algorithm>
#include <cstdint>
#include <optional>

#include "../../../helpers/math/Math.hpp"
#include "../types/Geometric.hpp"

namespace Desktop::View {
    class CWindow;

    struct SWindowBoxContract {
        CBox                content;
        SBoxExtents         reservedExtents;
        SBoxExtents         inputExtents;
        SBoxExtents         visualExtents;
        CBox                clientGeometry;
        std::optional<CBox> clientCrop;
        Vector2D            surfaceOrigin;
        Vector2D            configuredClientSize;

        CBox                reservedOuter() const {
            return content.copy().addExtents(reservedExtents);
        }

        SBoxExtents interactiveExtents() const {
            SBoxExtents ext = reservedExtents;
            ext.addExtents(inputExtents);
            return ext;
        }

        CBox interactiveOuter() const {
            return content.copy().addExtents(interactiveExtents());
        }

        SBoxExtents fullExtents() const {
            SBoxExtents ext = reservedExtents;
            ext.addExtents(visualExtents);
            return ext;
        }

        CBox visualOuter() const {
            return content.copy().addExtents(fullExtents());
        }

        static CBox contentFromOuter(const CBox& outer, const SBoxExtents& ext) {
            return CBox{
                outer.x + ext.topLeft.x,
                outer.y + ext.topLeft.y,
                std::max(1.0, outer.w - (ext.topLeft.x + ext.bottomRight.x)),
                std::max(1.0, outer.h - (ext.topLeft.y + ext.bottomRight.y)),
            }
                .round();
        }

        static CBox clampContentToWorkArea(const CBox& desiredContent, const CBox& workArea, const SBoxExtents& ext, bool fully = true) {
            if (workArea.empty())
                return desiredContent;

            CBox targetBox = desiredContent.copy().addExtents(ext);

            if (fully) {
                targetBox.x = std::max(targetBox.x, workArea.x);
                targetBox.y = std::max(targetBox.y, workArea.y);

                if (targetBox.x + targetBox.w > workArea.x + workArea.w)
                    targetBox.x = std::max(workArea.x, workArea.x + workArea.w - targetBox.w);

                if (targetBox.y + targetBox.h > workArea.y + workArea.h)
                    targetBox.y = std::max(workArea.y, workArea.y + workArea.h - targetBox.h);
            } else {
                // If we would move offscreen, place centerpoint on nearest edge instead.
                if (targetBox.intersection(workArea).empty()) {
                    targetBox.x = std::max(targetBox.x, workArea.x - (targetBox.w / 2.0));
                    targetBox.y = std::max(targetBox.y, workArea.y - (targetBox.h / 2.0));

                    if (targetBox.x > workArea.x + workArea.w)
                        targetBox.x = workArea.x + workArea.w - (targetBox.w / 2.0);

                    if (targetBox.y > workArea.y + workArea.h)
                        targetBox.y = workArea.y + workArea.h - (targetBox.h / 2.0);
                }
            }

            return targetBox.addExtents(SBoxExtents{.topLeft = -ext.topLeft, .bottomRight = -ext.bottomRight});
        }
    };

    namespace WindowGeometry {
        enum class eFloatingSizeAnchor : uint8_t {
            TOP_LEFT,
            TOP_RIGHT,
            BOTTOM_LEFT,
            BOTTOM_RIGHT,
            CENTER_X_TOP,
        };

        struct SFloatingCommittedSizeInput {
            Vector2D committedSize;
            Vector2D lastCommittedSize;
            Vector2D goalSize;
            bool     isMapped                = false;
            bool     isHidden                = false;
            bool     isX11                   = false;
            bool     isFloating              = false;
            bool     isFullscreenOrMaximized = false;
            bool     isEdgeTiled             = false;
            bool     sizeChangePending       = false;
            bool     animatingIn             = false;
            bool     isBeingDragged          = false;
            bool     hasPendingResize        = false;
            bool     wasPendingResize        = false;
        };

        struct SFloatingCommittedSizeDecision {
            bool                shouldApply         = false;
            bool                updateLastCommitted = false;
            eFloatingSizeAnchor anchor              = eFloatingSizeAnchor::TOP_LEFT;
        };

        SFloatingCommittedSizeDecision decideFloatingCommittedSize(const SFloatingCommittedSizeInput& in, eFloatingSizeAnchor settleAnchor = eFloatingSizeAnchor::TOP_LEFT);
        Vector2D                       anchoredFloatingPosition(const Vector2D& goalPos, const Vector2D& goalSize, const Vector2D& newSize, eFloatingSizeAnchor anchor);

        CBox                           clientGeometry(const CWindow& window);
        std::optional<CBox>            clientCrop(const CWindow& window);
        Vector2D                       surfaceOrigin(const CWindow& window, IGeometric::eGeometricValueType type = IGeometric::GEOMETRIC_CURRENT);
        Vector2D                       configuredClientSize(const CWindow& window, IGeometric::eGeometricValueType type = IGeometric::GEOMETRIC_GOAL);
        SWindowBoxContract             boxes(const CWindow& window, IGeometric::eGeometricValueType type = IGeometric::GEOMETRIC_CURRENT);
        SBoxExtents                    interactiveExtents(const CWindow& window);
        CBox                           hitBox(const CWindow& window, uint16_t properties, int borderGrabArea, int hitboxShrink);
        CBox                           presentedContentBox(const CWindow& window, const Vector2D& wsOffset, const Vector2D& floatingOffset = {});
    }
}
