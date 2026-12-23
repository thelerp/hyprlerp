#include <algorithm>
#include <format>
#include <hyprutils/animation/AnimatedVariable.hpp>

#include "Window.hpp"
#include "WindowEffectsController.hpp"
#include "WindowGroupMembership.hpp"
#include "WindowPresentation.hpp"
#include "../Group.hpp"
#include "../Popup.hpp"
#include "../Subsurface.hpp"
#include "../../state/FadingOutState.hpp"
#include "../../state/FocusState.hpp"
#include "../../state/GlobalWindowController.hpp"
#include "../../state/WindowFadeout.hpp"
#include "../../../animation/WorkspaceAnimationController.hpp"
#include "../../../config/ConfigValue.hpp"
#include "../../../config/shared/animation/AnimationTree.hpp"
#include "../../../event/EventBus.hpp"
#include "../../../ipc/s2/S2.hpp"
#include "../../../layout/LayoutManager.hpp"
#include "../../../layout/algorithm/Algorithm.hpp"
#include "../../../layout/space/Space.hpp"
#include "../../../layout/target/WindowTarget.hpp"
#include "../../../seat/SeatManager.hpp"
#include "../../../fullscreen/FullscreenController.hpp"
#include "../../../input/InputManager.hpp"
#include "../../../output/MonitorWindowTransaction.hpp"
#include "../../../render/Framebuffer.hpp"
#include "../../../render/Renderer.hpp"

using namespace Hyprutils::Animation;
using namespace Desktop;
using namespace Desktop::View;

namespace {
    PHLWINDOW windowForSurface(const SP<CWLSurfaceResource>& surf) {
        if (!surf)
            return nullptr;

        const auto HLSURF = CWLSurface::fromResource(surf);
        const auto VIEW   = HLSURF ? HLSURF->view() : nullptr;
        if (!VIEW)
            return nullptr;

        if (const auto WIN = CWindow::fromView(VIEW))
            return WIN;
        if (const auto SUB = CSubsurface::fromView(VIEW))
            return SUB->windowOwner();
        if (const auto POPUP = CPopup::fromView(VIEW))
            return POPUP->windowOwner();

        return nullptr;
    }

    void resetMinimizeAnimToMove(WP<CBaseAnimatedVariable> pav) {
        if (!pav)
            return;

        CAnimatedVariable<Vector2D>* animvar = dc<CAnimatedVariable<Vector2D>*>(pav.get());
        animvar->setConfig(Config::animationTree()->getAnimationPropertyConfig("windowsMove"));

        if (animvar->m_Context.pWindow) {
            animvar->m_Context.pWindow->presentation().setAnimatingIn(false);

            if (!animvar->m_Context.pWindow->positionAnimation()->isBeingAnimated() && !animvar->m_Context.pWindow->sizeAnimation()->isBeingAnimated())
                animvar->m_Context.pWindow->effects().reset();
        }
    }
}

bool CWindow::isMinimized() const {
    return m_minimized;
}

void CWindow::setMinimizeRectangle(SP<CWLSurfaceResource> surface, const CBox& localBox) {
    if (!surface || localBox.w <= 0 || localBox.h <= 0) {
        m_minimizeRect = {};
        return;
    }

    m_minimizeRect.surface      = surface;
    m_minimizeRect.local        = localBox;
    m_minimizeRect.cachedGlobal = {};

    if (const auto HLSURF = CWLSurface::fromResource(surface)) {
        if (const auto ORIGIN = HLSURF->getSurfaceOriginGlobal())
            m_minimizeRect.cachedGlobal = {*ORIGIN + localBox.pos(), localBox.size()};
    }
}

