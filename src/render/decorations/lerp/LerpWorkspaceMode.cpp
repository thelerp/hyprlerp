#include "LerpWorkspaceMode.hpp"

#include "LerpStateFile.hpp"
#include "LerpWindowMath.hpp"

#include "../../../config/shared/actions/ConfigActions.hpp"
#include "../../../desktop/state/FocusState.hpp"
#include "../../../desktop/state/WindowState.hpp"
#include "../../../desktop/view/window/Window.hpp"
#include "../../../layout/target/WindowTarget.hpp"
#include "../../../managers/eventLoop/EventLoopManager.hpp"
#include "../../../managers/fullscreen/FullscreenController.hpp"
#include "../../../output/Monitor.hpp"
#include "../../../workspace/HLWorkspace.hpp"

#include <fstream>
#include <iomanip>
#include <unordered_map>
#include <utility>
#include <vector>

namespace {
    using namespace LerpDecor;

    std::unordered_map<std::string, bool>                 g_modes;
    std::vector<std::pair<PHLWINDOWREF, PHLWORKSPACEREF>> g_pendingMoves;
    SP<CEventLoopTimer>                                   g_moveTimer;

    bool normalWorkspace(PHLWORKSPACE workspace) {
        return workspace && workspace->type() == Workspace::eWorkspaceType::NORMAL;
    }

    std::string wsKey(PHLWORKSPACE workspace) {
        return normalWorkspace(workspace) ? workspace->addressableName() : std::string{};
    }

    void load() {
        g_modes.clear();
        std::ifstream input(StateFile::path("workspace-modes"));
        for (std::string line; std::getline(input, line);)
            if (const auto mode = WindowMath::parseWorkspaceMode(line))
                g_modes[mode->workspace] = mode->floating;
    }

    void save() {
        StateFile::saveAtomic(StateFile::path("workspace-modes"), [](std::ostream& output) {
            for (const auto& [workspace, floating] : g_modes)
                output << floating << ' ' << std::quoted(workspace) << '\n';
        });
    }

    bool eligible(PHLWINDOW window, PHLWORKSPACE workspace) {
        if (!window || !window->mapped() || window->isHidden() || window->m_workspace != workspace || (window->m_state & Desktop::View::WINDOW_STATE_PINNED))
            return false;
        if (Fullscreen::controller()->getFullscreenModes(window).internal == Fullscreen::FSMODE_FULLSCREEN)
            return false;
        return !window->backend().traits().overrideRedirect && !window->backend().parent() && !window->suggestsFloat();
    }

    void setFloating(PHLWINDOW window, bool floating) {
        if (!eligible(window, window ? window->m_workspace : nullptr))
            return;
        if (Fullscreen::controller()->getFullscreenModes(window).internal == Fullscreen::FSMODE_MAXIMIZED)
            return;
        if (window->isFloating() == floating)
            return;
        (void)Config::Actions::floatWindow(floating ? Config::Actions::TOGGLE_ACTION_ENABLE : Config::Actions::TOGGLE_ACTION_DISABLE, window);
    }

    void applyWorkspace(PHLWORKSPACE workspace, bool floating) {
        if (!normalWorkspace(workspace))
            return;
        const auto windows = Desktop::windowState()->windows();
        for (const auto& window : windows) {
            if (!eligible(window, workspace))
                continue;
            if (Fullscreen::controller()->getFullscreenModes(window).internal == Fullscreen::FSMODE_MAXIMIZED)
                Fullscreen::controller()->setFullscreenMode(window, Fullscreen::FSMODE_NONE, Fullscreen::FSMODE_NONE);
            setFloating(window, floating);
        }
    }

    void applyWindow(PHLWINDOW window, PHLWORKSPACE workspace) {
        if (!normalWorkspace(workspace) || !eligible(window, workspace))
            return;
        const auto it = g_modes.find(wsKey(workspace));
        if (it != g_modes.end())
            setFloating(window, it->second);
    }

    bool anyFloating(PHLWORKSPACE workspace) {
        for (const auto& window : Desktop::windowState()->windows()) {
            if (!eligible(window, workspace))
                continue;
            if (window->isFloating())
                return true;
            if (Fullscreen::controller()->getFullscreenModes(window).internal == Fullscreen::FSMODE_MAXIMIZED && window->windowTarget()->floating())
                return true;
        }
        return false;
    }
}

namespace LerpDecor::WorkspaceMode {
    void init() {
        load();
        g_moveTimer = makeShared<CEventLoopTimer>(
            std::nullopt,
            [](SP<CEventLoopTimer>, void*) {
                for (const auto& [windowRef, workspaceRef] : std::exchange(g_pendingMoves, {})) {
                    const auto window    = windowRef.lock();
                    const auto workspace = workspaceRef.lock();
                    if (window && window->m_workspace == workspace)
                        applyWindow(window, workspace);
                }
            },
            nullptr);
        if (g_pEventLoopManager)
            g_pEventLoopManager->addTimer(g_moveTimer);
    }

    void exit() {
        if (g_moveTimer && g_pEventLoopManager)
            g_pEventLoopManager->removeTimer(g_moveTimer);
        g_moveTimer.reset();
        g_pendingMoves.clear();
        g_modes.clear();
    }

    std::optional<bool> mode(PHLWORKSPACE workspace) {
        const auto name = wsKey(workspace);
        if (name.empty())
            return std::nullopt;
        const auto it = g_modes.find(name);
        return it == g_modes.end() ? std::nullopt : std::make_optional(it->second);
    }

    void toggle() {
        const auto monitor   = Desktop::focusState()->monitor();
        const auto workspace = monitor ? monitor->m_activeWorkspace : nullptr;
        if (!normalWorkspace(workspace))
            return;

        const bool target         = !anyFloating(workspace);
        g_modes[wsKey(workspace)] = target;
        save();
        applyWorkspace(workspace, target);
    }

    void applyAll() {
        for (const auto& window : Desktop::windowState()->windows())
            if (window && window->m_workspace)
                applyWindow(window, window->m_workspace);
    }

    void onOpen(PHLWINDOW window) {
        if (window)
            applyWindow(window, window->m_workspace);
    }

    void onMove(PHLWINDOW window, PHLWORKSPACE workspace) {
        if (!window || !workspace || !g_moveTimer)
            return;
        g_pendingMoves.emplace_back(window, workspace);
        g_moveTimer->updateTimeout(std::chrono::milliseconds(0));
    }

    void onFullscreen(PHLWINDOW window) {
        if (!window || !window->m_workspace || !g_moveTimer || Fullscreen::controller()->getFullscreenModes(window).internal != Fullscreen::FSMODE_NONE)
            return;
        g_pendingMoves.emplace_back(window, window->m_workspace);
        g_moveTimer->updateTimeout(std::chrono::milliseconds(0));
    }
}
