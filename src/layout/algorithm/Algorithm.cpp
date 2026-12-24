#include "Algorithm.hpp"

#include "FloatingAlgorithm.hpp"
#include "TiledAlgorithm.hpp"
#include "../target/WindowTarget.hpp"
#include "../space/Space.hpp"
#include "../../desktop/view/window/Window.hpp"
#include "../../desktop/history/WindowHistoryTracker.hpp"
#include "../../desktop/rule/windowRule/WindowRuleApplicator.hpp"
#include "../../desktop/state/FocusState.hpp"
#include "../../event/EventBus.hpp"
#include "../../fullscreen/FullscreenController.hpp"
#include "../../ipc/s2/S2.hpp"
#include "../../output/Monitor.hpp"
#include "../../workspace/HLWorkspace.hpp"

#include "../../debug/log/Logger.hpp"
#include "../../output/Damage.hpp"

using namespace Layout;

SP<CAlgorithm> CAlgorithm::create(UP<ITiledAlgorithm>&& tiled, UP<IFloatingAlgorithm>&& floating, SP<CSpace> space, bool floatingMode) {
    auto algo                  = SP<CAlgorithm>(new CAlgorithm(std::move(tiled), std::move(floating), space, floatingMode));
    algo->m_self               = algo;
    algo->m_tiled->m_parent    = algo;
    algo->m_floating->m_parent = algo;
    return algo;
}

CAlgorithm::CAlgorithm(UP<ITiledAlgorithm>&& tiled, UP<IFloatingAlgorithm>&& floating, SP<CSpace> space, bool floatingMode) :
    m_tiled(std::move(tiled)), m_floating(std::move(floating)), m_space(space), m_floatingMode(floatingMode) {
    ;
}

bool CAlgorithm::canAdaptToWorkspaceMode(const SP<ITarget>& target, bool targetFloating) {
    if (!target)
        return false;

    const auto WINDOW = target->window();
    if (!WINDOW)
        return true;

    if (!WINDOW->mapped() || (WINDOW->m_state & Desktop::View::WINDOW_STATE_PINNED))
        return false;
    if (Fullscreen::controller()->getFullscreenModes(WINDOW).internal == Fullscreen::FSMODE_FULLSCREEN)
        return false;
    if (WINDOW->backend().traits().overrideRedirect || WINDOW->backend().parent() || WINDOW->suggestsFloat())
        return false;
    if (WINDOW->m_ruleApplicator && WINDOW->m_ruleApplicator->static_.floating.has_value() && *WINDOW->m_ruleApplicator->static_.floating != targetFloating)
        return false;

    return true;
}

bool CAlgorithm::isFloatingMode() const {
    return m_floatingMode;
}

const std::optional<std::string>& CAlgorithm::lastTiledLayout() const {
    return m_lastTiledLayout;
}

void CAlgorithm::setLastTiledLayout(std::string name) {
    m_lastTiledLayout = std::move(name);
}

