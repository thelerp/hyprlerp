#include "SessionLockManager.hpp"
#include "../Compositor.hpp"
#include "../config/ConfigValue.hpp"
#include "../protocols/FractionalScale.hpp"
#include "../protocols/SessionLock.hpp"
#include "../render/Renderer.hpp"
#include "../desktop/state/FocusState.hpp"
#include "../desktop/view/SessionLock.hpp"
#include "../managers/SeatManager.hpp"
#include "../managers/input/InputManager.hpp"
#include "../managers/eventLoop/EventLoopManager.hpp"
#include "../state/MonitorState.hpp"
#include <algorithm>
#include <format>
#include <ranges>

SSessionLockSurface::SSessionLockSurface(SP<CSessionLockSurface> surface_) : surface(surface_) {
    pWlrSurface = surface->surface();

    listeners.map = surface_->m_events.map.listen([this] {
        mapped = true;

        g_pInputManager->simulateMouseMovement();

        const auto PMONITOR = State::monitorState()->query().id(iMonitorID).run();

        if (PMONITOR)
            g_pHyprRenderer->damageMonitor(PMONITOR);
    });

    listeners.destroy = surface_->m_events.destroy.listen([this] {
        if (pWlrSurface == Desktop::focusState()->surface())
            Desktop::focusState()->surface().reset();

        g_pSessionLockManager->removeSessionLockSurface(this);
    });

    listeners.commit = surface_->m_events.commit.listen([this] {
        const auto PMONITOR = State::monitorState()->query().id(iMonitorID).run();

        if (mapped && !Desktop::focusState()->surface())
            g_pInputManager->simulateMouseMovement();

        if (PMONITOR)
            g_pHyprRenderer->damageMonitor(PMONITOR);
    });
}

CSessionLockManager::CSessionLockManager() {
    wl_list_init(&m_authorizedClientDestroyListener.listener.link);
    m_authorizedClientDestroyListener.parent = this;

    m_listeners.newLock = PROTO::sessionLock->m_events.newLock.listen([this](const auto& lock) { this->onNewSessionLock(lock); });
}

CSessionLockManager::~CSessionLockManager() {
    m_suppressAuthorizedDisconnect = true;
    removeSendLockedTimer();
    resetManagedLockState(true);
}

