#include "WindowGeometry.hpp"
#include "../../DockOcclusion.hpp"
#include "Window.hpp"
#include "WindowPresentation.hpp"
#include "../../../config/ConfigValue.hpp"
#include "../../../config/shared/animation/AnimationTree.hpp"
#include "../../../fullscreen/FullscreenController.hpp"
#include "../../../output/Monitor.hpp"
#include "../../../output/MonitorWindowTransaction.hpp"
#include "../../../output/Damage.hpp"
#include "../../../protocols/core/Compositor.hpp"
#include "../../../render/decorations/DecorationPositioner.hpp"

#include <utility>

using namespace Desktop::View;

// A move during the open animation uses windowsMove, like the neighbors.
static void setOpeningAnimToMove(PHLANIMVAR<Vector2D>& animation, const Vector2D& goal) {
    if (!animation->isBeingAnimated() || animation->goal() == goal)
        return;

    if (animation->getConfig() != Config::animationTree()->getAnimationPropertyConfig("windowsIn"))
        return;

    animation->setConfig(Config::animationTree()->getAnimationPropertyConfig("windowsMove"));
}

Vector2D CWindow::position(eGeometricValueType type) const {
    if (type == GEOMETRIC_GOAL && m_pendingGeometry)
        return m_pendingGeometry->box.pos();

    return CGeometricMovableAnimated::position(type);
}

Vector2D CWindow::size(eGeometricValueType type) const {
    if (type == GEOMETRIC_GOAL && m_pendingGeometry)
        return m_pendingGeometry->box.size();

    return CGeometricMovableAnimated::size(type);
}

CBox CWindow::geometricBox(eGeometricValueType type) const {
    return {position(type), size(type)};
}

void CWindow::move(const Vector2D& position) {
    if (m_pendingGeometry) {
        setBox({position, size(GEOMETRIC_GOAL)});
        return;
    }

    setOpeningAnimToMove(m_realPosition, position);
    CGeometricMovableAnimated::move(position);
}

void CWindow::resize(const Vector2D& size) {
    if (m_pendingGeometry) {
        setBox({position(GEOMETRIC_GOAL), size});
        return;
    }

    setOpeningAnimToMove(m_realSize, size);
    CGeometricMovableAnimated::resize(size);
}

void CWindow::setBox(const CBox& box) {
    if (m_pendingGeometry && canStageGeometry() && m_monitor && m_monitor->m_windowTransaction) {
        m_monitor->m_windowTransaction->queue(m_self.lock(), box);
        return;
    }

    cancelPendingGeometry();

    setOpeningAnimToMove(m_realPosition, box.pos());
    setOpeningAnimToMove(m_realSize, box.size());
    CGeometricMovableAnimated::setBox(box);
    if (auto* occ = Desktop::dockOcclusionIfActive())
        occ->recomputeForWindow(m_self.lock());
}

void CWindow::finishAnimation() {
    if (m_pendingGeometry) {
        m_pendingGeometry->warp = true;
        return;
    }

    CGeometricMovableAnimated::finishAnimation();
}

void CWindow::stageGeometry(const CBox& box) {
    const bool WARP   = m_pendingGeometry && m_pendingGeometry->warp;
    const bool READY  = m_pendingGeometry && m_pendingGeometry->ready && m_pendingGeometry->box.size() == box.size();
    m_pendingGeometry = SPendingGeometry{.box = box, .warp = WARP, .ready = READY};
}

bool CWindow::canStageGeometry() const {
    static const auto PTIMEOUT = CConfigValue<Config::INTEGER>("misc:transaction_timeout");
    // Keep in-flight presentation changes until the existing batch can publish safely.
    return (*PTIMEOUT > 0 || m_pendingGeometry) && mapped() && !m_geometryTransactionsBlocked && !backend().traits().overrideRedirect && !m_sizeChangePending;
}

void CWindow::flushPendingGeometry() {
    if (m_geometryTransaction) {
        m_geometryTransaction->flush(m_self.lock());
        return;
    }
    applyPendingGeometry();
}

bool CWindow::pendingGeometryResizes() const {
    return m_pendingGeometry && m_pendingGeometry->box.size() != CGeometricMovableAnimated::size(GEOMETRIC_GOAL);
}

void CWindow::applyPendingGeometry() {
    const auto PENDING = std::exchange(m_pendingGeometry, std::nullopt);
    if (!PENDING || !mapped()) {
        presentation().discardPendingState();
        return;
    }

    const auto SELF = m_self.lock();
    Monitor::Damage::window(SELF);

    setOpeningAnimToMove(m_realPosition, PENDING->box.pos());
    setOpeningAnimToMove(m_realSize, PENDING->box.size());
    CGeometricMovableAnimated::setBox(PENDING->box);
    if (auto* occ = Desktop::dockOcclusionIfActive())
        occ->recomputeForWindow(SELF);

    static auto PANIMATIONS   = CConfigValue<Config::INTEGER>("animations:enabled");
    const bool  WARP_POSITION = PENDING->warp || m_ruleApplicator->noAnim().valueOr(!*PANIMATIONS || !m_realPosition->enabled());
    const bool  WARP_SIZE     = PENDING->warp || m_ruleApplicator->noAnim().valueOr(!*PANIMATIONS || !m_realSize->enabled());

    if (WARP_POSITION)
        m_realPosition->warp();
    if (WARP_SIZE)
        m_realSize->warp();

    if (!m_pendingGeometry)
        presentation().applyPendingState();
    presentation().updateDecorations();
    Monitor::Damage::window(SELF);
}