void CAlgorithm::setFloatingMode(bool floating) {
    if (m_floatingMode == floating)
        return;

    m_floatingMode = floating;

    const auto               FOCUSED_WINDOW = Desktop::focusState()->window();
    const auto               FOCUSED_TARGET = FOCUSED_WINDOW ? FOCUSED_WINDOW->layoutTarget() : nullptr;

    std::vector<SP<ITarget>> toTransition;
    if (floating) {
        toTransition.reserve(m_tiledTargets.size() + m_minimizedTiledTargets.size());
        for (const auto& t : m_tiledTargets)
            if (const auto TARGET = t.lock())
                toTransition.emplace_back(TARGET);
        for (const auto& t : m_minimizedTiledTargets)
            if (const auto TARGET = t.lock())
                toTransition.emplace_back(TARGET);
    } else {
        toTransition.reserve(m_floatingTargets.size());
        for (const auto& t : m_floatingTargets)
            if (const auto TARGET = t.lock())
                toTransition.emplace_back(TARGET);
    }

    for (const auto& target : toTransition) {
        if (!canAdaptToWorkspaceMode(target, floating))
            continue;

        const auto WINDOW = target->window();
        if (WINDOW && !WINDOW->isMinimized())
            WINDOW->setHidden(false);

        if (WINDOW && Fullscreen::controller()->getFullscreenModes(WINDOW).internal == Fullscreen::FSMODE_MAXIMIZED)
            Fullscreen::controller()->setFullscreenMode(WINDOW, Fullscreen::FSMODE_NONE, Fullscreen::FSMODE_NONE);

        if (target->floating() == floating)
            continue;

        target->setWasTiling(true);
        setFloating(target, floating);
        target->setWasTiling(false);

        if (WINDOW) {
            IPC::Socket2::sock()->postEvent({
                .event = "changefloatingmode",
                .data  = std::format("{:x},{}", rc<uintptr_t>(WINDOW.get()), sc<int>(target->floating())),
            });
            Event::bus()->m_events.window.floating.emit(WINDOW);
        }
    }

    if (const auto SPACE = m_space.lock()) {
        if (const auto WS = SPACE->workspace())
            WS->updateWindows();
        SPACE->recalculate();
    }

    if (FOCUSED_TARGET && FOCUSED_TARGET->space() == m_space.lock() && FOCUSED_WINDOW && !FOCUSED_WINDOW->isMinimized())
        Desktop::focusState()->fullWindowFocus(FOCUSED_WINDOW, Desktop::eFocusReason::FOCUS_REASON_DESKTOP_STATE_CHANGE);
}

static bool isTargetMinimized(const SP<ITarget>& target) {
    return target && target->window() && target->window()->isMinimized();
}

void CAlgorithm::addTarget(SP<ITarget> target) {
    const bool SHOULD_FLOAT = target->floating();

    if (SHOULD_FLOAT) {
        m_floatingTargets.emplace_back(target);
        m_floating->newTarget(target);
    } else if (isTargetMinimized(target)) {
        m_minimizedTiledTargets.emplace_back(target);
    } else {
        m_tiledTargets.emplace_back(target);
        m_tiled->newTarget(target);
    }
}

void CAlgorithm::removeTarget(SP<ITarget> target) {
    const bool IS_FLOATING = std::ranges::contains(m_floatingTargets, target);

    if (IS_FLOATING) {
        std::erase(m_floatingTargets, target);
        m_floating->removeTarget(target);
        return;
    }

    if (std::ranges::contains(m_minimizedTiledTargets, target)) {
        std::erase(m_minimizedTiledTargets, target);
        return;
    }

    const bool IS_TILED = std::ranges::contains(m_tiledTargets, target);

    if (IS_TILED) {
        std::erase(m_tiledTargets, target);
        m_tiled->removeTarget(target);
        return;
    }

    LOG(Log::ERR, "BUG THIS: CAlgorithm::removeTarget, but not found");
}

void CAlgorithm::moveTarget(SP<ITarget> target, std::optional<Vector2D> focalPoint, bool reposition) {
    const bool SHOULD_FLOAT = target->floating();

    if (SHOULD_FLOAT) {
        m_floatingTargets.emplace_back(target);
        if (reposition)
            m_floating->newTarget(target);
        else
            m_floating->movedTarget(target, focalPoint);
    } else if (isTargetMinimized(target)) {
        m_minimizedTiledTargets.emplace_back(target);
    } else {
        m_tiledTargets.emplace_back(target);
        if (reposition)
            m_tiled->newTarget(target);
        else
            m_tiled->movedTarget(target, focalPoint);
    }
}

SP<CSpace> CAlgorithm::space() const {
    return m_space.lock();
}

void CAlgorithm::setFloating(SP<ITarget> target, bool floating, bool reposition) {
    removeTarget(target);

    Monitor::Damage::window(target->window());

    target->setFloating(floating);

    moveTarget(target, std::nullopt, reposition);

    Monitor::Damage::window(target->window());
}