CBox CWindow::minimizeTargetBox() const {
    CBox resolved;
    if (const auto SURF = m_minimizeRect.surface.lock()) {
        if (const auto HLSURF = CWLSurface::fromResource(SURF)) {
            if (const auto ORIGIN = HLSURF->getSurfaceOriginGlobal())
                m_minimizeRect.cachedGlobal = {*ORIGIN + m_minimizeRect.local.pos(), m_minimizeRect.local.size()};
        }
    }

    if (m_minimizeRect.cachedGlobal.w > 0 && m_minimizeRect.cachedGlobal.h > 0)
        resolved = m_minimizeRect.cachedGlobal;

    const auto PMONITOR = m_monitor.lock();
    if (!resolved.empty()) {
        if (PMONITOR) {
            const auto AREA = PMONITOR->logicalBox();
            if (AREA.w > 0 && AREA.h > 0) {
                resolved.w = std::min(resolved.w, AREA.w);
                resolved.h = std::min(resolved.h, AREA.h);
                resolved.x = std::clamp(resolved.x, AREA.x, AREA.x + AREA.w - resolved.w);
                resolved.y = std::clamp(resolved.y, AREA.y, AREA.y + AREA.h - resolved.h);
            }
        }
        return resolved;
    }

    if (!PMONITOR)
        return {};

    const auto       AREA = PMONITOR->logicalBoxMinusReserved();
    constexpr double W    = 64.0;
    constexpr double H    = 32.0;
    return {AREA.x + ((AREA.w - W) / 2.0), AREA.y + AREA.h - H, W, H};
}

SP<Render::IFramebuffer> CWindow::minimizeSnapshot() const {
    return m_minimizeSnapshot;
}

void CWindow::takeOverMinimizeVisual() {
    m_minimizeVisualTakenOver = true;
}

SP<Desktop::CWindowFadeout> CWindow::minimizeGhost() const {
    return m_minimizeGhost.lock();
}

bool CWindow::canAnimateMinimize() const {
    static auto PANIMATE = CConfigValue<Config::INTEGER>("animations:enabled");
    return *PANIMATE && !m_monitor.expired() && Config::animationTree()->getAnimationPropertyConfig("windowsMinimize")->pValues->internalEnabled > 0 &&
        !m_ruleApplicator->noAnim().valueOrDefault() && Render::renderer()->shouldRenderWindow(m_self.lock());
}

void CWindow::setMinimized(bool minimized) {
    if (minimized == m_minimized || !m_isMapped || !m_workspace)
        return;

    const auto SELF = m_self.lock();
    if (!SELF)
        return;

    const Monitor::CLayoutTransactionScope txScope(m_monitor.lock());
    const auto                             MODAL_CHILDREN = attachedModalChildren();
    const auto                             MODAL_PARENT   = m_backend->traits().modal ? m_backend->parent() : nullptr;

    if (minimized) {
        minimizeWindow(SELF);
        for (const auto& child : MODAL_CHILDREN) {
            if (child && !child->isMinimized())
                child->setMinimized(true);
        }
        if (MODAL_PARENT && MODAL_PARENT != SELF && !MODAL_PARENT->isMinimized())
            MODAL_PARENT->setMinimized(true);
    } else {
        restoreMinimizedWindow(SELF);
        if (MODAL_PARENT && MODAL_PARENT != SELF && MODAL_PARENT->isMinimized())
            MODAL_PARENT->setMinimized(false);
        for (const auto& child : MODAL_CHILDREN) {
            if (child && child->isMinimized())
                child->setMinimized(false);
        }
        if (const auto MODAL = activeModalChild(); MODAL && MODAL != SELF)
            Desktop::focusState()->fullWindowFocus(MODAL, FOCUS_REASON_DESKTOP_STATE_CHANGE);
    }
}

