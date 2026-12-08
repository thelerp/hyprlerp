#include "SessionLockManager.hpp"
#include "../Compositor.hpp"
#include "../config/ConfigValue.hpp"
#include "../ipc/s2/S2.hpp"
#include "../protocols/FractionalScale.hpp"
#include "../protocols/SessionLock.hpp"
#include "../render/Renderer.hpp"
#include "../desktop/state/FocusState.hpp"
#include "../desktop/view/SessionLock.hpp"
#include "../managers/SeatManager.hpp"
#include "../managers/input/InputManager.hpp"
#include "../managers/input/ShowDesktop.hpp"
#include "../managers/eventLoop/EventLoopManager.hpp"
#include "../managers/overview/MissionControl.hpp"
#include "../render/decorations/lerp/LerpTitleBar.hpp"
#include "../state/MonitorState.hpp"
#include <algorithm>
#include <cerrno>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <format>
#include <hyprutils/string/String.hpp>
#include <ranges>
#include <string_view>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;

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

void CSessionLockManager::onAuthorizedLockClientDestroy(wl_listener* listener, void*) {
    SAuthorizedClientDestroyWrapper* wrap = wl_container_of(listener, wrap, listener);
    if (wrap && wrap->parent)
        wrap->parent->onAuthorizedClientDestroy();
}

void CSessionLockManager::attachAuthorizedClient(wl_client* client) {
    detachAuthorizedClientListener();
    m_pAuthorizedLockClient = client;

    if (!client)
        return;

    wl_list_init(&m_authorizedClientDestroyListener.listener.link);
    m_authorizedClientDestroyListener.listener.notify = &CSessionLockManager::onAuthorizedLockClientDestroy;
    m_authorizedClientDestroyListener.parent          = this;
    wl_client_add_destroy_late_listener(client, &m_authorizedClientDestroyListener.listener);
    m_authorizedClientListenerAttached = true;
}

void CSessionLockManager::detachAuthorizedClientListener() {
    if (!m_authorizedClientListenerAttached)
        return;

    wl_list_remove(&m_authorizedClientDestroyListener.listener.link);
    wl_list_init(&m_authorizedClientDestroyListener.listener.link);
    m_authorizedClientListenerAttached = false;
}

int CSessionLockManager::onManagedLockPidEvent(int fd, uint32_t mask, void* data) {
    auto* self = sc<CSessionLockManager*>(data);
    if (self)
        self->onManagedLockPidExit();
    return 0;
}

void CSessionLockManager::attachManagedLockPidWatch(pid_t pid) {
    detachManagedLockPidWatch();

#if defined(__linux__) && defined(SYS_pidfd_open)
    if (pid <= 0 || !g_pCompositor || !g_pCompositor->m_wlEventLoop)
        return;

    const int pidfd = sc<int>(::syscall(SYS_pidfd_open, pid, 0));
    if (pidfd < 0) {
        LOG(Log::WARN, "attachManagedLockPidWatch: pidfd_open({}) failed: {}", pid, strerror(errno));
        return;
    }

    wl_event_source* src = wl_event_loop_add_fd(g_pCompositor->m_wlEventLoop, pidfd, WL_EVENT_READABLE, &CSessionLockManager::onManagedLockPidEvent, this);
    if (!src) {
        ::close(pidfd);
        return;
    }

    m_managedLockPidFd     = pidfd;
    m_managedLockPidSource = src;
#endif
}

void CSessionLockManager::detachManagedLockPidWatch() {
    if (m_managedLockPidSource) {
        wl_event_source_remove(m_managedLockPidSource);
        m_managedLockPidSource = nullptr;
    }

    if (m_managedLockPidFd >= 0) {
        ::close(m_managedLockPidFd);
        m_managedLockPidFd = -1;
    }
}

void CSessionLockManager::reapManagedLockChild() {
    if (m_managedLockPid <= 0)
        return;

    int         status = 0;
    const pid_t pid    = m_managedLockPid;
    const pid_t res    = ::waitpid(pid, &status, WNOHANG);
    if (res == pid || (res < 0 && errno == ECHILD))
        m_managedLockPid = -1;
}

namespace {
    void signalProcessGroupTerm(pid_t pid) {
        if (::kill(-pid, SIGTERM) != 0 && errno == ESRCH)
            ::kill(pid, SIGTERM);
    }
}

void CSessionLockManager::destroyAuthorizedLockClient() {
    if (!m_pAuthorizedLockClient)
        return;
    const bool prevSuppress        = m_suppressAuthorizedDisconnect;
    m_suppressAuthorizedDisconnect = true;
    detachAuthorizedClientListener();
    wl_client* client       = std::exchange(m_pAuthorizedLockClient, nullptr);
    wl_client_destroy(client);
    m_suppressAuthorizedDisconnect = prevSuppress;
}