void CWindow::discardPendingGeometry() {
    m_pendingGeometry.reset();
    presentation().discardPendingState();
}

void CWindow::cancelPendingGeometry() {
    if (m_geometryTransaction)
        m_geometryTransaction->remove(m_self.lock());
    else
        discardPendingGeometry();
}

namespace {
    std::optional<CBox> clientCropFromGeometry(const CWindow& window, const CBox& geom) {
        if (window.backend().isX11() || !window.backend().clientDecorated())
            return std::nullopt;

        const auto SURF = window.wlSurface() ? window.wlSurface()->resource() : nullptr;
        if (!SURF)
            return std::nullopt;

        const Vector2D SURF_SIZE = SURF->m_current.size;
        if (SURF_SIZE.x < 1 || SURF_SIZE.y < 1)
            return std::nullopt;

        if (geom.w < 1 || geom.h < 1)
            return std::nullopt;

        const CBox CROP = geom.intersection({0, 0, SURF_SIZE.x, SURF_SIZE.y});
        if (CROP.w < 1 || CROP.h < 1)
            return std::nullopt;

        if (CROP.x <= 0 && CROP.y <= 0 && CROP.w >= SURF_SIZE.x && CROP.h >= SURF_SIZE.y)
            return std::nullopt;

        return CROP;
    }

    Vector2D configuredClientSizeForContent(const CWindow& window, const Vector2D& contentSize) {
        Vector2D    expected = contentSize;
        const auto& inset    = window.csdContentInset();
        if (window.backend().isX11() || inset.empty())
            return expected;

        const auto SELF = window.m_self.lock();
        if (SELF && Fullscreen::controller() && Fullscreen::controller()->isFullscreen(SELF))
            return expected;

        expected.x += inset.left + inset.right;
        expected.y += inset.top + inset.bottom;
        return expected;
    }
}

namespace Desktop::View::WindowGeometry {
    CBox clientGeometry(const CWindow& window) {
        CBox geom = window.backend().geometry().box;
        if (!window.csdContentInsetActive())
            return geom;

        if (geom.w < 1.0 || geom.h < 1.0) {
            const auto SURF = window.wlSurface() ? window.wlSurface()->resource() : nullptr;
            if (!SURF || SURF->m_current.size.x < 1.0 || SURF->m_current.size.y < 1.0)
                return geom;
            geom = CBox{{}, SURF->m_current.size};
        }

        const auto&  inset  = window.csdContentInset();
        const double innerW = geom.w - inset.left - inset.right;
        const double innerH = geom.h - inset.top - inset.bottom;
        if (innerW < 1.0 || innerH < 1.0)
            return geom;

        return CBox{geom.x + inset.left, geom.y + inset.top, innerW, innerH};
    }

    std::optional<CBox> clientCrop(const CWindow& window) {
        return clientCropFromGeometry(window, clientGeometry(window));
    }

    Vector2D surfaceOrigin(const CWindow& window, IGeometric::eGeometricValueType type) {
        const auto POS = window.position(type);
        return window.backend().isX11() ? POS : POS - clientGeometry(window).pos();
    }

    Vector2D configuredClientSize(const CWindow& window, IGeometric::eGeometricValueType type) {
        return configuredClientSizeForContent(window, window.size(type));
    }

    SWindowBoxContract boxes(const CWindow& window, IGeometric::eGeometricValueType type) {
        SWindowBoxContract contract;
        contract.content = window.geometricBox(type);
        if (Render::decorationPositioner()) {
            contract.reservedExtents = Render::decorationPositioner()->getWindowDecorationReserved(window.m_self);
            contract.inputExtents    = Render::decorationPositioner()->getWindowDecorationExtents(window.m_self, true);
            contract.visualExtents   = Render::decorationPositioner()->getWindowDecorationExtents(window.m_self, false);
        }
        contract.clientGeometry       = clientGeometry(window);
        contract.clientCrop           = clientCropFromGeometry(window, contract.clientGeometry);
        contract.surfaceOrigin        = window.backend().isX11() ? contract.content.pos() : contract.content.pos() - contract.clientGeometry.pos();
        contract.configuredClientSize = configuredClientSizeForContent(window, contract.content.size());
        return contract;
    }