void CWindow::minimizeWindow(const PHLWINDOW& self) {
    const bool CAN_ANIMATE  = canAnimateMinimize();
    float      fadeoutAlpha = 1.F;
    CBox       snapshotBox;
    if (CAN_ANIMATE) {
        snapshotBox        = geometricBox(GEOMETRIC_CURRENT);
        m_minimizeSnapshot = Render::renderer()->makeSnapshotFB(self);
        fadeoutAlpha       = m_presentation->alphaValue(WINDOW_ALPHA_FADE) * m_presentation->alphaValue(WINDOW_ALPHA_FULLSCREEN) * m_presentation->alphaValue(WINDOW_ALPHA_LAYOUT);
    }

    const CBox TARGET_BOX     = minimizeTargetBox();
    m_minimizeVisualTakenOver = false;

    const bool WAS_FULLSCREEN              = Fullscreen::controller()->isFullscreen(self);
    const bool PRESERVE_FLOATING_MAXIMIZED = isFloating() && Fullscreen::controller()->isFullscreen(self, Fullscreen::FSMODE_MAXIMIZED);
    const bool FLOATING_NON_FULLSCREEN     = isFloating() && !WAS_FULLSCREEN && !m_grouping->group();
    if (!PRESERVE_FLOATING_MAXIMIZED && WAS_FULLSCREEN) {
        Fullscreen::controller()->setFullscreenMode(self, Fullscreen::FSMODE_NONE, Fullscreen::FSMODE_NONE);
        m_realPosition->warp();
        m_realSize->warp();
    }
    abortSizeChangeAnimation();

    if (layoutTarget() && layoutTarget() == Layout::mgr()->dragController()->target())
        Layout::mgr()->endDragTarget();

    Render::renderer()->damageWindow(self);

    m_minimized = true;
    m_backend->setMinimized(true);

    const auto ALGO = m_workspace && m_workspace->space() ? m_workspace->space()->algorithm() : nullptr;
    if (const auto GROUP = m_grouping->group()) {
        PHLWINDOW nextGroupSibling;
        for (const auto& wref : GROUP->windows()) {
            const auto W = wref.lock();
            if (W && W != self && !W->isMinimized()) {
                nextGroupSibling = W;
                break;
            }
        }

        if (nextGroupSibling) {
            if (GROUP->current() == self)
                GROUP->setCurrent(nextGroupSibling);
        } else if (ALGO && layoutTarget())
            ALGO->setTargetMinimized(layoutTarget(), true);
    } else if (ALGO && layoutTarget() && layoutTarget()->window() == self)
        ALGO->setTargetMinimized(layoutTarget(), true);

    if (PRESERVE_FLOATING_MAXIMIZED && m_workspace)
        Animation::Workspace::setFullscreenFadeAnimation(
            m_workspace, Fullscreen::controller()->hasFullscreen(m_workspace) ? Animation::Workspace::ANIMATION_TYPE_IN : Animation::Workspace::ANIMATION_TYPE_OUT);

    if (m_workspace) {
        if (FLOATING_NON_FULLSCREEN)
            m_workspace->updateWindowsForFloatingChange();
        else {
            m_workspace->updateWindows();
            m_workspace->updateWindowData();
            if (m_workspace->space())
                m_workspace->space()->recalculate();
            m_workspace->forceReportSizesToWindows();
        }
    }
    if (FLOATING_NON_FULLSCREEN)
        m_presentation->updateDecorations();
    else
        Desktop::globalWindowController()->updateAllWindowsDecorations();

    m_events.hide.emit();

    if (Desktop::focusState()->window() == self) {
        const auto TARGET = layoutTarget();
        PHLWINDOW  candidate;
        if (m_workspace && m_workspace->space()) {
            if (const auto CAND = Layout::mgr()->getNextCandidate(m_workspace->space(), TARGET))
                candidate = CAND->window();
        }

        const auto PMONITOR = m_monitor.lock();
        if (candidate && PMONITOR && PMONITOR->m_activeSpecialWorkspace && candidate->m_workspace != PMONITOR->m_activeSpecialWorkspace)
            candidate = nullptr;

        if (candidate && candidate != self && !candidate->isMinimized()) {
            Desktop::focusState()->fullWindowFocus(candidate, m_target->floating() ? FOCUS_REASON_UNMAP_WINDOW_FLOATING : FOCUS_REASON_UNMAP_WINDOW_TILING);
            Input::mgr()->sendMotionEventsToFocused();
        }

        if (Desktop::focusState()->window() == self) {
            Desktop::focusState()->rawWindowFocus(nullptr, FOCUS_REASON_OTHER);
            Input::mgr()->refocus();
        }
    }

    if (Seat::mgr() && !Seat::mgr()->m_mouse.expired() && windowForSurface(Seat::mgr()->m_state.pointerFocus.lock()) == self) {
        Seat::mgr()->setPointerFocus(nullptr, {});
        Input::mgr()->refocusPointer();
    }

    setSuspended(isHidden());
    Render::renderer()->damageWindow(self);
    Input::mgr()->recheckIdleInhibitorStatus();

    IPC::Socket2::sock()->postEvent({.event = "minimized", .data = std::format("{:x},1", rc<uintptr_t>(this))});
    Event::bus()->m_events.window.minimize.emit(self, true);

    if (!m_isMapped || !m_minimized) {
        m_minimizeSnapshot.reset();
        return;
    }

    auto snapshot = std::move(m_minimizeSnapshot);

    if (const auto GHOST = m_minimizeGhost.lock())
        GHOST->cancel();
    m_minimizeGhost.reset();

    if (m_minimizeVisualTakenOver)
        return;

    if (snapshot) {
        auto ghost      = CWindowFadeout::createForMinimize(self, std::move(snapshot), fadeoutAlpha, snapshotBox, TARGET_BOX);
        m_minimizeGhost = ghost;
        Desktop::fadingOutState()->add(ghost);
    }
}