void CSessionLockManager::terminateManagedLockClient() {
    const bool prevSuppress        = m_suppressAuthorizedDisconnect;
    m_suppressAuthorizedDisconnect = true;

    detachAuthorizedClientListener();
    detachManagedLockPidWatch();

    if (m_managedLockPid > 0) {
        const pid_t pid = std::exchange(m_managedLockPid, -1);
        signalProcessGroupTerm(pid);
        int status = 0;
        ::waitpid(pid, &status, WNOHANG);
    }

    destroyAuthorizedLockClient();
    m_suppressAuthorizedDisconnect = prevSuppress;
}

void CSessionLockManager::clearActiveInputForLock() {
    if (g_pInputManager) {
        g_pInputManager->cancelActiveGestures(0, true);
        g_pInputManager->unconstrainMouse();
    }
    if (g_pMissionControl)
        g_pMissionControl->close(false);
    if (g_pShowDesktop)
        g_pShowDesktop->restore(false);
    LerpDecor::Pointer::resetOnLock();
    if (g_pSeatManager)
        g_pSeatManager->setGrab(nullptr);
    if (Desktop::focusState())
        Desktop::focusState()->rawSurfaceFocus(nullptr);
    if (g_pSeatManager && g_pSeatManager->m_state.pointerFocus && g_pInputManager)
        g_pSeatManager->setPointerFocus(nullptr, {});
    if (g_pHyprRenderer && State::monitorState()) {
        for (auto const& m : State::monitorState()->monitors())
            g_pHyprRenderer->damageMonitor(m);
    }
}

void CSessionLockManager::cancelRespawnTimer() {
    if (!m_respawnTimer)
        return;

    m_respawnTimer->cancel();
    if (g_pEventLoopManager)
        g_pEventLoopManager->removeTimer(m_respawnTimer);
    m_respawnTimer.reset();
}

void CSessionLockManager::resetManagedLockState(bool clearCrashHistory) {
    detachAuthorizedClientListener();
    detachManagedLockPidWatch();
    cancelRespawnTimer();
    m_pAuthorizedLockClient = nullptr;
    m_managedLockActive     = false;
    m_managedLockPid        = -1;
    if (clearCrashHistory)
        m_crashTimestamps.clear();
}

std::chrono::milliseconds CSessionLockManager::respawnBackoffForAttempt(size_t attempt) {
    if (attempt <= 1)
        return std::chrono::milliseconds(100);
    const size_t shift = std::min<size_t>(attempt - 1, 4);
    return std::chrono::milliseconds(100U << shift);
}

void CSessionLockManager::emitSocket2LockState(bool locked) {
    if (g_pCompositor && IPC::Socket2::sock())
        IPC::Socket2::sock()->postEvent({"sessionlock", locked ? "1" : "0"});
}

bool CSessionLockManager::isManagedLockActive() const {
    return m_managedLockActive;
}

bool CSessionLockManager::hasPendingManagedRespawn() const {
    return m_respawnTimer != nullptr && !m_respawnTimer->cancelled();
}

bool CSessionLockManager::launchLockscreen() {
    if (isSessionLocked() || m_managedLockActive) {
        LOG(Log::DEBUG, "launchLockscreen: already locked or managed lock active, ignoring");
        return true;
    }

    if (!g_pCompositor || !g_pCompositor->m_wlDisplay) {
        LOG(Log::ERR, "launchLockscreen: compositor display is not available");
        return false;
    }

    static auto       PLOCKCMD = CConfigValue<std::string>("misc:lockscreen_cmd");
    const std::string lockCmd  = Hyprutils::String::trim(*PLOCKCMD);
    if (lockCmd.empty()) {
        LOG(Log::ERR, "launchLockscreen: misc:lockscreen_cmd is empty");
        return false;
    }

    m_crashTimestamps.clear();
    m_managedLockActive = true;
    forceLock();

    if (!spawnManagedLockscreen()) {
        LOG(Log::ERR, "launchLockscreen: failed to spawn managed lockscreen; keeping session locked and scheduling respawn");
        scheduleManagedRespawn(Time::steadyNow());
        return false;
    }

    return true;
}