void CAlgorithm::setTargetMinimized(SP<ITarget> target, bool minimized) {
    if (!target || target->floating())
        return;

    auto& from = minimized ? m_tiledTargets : m_minimizedTiledTargets;
    auto& to   = minimized ? m_minimizedTiledTargets : m_tiledTargets;

    if (!std::ranges::contains(from, target))
        return;

    std::erase(from, target);
    to.emplace_back(target);

    if (minimized)
        m_tiled->removeTarget(target);
    else
        m_tiled->newTarget(target);
}

bool CAlgorithm::hasMinimizedTarget(SP<ITarget> target) const {
    return std::ranges::contains(m_minimizedTiledTargets, target);
}

size_t CAlgorithm::tiledTargets() const {
    return m_tiledTargets.size();
}

size_t CAlgorithm::floatingTargets() const {
    return m_floatingTargets.size();
}

void CAlgorithm::recalculate(eRecalculateReason reason) {
    m_tiled->recalculate(reason);
    m_floating->recalculate(reason);
}

void CAlgorithm::recenter(SP<ITarget> t) {
    if (t->floating())
        m_floating->recenter(t);
}

Config::ErrorResult CAlgorithm::layoutMsg(const std::string_view& sv) {
    if (const auto ret = m_floating->layoutMsg(sv); !ret)
        return ret;
    return m_tiled->layoutMsg(sv);
}

std::optional<Vector2D> CAlgorithm::predictSizeForNewTiledTarget() {
    return m_tiled->predictSizeForNewTarget();
}

void CAlgorithm::resizeTarget(const Vector2D& Δ, SP<ITarget> target, eRectCorner corner) {
    if (target->floating())
        m_floating->resizeTarget(Δ, target, corner);
    else
        m_tiled->resizeTarget(Δ, target, corner);
}

void CAlgorithm::moveTarget(const Vector2D& Δ, SP<ITarget> target) {
    if (target->floating())
        m_floating->moveTarget(Δ, target);
}

void CAlgorithm::swapTargets(SP<ITarget> a, SP<ITarget> b) {
    const bool MINIMIZED = std::ranges::contains(m_minimizedTiledTargets, a) || std::ranges::contains(m_minimizedTiledTargets, b);

    auto       swapFirst = [&a, &b](std::vector<WP<ITarget>>& targets) -> bool {
        auto ia = std::ranges::find(targets, a);
        auto ib = std::ranges::find(targets, b);

        if (ia != std::ranges::end(targets) && ib != std::ranges::end(targets)) {
            std::iter_swap(ia, ib);
            return true;
        } else if (ia != std::ranges::end(targets))
            *ia = b;
        else if (ib != std::ranges::end(targets))
            *ib = a;

        return false;
    };

    swapFirst(m_tiledTargets) || swapFirst(m_floatingTargets) || swapFirst(m_minimizedTiledTargets);

    if (MINIMIZED)
        return;

    const WP<IModeAlgorithm> algA = a->floating() ? WP<IModeAlgorithm>(m_floating) : WP<IModeAlgorithm>(m_tiled);
    const WP<IModeAlgorithm> algB = b->floating() ? WP<IModeAlgorithm>(m_floating) : WP<IModeAlgorithm>(m_tiled);

    algA->swapTargets(a, b);
    if (algA != algB)
        algB->swapTargets(b, a);
}

void CAlgorithm::moveTargetInDirection(SP<ITarget> t, Math::eDirection dir, bool silent) {
    if (t->floating())
        m_floating->moveTargetInDirection(t, dir, silent);
    else
        m_tiled->moveTargetInDirection(t, dir, silent);
}

