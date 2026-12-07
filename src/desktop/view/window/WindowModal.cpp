#include <algorithm>
#include <ranges>
#include <vector>

#include "Window.hpp"
#include "../../state/ViewState.hpp"

using namespace Desktop;
using namespace Desktop::View;

std::vector<PHLWINDOW> CWindow::attachedModalChildren() const {
    std::vector<PHLWINDOW> result;
    const auto             SELF = m_self.lock();
    if (!SELF || !Desktop::viewState())
        return result;

    for (const auto& w : Desktop::viewState()->windows()) {
        if (!w || w == SELF || !w->mapped())
            continue;
        if (w->backend().traits().modal && w->backend().parent() == SELF)
            result.emplace_back(w);
    }

    return result;
}

PHLWINDOW CWindow::activeModalChild() const {
    if (!Desktop::viewState())
        return nullptr;

    PHLWINDOW              current = m_self.lock();
    PHLWINDOW              found;
    std::vector<PHLWINDOW> visited;

    for (int depth = 0; depth < 16 && current; ++depth) {
        visited.emplace_back(current);
        PHLWINDOW next;
        for (const auto& w : Desktop::viewState()->windows() | std::views::reverse) {
            if (!w || w == current || !w->mapped() || w->isHidden() || w->isMinimized() || !w->acceptsInput())
                continue;
            if (!w->backend().traits().modal || w->backend().parent() != current)
                continue;
            if (std::ranges::contains(visited, w))
                continue;
            next = w;
            break;
        }
        if (!next)
            break;
        found   = next;
        current = next;
    }

    return found;
}