bool CSessionLockManager::spawnManagedLockscreen() {
    static auto       PLOCKCMD = CConfigValue<std::string>("misc:lockscreen_cmd");
    const std::string lockCmd  = Hyprutils::String::trim(*PLOCKCMD);

    if (lockCmd.empty()) {
        LOG(Log::ERR, "spawnManagedLockscreen: misc:lockscreen_cmd is empty");
        return false;
    }

    if (!g_pCompositor || !g_pCompositor->m_wlDisplay) {
        LOG(Log::ERR, "spawnManagedLockscreen: compositor display is not available");
        return false;
    }

    int sv[2] = {-1, -1};
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) != 0) {
        LOG(Log::ERR, "spawnManagedLockscreen: socketpair failed: {}", strerror(errno));
        return false;
    }

    wl_client* client = wl_client_create(g_pCompositor->m_wlDisplay, sv[0]);
    if (!client) {
        LOG(Log::ERR, "spawnManagedLockscreen: wl_client_create failed");
        close(sv[0]);
        close(sv[1]);
        return false;
    }

    // Prepare child argv and envp before fork() so child executes strictly async-signal-safe calls.
    std::vector<std::string> envStorage;
    if (::environ) {
        for (char** ep = ::environ; *ep != nullptr; ++ep) {
            const std::string_view entry(*ep);
            if (entry.starts_with("WAYLAND_DISPLAY=") || entry.starts_with("WAYLAND_SOCKET=") || entry.starts_with("LERP_LOCK_COMPOSITOR_AUTH="))
                continue;
            envStorage.emplace_back(entry);
        }
    }
    envStorage.emplace_back(std::format("WAYLAND_SOCKET={}", sv[1]));
    envStorage.emplace_back("LERP_LOCK_COMPOSITOR_AUTH=1");

    std::vector<char*> envp;
    envp.reserve(envStorage.size() + 1);
    for (auto& e : envStorage)
        envp.push_back(e.data());
    envp.push_back(nullptr);

    std::string shBin   = "/bin/sh";
    std::string shFlag  = "-c";
    std::string cmdCopy = lockCmd;
    char* const argv[]  = {shBin.data(), shFlag.data(), cmdCopy.data(), nullptr};

    const pid_t pid = fork();
    if (pid == 0) {
        setsid();

        sigset_t set;
        sigemptyset(&set);
        sigprocmask(SIG_SETMASK, &set, nullptr);

        if (fcntl(sv[1], F_SETFD, 0) < 0)
            _exit(127);

        close(sv[0]);

        execve("/bin/sh", argv, envp.data());
        _exit(127);
    }

    close(sv[1]);

    if (pid < 0) {
        LOG(Log::ERR, "spawnManagedLockscreen: fork failed: {}", strerror(errno));
        wl_client_destroy(client);
        return false;
    }

    m_managedLockPid = pid;
    attachAuthorizedClient(client);
    attachManagedLockPidWatch(pid);

    LOG(Log::DEBUG, "spawnManagedLockscreen: launched '{}' (pid {}, client {:x})", lockCmd, pid, (uintptr_t)client);
    return true;
}

bool CSessionLockManager::scheduleManagedRespawn(Time::steady_tp now) {
    std::erase_if(m_crashTimestamps, [&](const Time::steady_tp& ts) { return now - ts > RESPAWN_WINDOW; });

    if (m_crashTimestamps.size() >= MAX_RESPAWN_RETRIES) {
        LOG(Log::ERR, "Managed lockscreen crashed {} times within {}s; halting respawn and keeping session locked", m_crashTimestamps.size(),
            std::chrono::duration_cast<std::chrono::seconds>(RESPAWN_WINDOW).count());
        cancelRespawnTimer();
        return false;
    }

    m_crashTimestamps.push_back(now);
    m_forceLockTimer.reset();
    const auto delay = respawnBackoffForAttempt(m_crashTimestamps.size());

    LOG(Log::WARN, "Managed lockscreen disconnected while locked; scheduling respawn attempt {}/{} in {}ms", m_crashTimestamps.size(), MAX_RESPAWN_RETRIES, delay.count());

    cancelRespawnTimer();
    if (!g_pEventLoopManager)
        return false;

    m_respawnTimer = makeShared<CEventLoopTimer>(
        delay,
        [](SP<CEventLoopTimer>, void*) {
            if (!g_pSessionLockManager)
                return;

            g_pSessionLockManager->m_respawnTimer.reset();

            if (!g_pSessionLockManager->m_managedLockActive || !g_pSessionLockManager->isSessionLocked())
                return;

            if (g_pSessionLockManager->m_pAuthorizedLockClient)
                return;

            if (!g_pSessionLockManager->spawnManagedLockscreen())
                LOG(Log::ERR, "Failed to respawn managed lockscreen; keeping session locked");
        },
        nullptr);

    g_pEventLoopManager->addTimer(m_respawnTimer);
    return true;
}

void CSessionLockManager::onManagedLockPidExit() {
    detachManagedLockPidWatch();
    reapManagedLockChild();
    m_managedLockPid = -1;

    if (m_suppressAuthorizedDisconnect || !m_managedLockActive)
        return;

    if (m_sessionLock && m_sessionLock->lock && m_sessionLock->lock->good())
        return;

    destroyAuthorizedLockClient();

    if (!isSessionLocked())
        forceLock();

    scheduleManagedRespawn(Time::steadyNow());
}

void CSessionLockManager::onAuthorizedClientDestroy() {
    detachAuthorizedClientListener();
    detachManagedLockPidWatch();
    m_pAuthorizedLockClient = nullptr;

    if (m_managedLockPid > 0) {
        const pid_t pid = m_managedLockPid;
        reapManagedLockChild();
        if (m_managedLockPid == pid) {
            signalProcessGroupTerm(pid);
            reapManagedLockChild();
            m_managedLockPid = -1;
        }
    }

    if (m_suppressAuthorizedDisconnect || !m_managedLockActive)
        return;

    if (!isSessionLocked())
        forceLock();

    scheduleManagedRespawn(Time::steadyNow());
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
