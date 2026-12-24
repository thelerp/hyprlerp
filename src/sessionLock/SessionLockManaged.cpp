#include "SessionLockManager.hpp"
#include "../output/Damage.hpp"
#include "../Compositor.hpp"
#include "../config/ConfigValue.hpp"
#include "../ipc/s2/S2.hpp"
#include "../protocols/SessionLock.hpp"
#include "../protocols/InputCapture.hpp"
#include "../protocols/core/DataDevice.hpp"
#include "../desktop/state/FocusState.hpp"
#include "../seat/SeatManager.hpp"
#include "../input/InputManager.hpp"
#include "../input/ShowDesktop.hpp"
#include "../eventLoop/EventLoopManager.hpp"
#include "../overview/MissionControl.hpp"
#include "../render/Renderer.hpp"
#include "../render/decorations/titlebar/TitleBar.hpp"
#include "../state/MonitorState.hpp"
#include <algorithm>
#include <cerrno>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <format>
#include <hyprutils/string/String.hpp>
#include <string_view>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

using namespace SessionLock;

extern char** environ;

void          CSessionLockManager::onAuthorizedLockClientDestroy(wl_listener* listener, void*) {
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
    if (pid <= 0 || !Core::compositor() || !Core::compositor()->m_wlEventLoop)
        return;

    const int pidfd = sc<int>(::syscall(SYS_pidfd_open, pid, 0));
    if (pidfd < 0) {
        LOG(Log::WARN, "attachManagedLockPidWatch: pidfd_open({}) failed: {}", pid, strerror(errno));
        return;
    }

    wl_event_source* src = wl_event_loop_add_fd(Core::compositor()->m_wlEventLoop, pidfd, WL_EVENT_READABLE, &CSessionLockManager::onManagedLockPidEvent, this);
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
    wl_client* client = std::exchange(m_pAuthorizedLockClient, nullptr);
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
    if (PROTO::inputCapture)
        PROTO::inputCapture->disableAll();
    if (Input::mgr()) {
        Input::mgr()->cancelActiveGestures(0, true);
        Input::mgr()->unconstrainMouse();
        if (Input::mgr()->getClickMode() != CLICKMODE_DEFAULT)
            Input::mgr()->setClickMode(CLICKMODE_DEFAULT);
        Input::mgr()->cancelActiveTouchAndTablet();
        Input::mgr()->m_relay.onKeyboardFocus(nullptr);
        Input::mgr()->m_relay.deactivateIME(nullptr, true);
    }
    if (PROTO::data)
        PROTO::data->abortDndIfPresent();
    if (g_pMissionControl)
        g_pMissionControl->close(false);
    if (g_pShowDesktop)
        g_pShowDesktop->restore(false);
    TitleBarDecor::Pointer::resetOnLock();
    if (Seat::mgr())
        Seat::mgr()->setGrab(nullptr);
    if (Desktop::focusState())
        Desktop::focusState()->rawSurfaceFocus(nullptr);
    if (Seat::mgr() && Seat::mgr()->state().pointerFocus && Input::mgr())
        Seat::mgr()->setPointerFocus(nullptr, {});
    if (Render::renderer() && State::monitorState()) {
        for (auto const& m : State::monitorState()->monitors())
            Monitor::Damage::monitor(m);
    }
}

void CSessionLockManager::cancelRespawnTimer() {
    if (!m_respawnTimer)
        return;

    m_respawnTimer->cancel();
    if (EventLoop::mgr())
        EventLoop::mgr()->removeTimer(m_respawnTimer);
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
    if (Core::compositor() && IPC::Socket2::sock())
        IPC::Socket2::sock()->postEvent({"sessionlock", locked ? "1" : "0"});
}

bool CSessionLockManager::isManagedLockActive() const {
    return m_managedLockActive;
}

bool CSessionLockManager::hasPendingManagedRespawn() const {
    return m_respawnTimer != nullptr && !m_respawnTimer->cancelled();
}

bool CSessionLockManager::launchLockscreen() {
    const bool managedRespawnStuck = m_managedLockActive && !m_pAuthorizedLockClient && !hasPendingManagedRespawn();
    if ((isSessionLocked() || m_managedLockActive) && !managedRespawnStuck) {
        LOG(Log::DEBUG, "launchLockscreen: already locked or managed lock active, ignoring");
        return true;
    }

    if (!Core::compositor() || !Core::compositor()->m_wlDisplay) {
        LOG(Log::ERR, "launchLockscreen: compositor display is not available");
        return false;
    }

    static auto       PLOCKCMD = CConfigValue<std::string>("misc:lockscreen_cmd");
    const std::string lockCmd  = Hyprutils::String::trim(*PLOCKCMD);
    if (lockCmd.empty()) {
        LOG(Log::ERR, "launchLockscreen: misc:lockscreen_cmd is empty");
        return false;
    }

    if (managedRespawnStuck) {
        LOG(Log::WARN, "launchLockscreen: recovering stuck managed lockscreen after exhausted respawn retries");
        cancelRespawnTimer();
        terminateManagedLockClient();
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

    if (!Core::compositor() || !Core::compositor()->m_wlDisplay) {
        LOG(Log::ERR, "spawnManagedLockscreen: compositor display is not available");
        return false;
    }

    int sv[2] = {-1, -1};
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) != 0) {
        LOG(Log::ERR, "spawnManagedLockscreen: socketpair failed: {}", strerror(errno));
        return false;
    }

    wl_client* client = wl_client_create(Core::compositor()->m_wlDisplay, sv[0]);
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
    if (!EventLoop::mgr())
        return false;

    m_respawnTimer = makeShared<EventLoop::CEventLoopTimer>(
        delay,
        [](SP<EventLoop::CEventLoopTimer>, void*) {
            if (!SessionLock::mgr())
                return;

            SessionLock::mgr()->m_respawnTimer.reset();

            if (!SessionLock::mgr()->m_managedLockActive || !SessionLock::mgr()->isSessionLocked())
                return;

            if (SessionLock::mgr()->m_pAuthorizedLockClient)
                return;

            if (!SessionLock::mgr()->spawnManagedLockscreen()) {
                LOG(Log::ERR, "Failed to respawn managed lockscreen; rescheduling respawn while keeping session locked");
                SessionLock::mgr()->scheduleManagedRespawn(Time::steadyNow());
            }
        },
        nullptr);

    EventLoop::mgr()->addTimer(m_respawnTimer);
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