void CSessionLockManager::onNewSessionLock(SP<CSessionLock> pLock) {
    static auto PALLOWRELOCK = CConfigValue<Config::BOOL>("misc:allow_session_lock_restore");

    const bool  isManagedAuth      = m_managedLockActive || m_pAuthorizedLockClient != nullptr;
    const bool  isAuthorizedClient = m_pAuthorizedLockClient != nullptr && pLock->client() == m_pAuthorizedLockClient;

    if (isManagedAuth && !isAuthorizedClient) {
        LOG(Log::WARN, "Denying session lock from unauthorized client {:x} while managed lock is active", (uintptr_t)pLock->client());
        pLock->sendDenied();
        return;
    }

    if (m_sessionLock && m_sessionLock->lock && m_sessionLock->lock->good()) {
        LOG(Log::DEBUG, "Denying session lock, an active lock client already holds the lock");
        pLock->sendDenied();
        return;
    }

    if (PROTO::sessionLock->isLocked() && !isAuthorizedClient && !*PALLOWRELOCK && !g_pCompositor->m_startLocked && g_pCompositor->m_startLockedCommand.empty()) {
        LOG(Log::DEBUG, "Cannot re-lock, misc:allow_session_lock_restore is disabled");
        pLock->sendDenied();
        return;
    }

    if (!isAuthorizedClient && m_sessionLock && !clientLocked()) {
        // Not allowing to relock in case the old lock is still in a limbo
        LOG(Log::DEBUG, "Denying session lock, the current one is still in a limbo");
        pLock->sendDenied();
        return;
    }

    // the superseded lock must not be able to unlock the session anymore
    if (m_sessionLock && m_sessionLock->lock)
        m_sessionLock->lock->sendDenied();

    const bool wasLocked = PROTO::sessionLock->isLocked();

    LOG(Log::DEBUG, "Session got locked by {:x}", (uintptr_t)pLock.get());

    m_sessionLock       = makeUnique<SSessionLock>();
    m_sessionLock->lock = pLock;
    m_sessionLock->lockTimer.reset();

    m_sessionLock->listeners.newSurface = pLock->m_events.newLockSurface.listen([this](const SP<CSessionLockSurface>& surface) {
        const auto PMONITOR = surface->monitor();

        const auto NEWSURFACE  = m_sessionLock->vSessionLockSurfaces.emplace_back(makeShared<SSessionLockSurface>(surface));
        NEWSURFACE->iMonitorID = PMONITOR->m_id;
        PROTO::fractional->sendScale(surface->surface(), PMONITOR->m_scale);

        NEWSURFACE->view = Desktop::View::CSessionLock::create(surface);
    });

    m_sessionLock->listeners.unlock = pLock->m_events.unlockAndDestroy.listen([this] {
        resetManagedLockState(true);
        m_shieldRenderedMonitors.clear();
        auto oldLock = std::move(m_sessionLock);
        m_events.unlock.emit();
        emitSocket2LockState(false);

        oldLock.reset();
        if (g_pInputManager)
            g_pInputManager->refocus();

        if (g_pHyprRenderer) {
            for (auto const& m : State::monitorState()->monitors())
                g_pHyprRenderer->damageMonitor(m);
        }
    });

    m_sessionLock->listeners.destroy = pLock->m_events.destroyed.listen([this] {
        m_sessionLock.reset();
        if (Desktop::focusState())
            Desktop::focusState()->rawSurfaceFocus(nullptr);

        if (g_pHyprRenderer) {
            for (auto const& m : State::monitorState()->monitors())
                g_pHyprRenderer->damageMonitor(m);
        }
    });

    m_events.lock.emit();
    if (!wasLocked) {
        m_shieldRenderedMonitors.clear();
        emitSocket2LockState(true);
    }

    clearActiveInputForLock();

    const bool NOACTIVEMONS = std::ranges::all_of(State::monitorState()->monitors(), [](const auto& m) { return !m->m_enabled || !m->m_dpmsStatus; });

    if (NOACTIVEMONS) {
        // Normally the locked event is sent after each output rendered a lock screen frame.
        // When there are no active outputs, send it right away.
        m_sessionLock->lock->sendLocked();
        m_sessionLock->hasSentLocked = true;
        return;
    }

    m_sessionLock->sendLockedTimer = makeShared<CEventLoopTimer>(
        // Clients get sent the "locked" event after they submitted a lock frame for each output.
        // If they fail to do this, we send the "locked" event after a fixed amount of time here.
        // Previously we sent denied after this timeout, but that forcefully makes the client exit and the protocol doesn't require that anyways.
        std::chrono::seconds(5),
        [](auto, auto) {
            if (!g_pSessionLockManager || g_pSessionLockManager->clientLocked())
                return;

            if (!g_pSessionLockManager->m_sessionLock || !g_pSessionLockManager->m_sessionLock->lock)
                return;

            LOG(Log::WARN,
                "Sending locked after a 5 second timeout. This happens when we failed to render a lock frame from the client for every output. Lockdead frames may be shown.");
            g_pSessionLockManager->m_sessionLock->lock->sendLocked();
            g_pSessionLockManager->m_sessionLock->hasSentLocked = true;
        },
        nullptr);

    if (g_pEventLoopManager)
        g_pEventLoopManager->addTimer(m_sessionLock->sendLockedTimer);
}

void CSessionLockManager::removeSendLockedTimer() {
    if (!m_sessionLock || !m_sessionLock->sendLockedTimer)
        return;

    if (g_pEventLoopManager)
        g_pEventLoopManager->removeTimer(m_sessionLock->sendLockedTimer);
    m_sessionLock->sendLockedTimer.reset();
}

bool CSessionLockManager::isSessionLocked() {
    return (PROTO::sessionLock && PROTO::sessionLock->isLocked()) || (m_sessionLock && m_sessionLock->lock && m_sessionLock->lock->good());
}

WP<SSessionLockSurface> CSessionLockManager::getSessionLockSurfaceForMonitor(uint64_t id) {
    if (!m_sessionLock)
        return {};

    for (auto const& sls : m_sessionLock->vSessionLockSurfaces) {
        if (sls->iMonitorID == id) {
            if (sls->mapped)
                return sls;
            else
                return {};
        }
    }

    return {};
}

void CSessionLockManager::onLockscreenRenderedOnMonitor(uint64_t id) {
    if (isSessionLocked())
        m_shieldRenderedMonitors.emplace(id);

    if (!m_sessionLock || m_sessionLock->hasSentLocked)
        return;

    m_sessionLock->lockedMonitors.emplace(id);
    const bool LOCKED =
        std::ranges::all_of(State::monitorState()->monitors(), [this](auto m) { return !m->m_enabled || !m->m_dpmsStatus || m_sessionLock->lockedMonitors.contains(m->m_id); });

    if (LOCKED && m_sessionLock->lock->good()) {
        removeSendLockedTimer();
        m_sessionLock->lock->sendLocked();
        m_sessionLock->hasSentLocked = true;
    }
}

