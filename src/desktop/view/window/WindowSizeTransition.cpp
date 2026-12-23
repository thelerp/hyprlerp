#include <algorithm>
#include <chrono>
#include <cmath>
#include <utility>

#include "Window.hpp"
#include "WindowPresentation.hpp"
#include "../../state/FadingOutState.hpp"
#include "../../state/WindowFadeout.hpp"
#include "../../../config/ConfigValue.hpp"
#include "../../../config/shared/animation/AnimationTree.hpp"
#include "../../../layout/LayoutManager.hpp"
#include "../../../eventLoop/EventLoopManager.hpp"
#include "../../../eventLoop/EventLoopTimer.hpp"
#include "../../../protocols/core/Compositor.hpp"
#include "../../../render/Framebuffer.hpp"
#include "../../../render/Renderer.hpp"
#include "../../../render/scene/SceneSelection.hpp"

#include <hyprutils/utils/ScopeGuard.hpp>

using namespace Desktop;
using namespace Desktop::View;

bool CWindow::canAnimateSizeChange() const {
    if (!m_isMapped || isHidden() || m_unmapping || m_monitor.expired())
        return false;

    if (m_backend->traits().overrideRedirect || m_presentation->animatingIn())
        return false;

    static auto PANIMENABLED = CConfigValue<Config::INTEGER>("animations:enabled");
    if (!*PANIMENABLED)
        return false;

    if (Config::animationTree()->getAnimationPropertyConfig("windowsMove")->pValues->internalEnabled <= 0 || !m_realPosition->enabled() || !m_realSize->enabled())
        return false;

    if (m_ruleApplicator->noAnim().valueOrDefault() || !Render::renderer()->shouldRenderWindow(m_self.lock()))
        return false;

    const auto DRAGTARGET = Layout::mgr()->dragController()->target();
    return !DRAGTARGET || DRAGTARGET->window() != m_self.lock();
}

std::optional<CWindow::SSizeChangeSnapshot> CWindow::captureSizeChangeSnapshot() {
    if (!canAnimateSizeChange())
        return std::nullopt;

    const CBox OLD_BOX = geometricBox(GEOMETRIC_CURRENT);
    if (OLD_BOX.w < 1 || OLD_BOX.h < 1)
        return std::nullopt;

    m_capturingSizeChangeSnapshot = true;
    const Hyprutils::Utils::CScopeGuard captureGuard([this] { m_capturingSizeChangeSnapshot = false; });
    auto                                snapshot = Render::renderer()->makeSnapshotFB(m_self.lock(), Render::eSceneMode::MONITOR, false);
    if (!snapshot)
        return std::nullopt;

    return SSizeChangeSnapshot{
        .oldBox   = OLD_BOX,
        .snapshot = std::move(snapshot),
    };
}

void CWindow::beginSizeChangeTransition(SSizeChangeSnapshot capture) {
    if (!capture.snapshot || !m_isMapped || m_unmapping || isHidden() || m_monitor.expired())
        return;

    const CBox GOAL_BOX = geometricBox(GEOMETRIC_GOAL);
    if (std::max(std::abs(GOAL_BOX.w - capture.oldBox.w), std::abs(GOAL_BOX.h - capture.oldBox.h)) <= 8.0)
        return;

    if (m_pendingGeometry)
        flushPendingGeometry();

    auto ghost = Desktop::CWindowFadeout::createForSizeChange(m_self.lock(), capture.snapshot, capture.oldBox);
    if (!ghost)
        return;

    if (const auto EXISTING = m_sizeChangeGhost.lock())
        EXISTING->cancel();

    m_sizeChangeOldBox         = capture.oldBox;
    m_sizeChangeOldSurfaceSize = (m_wlSurface && m_wlSurface->resource()) ? m_wlSurface->resource()->m_current.size : Vector2D{};
    m_sizeChangeGhost          = ghost;
    m_sizeChangePending        = true;
    Desktop::fadingOutState()->add(ghost);

    if (m_backend->hasPendingResize()) {
        m_realPosition->setValue(capture.oldBox.pos());
        m_realPosition->disconnectFromActive();
        m_realSize->setValue(capture.oldBox.size());
        m_realSize->disconnectFromActive();

        cancelSizeChangeTimer();
        m_sizeChangeTimer = makeShared<EventLoop::CEventLoopTimer>(
            std::chrono::milliseconds(250),
            [this, self = m_self](SP<EventLoop::CEventLoopTimer>, void*) {
                if (self && m_sizeChangePending)
                    startSizeChangeCrossFade();
            },
            nullptr);
        EventLoop::mgr()->addTimer(m_sizeChangeTimer);
        return;
    }

    startSizeChangeCrossFade();
}

