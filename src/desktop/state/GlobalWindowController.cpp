#include "GlobalWindowController.hpp"

#include "WindowState.hpp"
#include "../view/window/Window.hpp"
#include "../view/window/WindowGroupMembership.hpp"
#include "../view/window/WindowPresentation.hpp"
#include "../view/Group.hpp"
#include "../../output/Monitor.hpp"
#include "../../layout/LayoutManager.hpp"
#include "../../layout/target/Target.hpp"
#include "../../fullscreen/FullscreenController.hpp"

using namespace Desktop;

UP<CGlobalWindowController>& Desktop::globalWindowController() {
    static UP<CGlobalWindowController> p;
    return p;
}

void CGlobalWindowController::updateAllWindowsDecorations() const {
    for (auto const& w : Desktop::windowState()->windows()) {
        if (!w->mapped())
            continue;

        w->presentation().refreshValues();
    }
}

void CGlobalWindowController::updateSuspendedStates() const {
    for (auto const& w : Desktop::windowState()->windows()) {
        w->updateSuspended();
    }
}

void CGlobalWindowController::moveWindowToWorkspace(PHLWINDOW pWindow, PHLWORKSPACE pWorkspace) const {
    if (!pWindow || !pWorkspace)
        return;

    if ((pWindow->m_state & Desktop::View::WINDOW_STATE_PINNED) && pWorkspace->type() == Workspace::eWorkspaceType::SPECIAL)
        return;

    if (pWindow->m_workspace == pWorkspace)
        return;

    const bool FULLSCREEN     = Fullscreen::controller()->isFullscreen(pWindow);
    const auto FULLSCREENMODE = Fullscreen::controller()->getFullscreenModes(pWindow).internal;
    const auto CLIENT_FSMODE  = Fullscreen::controller()->getFullscreenModes(pWindow).client;
    const auto LAYOUT_AWARE   = FULLSCREEN ? Fullscreen::controller()->layoutManagedFS(pWindow) : false;
    const bool WASVISIBLE     = pWindow->m_workspace && pWindow->m_workspace->visible();
    const auto OLD_MONITOR    = pWindow->m_monitor.lock();

    if (FULLSCREEN)
        Fullscreen::controller()->setFullscreenMode(pWindow, Fullscreen::FSMODE_NONE, std::nullopt, std::nullopt, Fullscreen::FULLSCREEN_MUTATION_TRANSFER);

    const PHLWINDOW pFirstWindowOnWorkspace   = pWorkspace->getFirstWindow();
    const int       visibleWindowsOnWorkspace = pWorkspace->getWindowCount(true, std::nullopt, true);
    const auto      POSTOMON                  = pWindow->position(Desktop::View::IGeometric::GEOMETRIC_GOAL) - (pWindow->m_monitor ? pWindow->m_monitor->m_position : Vector2D{});
    const auto      PWORKSPACEMONITOR         = pWorkspace->m_monitor.lock();

    pWindow->moveToWorkspace(pWorkspace);
    pWindow->m_monitor = pWorkspace->m_monitor;

    static auto PGROUPONMOVETOWORKSPACE = CConfigValue<Config::BOOL>("group:group_on_movetoworkspace");
    if (*PGROUPONMOVETOWORKSPACE && visibleWindowsOnWorkspace == 1 && pFirstWindowOnWorkspace && pFirstWindowOnWorkspace != pWindow &&
        pFirstWindowOnWorkspace->grouping().group() && pWindow->grouping().canBeGroupedInto(pFirstWindowOnWorkspace->grouping().group())) {
        pFirstWindowOnWorkspace->grouping().group()->add(pWindow);
    } else {
        if (pWindow->isFloating())
            pWindow->layoutTarget()->setPositionGlobal(CBox{POSTOMON + PWORKSPACEMONITOR->m_position, pWindow->layoutTarget()->position().size()});
    }

    pWindow->updateToplevel();
    pWindow->m_ruleApplicator->propertiesChanged(Desktop::Rule::RULE_PROP_ON_WORKSPACE);
    pWindow->presentation().uncacheDecorations();

    if (pWindow->grouping().group())
        pWindow->grouping().group()->updateWorkspace(pWorkspace);

    Layout::mgr()->newTarget(pWindow->layoutTarget(), pWorkspace->space());

    if (FULLSCREEN) {
        Fullscreen::controller()->setFullscreenMode(pWindow, FULLSCREENMODE, CLIENT_FSMODE, LAYOUT_AWARE, Fullscreen::FULLSCREEN_MUTATION_TRANSFER);
        if (OLD_MONITOR && OLD_MONITOR == PWORKSPACEMONITOR)
            pWindow->finishAnimation();
    }

    const bool FLOATING_NON_FULLSCREEN = pWindow->isFloating() && !FULLSCREEN && !pWindow->grouping().group();
    if (FLOATING_NON_FULLSCREEN) {
        pWorkspace->updateWindowsForFloatingChange();
        if (pWindow->m_workspace && pWindow->m_workspace != pWorkspace)
            pWindow->m_workspace->updateWindowsForFloatingChange();
    } else {
        pWorkspace->updateWindows();
        if (pWindow->m_workspace && pWindow->m_workspace != pWorkspace)
            pWindow->m_workspace->updateWindows();
    }
    updateSuspendedStates();

    if (!WASVISIBLE && pWindow->m_workspace && pWindow->m_workspace->visible()) {
        pWindow->presentation().alpha(View::WINDOW_ALPHA_MOVE_FROM_WORKSPACE)->setValueAndWarp(0.F);
        *pWindow->presentation().alpha(View::WINDOW_ALPHA_MOVE_FROM_WORKSPACE) = 1.F;
    }

    if (pWindow->backend().traits().modal) {
        if (const auto PARENT = pWindow->backend().parent(); PARENT && PARENT != pWindow && PARENT->m_workspace != pWorkspace)
            moveWindowToWorkspace(PARENT, pWorkspace);
    }

    for (const auto& child : pWindow->attachedModalChildren()) {
        if (child && child->m_workspace != pWorkspace)
            moveWindowToWorkspace(child, pWorkspace);
    }
}