void CSessionLockManager::onLockShieldRenderedOnMonitor(uint64_t id) {
    if (!isSessionLocked())
        return;

    m_shieldRenderedMonitors.emplace(id);
}

bool CSessionLockManager::isLockShieldRendered() const {
    if (!PROTO::sessionLock || !PROTO::sessionLock->isLocked())
        return false;

    if (!State::monitorState())
        return false;

    return std::ranges::all_of(State::monitorState()->monitors(),
                               [this](const auto& m) { return !m->m_enabled || !m->m_dpmsStatus || m_shieldRenderedMonitors.contains(m->m_id); });
}

bool CSessionLockManager::isLockRendered() {
    if (!isSessionLocked())
        return false;

    return clientLocked() || isLockShieldRendered();
}

bool CSessionLockManager::isSurfaceSessionLock(SP<CWLSurfaceResource> pSurface) {
    // TODO: this has some edge cases when it's wrong (e.g. destroyed lock but not yet surfaces)
    // but can be easily fixed when I rewrite wlr_surface

    if (!m_sessionLock)
        return false;

    for (auto const& sls : m_sessionLock->vSessionLockSurfaces) {
        if (sls->surface->surface() == pSurface)
            return true;
    }

    return false;
}

bool CSessionLockManager::anySessionLockSurfacesPresent() {
    return m_sessionLock && std::ranges::any_of(m_sessionLock->vSessionLockSurfaces, [](const auto& surf) { return surf->mapped; });
}

size_t CSessionLockManager::sessionLockSurfaceCount() const {
    if (!m_sessionLock)
        return 0;

    return sc<size_t>(std::ranges::count_if(m_sessionLock->vSessionLockSurfaces, [](const auto& surf) { return surf->mapped; }));
}

void CSessionLockManager::removeSessionLockSurface(SSessionLockSurface* pSLS) {
    if (!m_sessionLock)
        return;

    std::erase_if(m_sessionLock->vSessionLockSurfaces, [&](const auto& other) { return pSLS == other.get(); });

    if (Desktop::focusState()->surface())
        return;

    for (auto const& sls : m_sessionLock->vSessionLockSurfaces) {
        if (!sls->mapped)
            continue;

        Desktop::focusState()->rawSurfaceFocus(sls->surface->surface());
        break;
    }
}

bool CSessionLockManager::clientLocked() {
    return m_sessionLock && m_sessionLock->hasSentLocked;
}

void CSessionLockManager::clearSessionLock() {
    m_shieldRenderedMonitors.clear();
    auto oldLock = std::move(m_sessionLock);
    m_events.unlock.emit();
}

void CSessionLockManager::forceUnlock() {
    const bool wasLocked = isSessionLocked();
    terminateManagedLockClient();
    resetManagedLockState(true);
    PROTO::sessionLock->forceUnlock();
    clearSessionLock();
    if (wasLocked)
        emitSocket2LockState(false);

    if (Desktop::focusState())
        Desktop::focusState()->rawSurfaceFocus(nullptr);
    if (g_pHyprRenderer) {
        for (auto const& m : State::monitorState()->monitors())
            g_pHyprRenderer->damageMonitor(m);
    }

    if (g_pInputManager)
        g_pInputManager->refocus();
}

void CSessionLockManager::forceLock() {
    const bool wasLocked = isSessionLocked();
    if (!wasLocked)
        m_shieldRenderedMonitors.clear();
    m_forceLockTimer.reset();
    PROTO::sessionLock->forceLock();
    clearActiveInputForLock();
    m_events.lock.emit();
    if (!wasLocked)
        emitSocket2LockState(true);
}

bool CSessionLockManager::shallConsiderLockMissing() {
    static auto LOCKDEAD_SCREEN_DELAY = CConfigValue<Config::INTEGER>("misc:lockdead_screen_delay");

    if (!m_sessionLock) {
        if (m_managedLockActive && m_forceLockTimer.getMillis() <= *LOCKDEAD_SCREEN_DELAY)
            return false;
        return true;
    }

    return m_sessionLock->lockTimer.getMillis() > *LOCKDEAD_SCREEN_DELAY;
}