void CAlgorithm::updateFloatingAlgo(UP<IFloatingAlgorithm>&& algo) {
    algo->m_parent = m_self;

    const auto FOCUSED_WINDOW = Desktop::focusState()->window();
    const auto FOCUSED_TARGET = FOCUSED_WINDOW ? FOCUSED_WINDOW->layoutTarget() : nullptr;

    for (const auto& t : m_floatingTargets) {
        const auto TARGET = t.lock();
        if (!TARGET)
            continue;

        // Unhide windows when switching layouts to prevent them from being permanently lost
        const auto WINDOW = TARGET->window();
        if (WINDOW)
            WINDOW->setHidden(false);

        m_floating->removeTarget(TARGET);
        algo->newTarget(TARGET);
    }

    if (FOCUSED_TARGET && FOCUSED_TARGET->space() == m_space && FOCUSED_TARGET->floating())
        Desktop::focusState()->fullWindowFocus(FOCUSED_WINDOW, Desktop::eFocusReason::FOCUS_REASON_DESKTOP_STATE_CHANGE);

    m_floating = std::move(algo);
}

void CAlgorithm::updateTiledAlgo(UP<ITiledAlgorithm>&& algo) {
    algo->m_parent = m_self;

    const auto FOCUSED_WINDOW = Desktop::focusState()->window();
    const auto FOCUSED_TARGET = FOCUSED_WINDOW ? FOCUSED_WINDOW->layoutTarget() : nullptr;

    for (const auto& t : m_tiledTargets) {
        const auto TARGET = t.lock();
        if (!TARGET)
            continue;

        // Unhide windows when switching layouts to prevent them from being permanently lost
        // This is a safeguard for layouts (including third-party plugins) that use setHidden
        const auto WINDOW = TARGET->window();
        if (WINDOW)
            WINDOW->setHidden(false);

        m_tiled->removeTarget(TARGET);
        algo->newTarget(TARGET);
    }

    if (FOCUSED_TARGET && FOCUSED_TARGET->space() == m_space && !FOCUSED_TARGET->floating())
        Desktop::focusState()->fullWindowFocus(FOCUSED_WINDOW, Desktop::eFocusReason::FOCUS_REASON_DESKTOP_STATE_CHANGE);

    m_tiled = std::move(algo);
}

const UP<ITiledAlgorithm>& CAlgorithm::tiledAlgo() const {
    return m_tiled;
}

const UP<IFloatingAlgorithm>& CAlgorithm::floatingAlgo() const {
    return m_floating;
}

SP<ITarget> CAlgorithm::getNextCandidate(SP<ITarget> old) {
    static auto FOCUSONCLOSE = CConfigValue<Config::INTEGER>("input:focus_on_close");

    if (old->floating() || *FOCUSONCLOSE == 2) {
        // use window history to determine best target
        for (const auto& w : Desktop::History::windowTracker()->fullHistory() | std::views::reverse) {
            if (!w || (old && w == old->window()) || !w->mapped() || w->isHidden() || !w->acceptsInput() || w->isMinimized())
                continue;

            if (!w->m_workspace || w->m_workspace->space() != m_space || !w->layoutTarget() || !w->layoutTarget()->space())
                continue;

            return w->layoutTarget();
        }

        // no history, fall back
    } else {
        // ask the layout
        const auto CANDIDATE = m_tiled->getNextCandidate(old);
        if (CANDIDATE && !isTargetMinimized(CANDIDATE))
            return CANDIDATE;

        // no candidate, fall back
    }

    // fallback: try to focus anything
    auto firstUnminimized = [](const std::vector<WP<ITarget>>& targets) -> SP<ITarget> {
        for (const auto& t : targets | std::views::reverse) {
            if (const auto TARGET = t.lock(); TARGET && !isTargetMinimized(TARGET))
                return TARGET;
        }
        return nullptr;
    };

    if (old->floating()) {
        if (const auto TARGET = firstUnminimized(m_floatingTargets))
            return TARGET;
        if (const auto TARGET = firstUnminimized(m_tiledTargets))
            return TARGET;
    } else {
        if (const auto TARGET = firstUnminimized(m_tiledTargets))
            return TARGET;
        if (const auto TARGET = firstUnminimized(m_floatingTargets))
            return TARGET;
    }

    // god damn it, maybe empty?
    return nullptr;
}

void CAlgorithm::setTargetGeom(const CBox& box, SP<ITarget> target) {
    if (!target->floating() || !std::ranges::contains(m_floatingTargets, target))
        return;

    m_floating->setTargetGeom(box, target);
}
