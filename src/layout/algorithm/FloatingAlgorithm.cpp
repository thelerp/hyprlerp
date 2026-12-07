#include "FloatingAlgorithm.hpp"
#include "Algorithm.hpp"
#include "../space/Space.hpp"
#include "../../managers/fullscreen/FullscreenController.hpp"
#include "../../managers/fullscreen/handler/FullscreenHandler.hpp"
#include <hyprutils/math/Box.hpp>
#include <optional>

using namespace Layout;

void IFloatingAlgorithm::recalculate(eRecalculateReason reason) {
    if (!m_parent || !m_parent->space())
        return;

    // Avoid further pos recalc if in fullscreen
    if (Fullscreen::controller()->hasFullscreen(m_parent->space()->workspace(), true)) {
        m_defaultFullscreenHandler->syncTargetSizeAndPosition();
        return;
    }
}

void IFloatingAlgorithm::updateTarget(SP<ITarget> target) {
    ;
}

void IFloatingAlgorithm::recenter(SP<ITarget> t) {
    const auto LAST = t->lastFloatingSize();

    if (LAST.x <= 5 || LAST.y <= 5)
        return;

    t->setPositionGlobal({m_parent->space()->workArea().middle() - LAST / 2.F, LAST});
}

void IFloatingAlgorithm::dragBegan(SP<ITarget> target, const Vector2D& pointer) {
    ;
}

void IFloatingAlgorithm::dragMoved(SP<ITarget> target, const Vector2D& pointer) {
    ;
}

void IFloatingAlgorithm::dragEnded(SP<ITarget> target, const Vector2D& pointer) {
    ;
}

bool IFloatingAlgorithm::snapTarget(SP<ITarget> target, eFloatingSnap snap) {
    return false;
}

uint8_t IFloatingAlgorithm::resizeDragBegan(SP<ITarget> target, eRectCorner corner, const Vector2D& pointer, bool forcedEdge) {
    return 0;
}

bool IFloatingAlgorithm::resizeDragMoved(SP<ITarget> target, const Vector2D& delta, eRectCorner corner) {
    return false;
}

void IFloatingAlgorithm::resizeDragEnded(SP<ITarget> target) {
    ;
}

std::optional<CBox> IFloatingAlgorithm::dragPreview() const {
    return std::nullopt;
}

std::optional<SDragPreviewState> IFloatingAlgorithm::dragPreviewState() const {
    return std::nullopt;
}

std::optional<CBox> IFloatingAlgorithm::getFloatingRestoreBox(SP<ITarget> target) const {
    return std::nullopt;
}