void CWindow::abortSizeChangeAnimation(bool warpPending) {
    const bool WAS_PENDING = m_sizeChangePending;
    m_sizeChangePending    = false;
    cancelSizeChangeTimer();

    if (const auto GHOST = m_sizeChangeGhost.lock())
        GHOST->cancel();
    m_sizeChangeGhost.reset();

    if (WAS_PENDING && warpPending) {
        m_realPosition->warp();
        m_realSize->warp();
        Render::renderer()->damageWindow(m_self.lock());
    }
}

bool CWindow::isSizeChangePending() const {
    return m_sizeChangePending;
}

SP<Desktop::CWindowFadeout> CWindow::sizeChangeGhost() const {
    return m_sizeChangeGhost.lock();
}

bool CWindow::sizeChangeAnimationActive() const {
    const auto GHOST = m_sizeChangeGhost.lock();
    return GHOST && !m_sizeChangePending && !GHOST->done();
}

bool CWindow::shouldStretchSurfaceForSizeChange() const {
    return sizeChangeAnimationActive() || m_sizeChangePending || m_capturingSizeChangeSnapshot;
}

bool CWindow::sizeChangeSurfaceMatchesOld() const {
    if (m_sizeChangeOldSurfaceSize.x < 1.0 || m_sizeChangeOldSurfaceSize.y < 1.0)
        return false;

    const auto SURF = m_wlSurface ? m_wlSurface->resource() : nullptr;
    if (!SURF)
        return false;

    const Vector2D GOAL_SIZE = size(GEOMETRIC_GOAL);
    if (std::abs(GOAL_SIZE.x - m_sizeChangeOldBox.w) <= 1.0 && std::abs(GOAL_SIZE.y - m_sizeChangeOldBox.h) <= 1.0)
        return false;

    return SURF->m_current.size == m_sizeChangeOldSurfaceSize;
}

void CWindow::onSizeChangeResizeSettled() {
    if (!m_sizeChangePending)
        return;

    if (sizeChangeSurfaceMatchesOld())
        return;

    startSizeChangeCrossFade();
}

void CWindow::onSizeChangeCommit() {
    if (!m_sizeChangePending || m_backend->hasPendingResize())
        return;

    if (sizeChangeSurfaceMatchesOld())
        return;

    startSizeChangeCrossFade();
}

void CWindow::startSizeChangeCrossFade() {
    if (!m_sizeChangePending)
        return;

    if (!m_isMapped || m_unmapping || isHidden()) {
        abortSizeChangeAnimation();
        return;
    }

    m_sizeChangePending = false;
    cancelSizeChangeTimer();

    const Vector2D GOAL_POS  = position(GEOMETRIC_GOAL);
    const Vector2D GOAL_SIZE = size(GEOMETRIC_GOAL);

    m_presentation->setAnimationsToMove();
    m_realSize->setConfig(Config::animationTree()->getAnimationPropertyConfig("windowsMove"));

    m_realPosition->setValueAndWarp(m_sizeChangeOldBox.pos());
    *m_realPosition = GOAL_POS;

    m_realSize->setValueAndWarp(m_sizeChangeOldBox.size());
    *m_realSize = GOAL_SIZE;

    if (const auto GHOST = m_sizeChangeGhost.lock())
        GHOST->startSizeChange();

    Render::renderer()->damageWindow(m_self.lock());
}

void CWindow::cancelSizeChangeTimer() {
    if (!m_sizeChangeTimer)
        return;

    m_sizeChangeTimer->cancel();
    EventLoop::mgr()->removeTimer(m_sizeChangeTimer);
    m_sizeChangeTimer.reset();
}