void CWindow::restoreMinimizedWindow(const PHLWINDOW& self) {
    const CBox TARGET_BOX     = minimizeTargetBox();
    m_minimizeVisualTakenOver = false;

    const bool WAS_FULLSCREEN              = Fullscreen::controller()->isFullscreen(self);
    const bool PRESERVE_FLOATING_MAXIMIZED = isFloating() && Fullscreen::controller()->isFullscreen(self, Fullscreen::FSMODE_MAXIMIZED);
    const bool FLOATING_NON_FULLSCREEN     = isFloating() && !WAS_FULLSCREEN && !m_grouping->group();

    Render::renderer()->damageWindow(self);

    m_minimized = false;
    m_backend->setMinimized(false);

    const auto ALGO = m_workspace && m_workspace->space() ? m_workspace->space()->algorithm() : nullptr;
    if (ALGO && layoutTarget() && (m_grouping->group() || layoutTarget()->window() == self))
        ALGO->setTargetMinimized(layoutTarget(), false);

    if (const auto GROUP = m_grouping->group())
        GROUP->setCurrent(self);

    if (PRESERVE_FLOATING_MAXIMIZED && m_workspace)
        Fullscreen::controller()->syncMinimizedMaximizedRestore(self);

    if (m_workspace) {
        if (FLOATING_NON_FULLSCREEN)
            m_workspace->updateWindowsForFloatingChange();
        else {
            m_workspace->updateWindows();
            m_workspace->updateWindowData();
            if (m_workspace->space())
                m_workspace->space()->recalculate();
            m_workspace->forceReportSizesToWindows();
        }
    }
    m_presentation->refreshValues();
    if (FLOATING_NON_FULLSCREEN)
        m_presentation->updateDecorations();
    else
        Desktop::globalWindowController()->updateAllWindowsDecorations();

    setSuspended(isHidden() || !m_workspace || !m_workspace->visible());
    updateSurfaceScaleTransformDetails(true);
    Render::renderer()->damageWindow(self);
    Input::mgr()->recheckIdleInhibitorStatus();

    IPC::Socket2::sock()->postEvent({.event = "minimized", .data = std::format("{:x},0", rc<uintptr_t>(this))});
    Event::bus()->m_events.window.minimize.emit(self, false);

    if (!m_isMapped || m_minimized)
        return;

    const bool     ANIM_ELIGIBLE = canAnimateMinimize();
    const Vector2D GOAL_POS      = m_realPosition->goal();
    const Vector2D GOAL_SIZE     = m_realSize->goal();

    if (m_minimizeVisualTakenOver) {
        if (const auto GHOST = m_minimizeGhost.lock())
            GHOST->cancel();
        m_minimizeGhost.reset();
        m_realPosition->setConfig(Config::animationTree()->getAnimationPropertyConfig("windowsMove"));
        m_realSize->setConfig(Config::animationTree()->getAnimationPropertyConfig("windowsMove"));
        m_presentation->alpha(WINDOW_ALPHA_FADE)->setConfig(Config::animationTree()->getAnimationPropertyConfig("fadeIn"));
        m_realPosition->warp();
        m_realSize->warp();
        m_presentation->alpha(WINDOW_ALPHA_FADE)->setValueAndWarp(1.F);
        m_presentation->setAnimatingIn(false);
        return;
    }

    Vector2D startPos   = TARGET_BOX.pos();
    Vector2D startSize  = TARGET_BOX.size();
    float    startAlpha = 0.F;

    if (const auto GHOST = m_minimizeGhost.lock()) {
        if (!GHOST->done()) {
            startPos   = GHOST->position(GEOMETRIC_CURRENT);
            startSize  = GHOST->size(GEOMETRIC_CURRENT);
            startAlpha = GHOST->alpha();
        }
        GHOST->cancel();
    }
    m_minimizeGhost.reset();

    if (!ANIM_ELIGIBLE) {
        m_realPosition->setConfig(Config::animationTree()->getAnimationPropertyConfig("windowsMove"));
        m_realSize->setConfig(Config::animationTree()->getAnimationPropertyConfig("windowsMove"));
        m_presentation->alpha(WINDOW_ALPHA_FADE)->setConfig(Config::animationTree()->getAnimationPropertyConfig("fadeIn"));
        m_realPosition->warp();
        m_realSize->warp();
        m_presentation->alpha(WINDOW_ALPHA_FADE)->setValueAndWarp(1.F);
        m_presentation->setAnimatingIn(false);
        Render::renderer()->damageWindow(self);
        return;
    }

    const auto MINIMIZE_CFG = Config::animationTree()->getAnimationPropertyConfig("windowsMinimize");
    m_realPosition->setConfig(MINIMIZE_CFG);
    m_realSize->setConfig(MINIMIZE_CFG);
    m_presentation->alpha(WINDOW_ALPHA_FADE)->setConfig(MINIMIZE_CFG);

    m_realPosition->setValueAndWarp(startPos);
    m_realSize->setValueAndWarp(startSize);
    m_presentation->alpha(WINDOW_ALPHA_FADE)->setValueAndWarp(startAlpha);

    m_presentation->setAnimatingIn(true);
    *m_realPosition                           = GOAL_POS;
    *m_realSize                               = GOAL_SIZE;
    *m_presentation->alpha(WINDOW_ALPHA_FADE) = 1.F;

    if (m_realPosition->isBeingAnimated())
        m_realPosition->setCallbackOnEnd(resetMinimizeAnimToMove);
    else {
        m_realPosition->setConfig(Config::animationTree()->getAnimationPropertyConfig("windowsMove"));
        m_presentation->setAnimatingIn(false);
    }

    if (m_realSize->isBeingAnimated())
        m_realSize->setCallbackOnEnd(resetMinimizeAnimToMove);
    else
        m_realSize->setConfig(Config::animationTree()->getAnimationPropertyConfig("windowsMove"));

    if (m_presentation->alpha(WINDOW_ALPHA_FADE)->isBeingAnimated()) {
        m_presentation->alpha(WINDOW_ALPHA_FADE)->setCallbackOnEnd([](WP<CBaseAnimatedVariable> pav) {
            if (!pav)
                return;

            dc<CAnimatedVariable<float>*>(pav.get())->setConfig(Config::animationTree()->getAnimationPropertyConfig("fadeIn"));
        });
    } else
        m_presentation->alpha(WINDOW_ALPHA_FADE)->setConfig(Config::animationTree()->getAnimationPropertyConfig("fadeIn"));
}