    SBoxExtents interactiveExtents(const CWindow& window) {
        SBoxExtents extents;
        if (!Render::decorationPositioner())
            return extents;
        extents.addExtents(Render::decorationPositioner()->getWindowDecorationReserved(window.m_self));
        extents.addExtents(Render::decorationPositioner()->getWindowDecorationExtents(window.m_self, true));
        return extents;
    }

    CBox hitBox(const CWindow& window, uint16_t properties, int borderGrabArea, int hitboxShrink) {
        CBox box;
        if (window.m_ruleApplicator && window.m_ruleApplicator->dimAround().valueOrDefault()) {
            if (const auto PMONITOR = window.m_monitor.lock())
                box = {PMONITOR->m_position.x, PMONITOR->m_position.y, PMONITOR->m_size.x, PMONITOR->m_size.y};
        }

        if (box.empty()) {
            box = window.geometricBox(IGeometric::GEOMETRIC_CURRENT);
            if (Render::decorationPositioner()) {
                SBoxExtents extents;
                if (properties & RESERVED_EXTENTS)
                    extents.addExtents(Render::decorationPositioner()->getWindowDecorationReserved(window.m_self));
                if (properties & INPUT_EXTENTS)
                    extents.addExtents(Render::decorationPositioner()->getWindowDecorationExtents(window.m_self, true));
                if (properties & FULL_EXTENTS)
                    extents.addExtents(Render::decorationPositioner()->getWindowDecorationExtents(window.m_self, false));
                box.addExtents(extents);
            }
        }

        if (borderGrabArea > 0 && !window.backend().traits().overrideRedirect)
            box.expand(borderGrabArea);

        if (hitboxShrink > 0)
            box.expand(-hitboxShrink);

        return box;
    }

    CBox presentedContentBox(const CWindow& window, const Vector2D& wsOffset, const Vector2D& floatingOffset) {
        CBox box = window.geometricBox(IGeometric::GEOMETRIC_CURRENT);
        if (!(window.m_state & WINDOW_STATE_PINNED))
            box.translate(wsOffset);
        box.translate(floatingOffset);
        return box;
    }

    SFloatingCommittedSizeDecision decideFloatingCommittedSize(const SFloatingCommittedSizeInput& in, eFloatingSizeAnchor settleAnchor) {
        SFloatingCommittedSizeDecision out;
        if (!in.isMapped || in.isHidden || in.isX11)
            return out;

        const bool HAS_VALID_SIZE = in.committedSize.x >= 5.0 && in.committedSize.y >= 5.0;
        if (!HAS_VALID_SIZE || in.hasPendingResize)
            return out;

        out.updateLastCommitted = true;

        const bool CAN_RECONCILE =
            in.isFloating && !in.isFullscreenOrMaximized && !in.isEdgeTiled && !in.sizeChangePending && !in.isBeingDragged;
        if (!CAN_RECONCILE)
            return out;

        const bool HAS_LAST = in.lastCommittedSize.x >= 5.0 && in.lastCommittedSize.y >= 5.0;
        const bool CLIENT_CHANGED_WHILE_IDLE = !in.wasPendingResize && !in.animatingIn && HAS_LAST &&
            (std::abs(in.committedSize.x - in.lastCommittedSize.x) > 1.0 || std::abs(in.committedSize.y - in.lastCommittedSize.y) > 1.0);
        if (CLIENT_CHANGED_WHILE_IDLE) {
            out.shouldApply = true;
            out.anchor      = eFloatingSizeAnchor::CENTER_X_TOP;
            return out;
        }

        // Floating configure sizes are hints; snap the frame to discrete-step clients (e.g. cell-sized terminals) after ack.
        const bool DIFFERS_FROM_GOAL =
            std::abs(in.committedSize.x - in.goalSize.x) > 1.0 || std::abs(in.committedSize.y - in.goalSize.y) > 1.0;
        if (DIFFERS_FROM_GOAL) {
            out.shouldApply = true;
            out.anchor      = settleAnchor;
        }

        return out;
    }

    Vector2D anchoredFloatingPosition(const Vector2D& goalPos, const Vector2D& goalSize, const Vector2D& newSize, eFloatingSizeAnchor anchor) {
        switch (anchor) {
            case eFloatingSizeAnchor::TOP_LEFT: return goalPos;
            case eFloatingSizeAnchor::TOP_RIGHT: return {goalPos.x + (goalSize.x - newSize.x), goalPos.y};
            case eFloatingSizeAnchor::BOTTOM_LEFT: return {goalPos.x, goalPos.y + (goalSize.y - newSize.y)};
            case eFloatingSizeAnchor::BOTTOM_RIGHT: return {goalPos.x + (goalSize.x - newSize.x), goalPos.y + (goalSize.y - newSize.y)};
            case eFloatingSizeAnchor::CENTER_X_TOP: return {goalPos.x + std::round((goalSize.x - newSize.x) / 2.0), goalPos.y};
        }
        return goalPos;
    }
}
