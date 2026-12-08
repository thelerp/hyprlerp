#pragma once

#include "../defines.hpp"
#include "../helpers/time/Timer.hpp"
#include "../helpers/signal/Signal.hpp"
#include "./eventLoop/EventLoopTimer.hpp"
#include <chrono>
#include <cstdint>
#include <sys/types.h>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <wayland-server-core.h>

class CSessionLockSurface;
class CSessionLock;
class CWLSurfaceResource;

namespace Desktop::View {
    class CSessionLock;
}

struct SSessionLockSurface {
    SSessionLockSurface(SP<CSessionLockSurface> surface_);

    WP<CSessionLockSurface>         surface;
    WP<CWLSurfaceResource>          pWlrSurface;
    SP<Desktop::View::CSessionLock> view;
    uint64_t                        iMonitorID = -1;

    bool                            mapped = false;

    struct {
        CHyprSignalListener map;
        CHyprSignalListener destroy;
        CHyprSignalListener commit;
    } listeners;
};

struct SSessionLock {
    WP<CSessionLock>                     lock;
    CTimer                               lockTimer;
    SP<CEventLoopTimer>                  sendLockedTimer;

    std::vector<SP<SSessionLockSurface>> vSessionLockSurfaces;

    struct {
        CHyprSignalListener newSurface;
        CHyprSignalListener unlock;
        CHyprSignalListener destroy;
    } listeners;

    bool                         hasSentLocked = false;
    std::unordered_set<uint64_t> lockedMonitors;
};

class CSessionLockManager {
  public:
    CSessionLockManager();
    ~CSessionLockManager();

    WP<SSessionLockSurface> getSessionLockSurfaceForMonitor(uint64_t);

    static bool             locked();
    bool                    isSessionLocked();
    bool                    clientLocked();
    bool                    isLockShieldRendered() const;
    bool                    isLockRendered();
    bool                    isSurfaceSessionLock(SP<CWLSurfaceResource>);
    bool                    anySessionLockSurfacesPresent();
    size_t                  sessionLockSurfaceCount() const;

    bool                    launchLockscreen();
    bool                    isManagedLockActive() const;
    bool                    hasPendingManagedRespawn() const;

    void                    forceUnlock();
    void                    forceLock();

    void                    removeSessionLockSurface(SSessionLockSurface*);

    void                    onLockscreenRenderedOnMonitor(uint64_t id);
    void                    onLockShieldRenderedOnMonitor(uint64_t id);

    bool                    shallConsiderLockMissing();

    struct {
        CSignalT<> lock;
        CSignalT<> unlock;
    } m_events;

  private:
    struct SAuthorizedClientDestroyWrapper {
        wl_listener          listener;
        CSessionLockManager* parent = nullptr;
    };

    static constexpr size_t             MAX_RESPAWN_RETRIES = 5;
    static constexpr auto               RESPAWN_WINDOW      = std::chrono::seconds(30);

    UP<SSessionLock>                    m_sessionLock;
    wl_client*                          m_pAuthorizedLockClient = nullptr;
    SAuthorizedClientDestroyWrapper     m_authorizedClientDestroyListener;
    bool                                m_authorizedClientListenerAttached = false;
    bool                                m_managedLockActive                = false;
    bool                                m_suppressAuthorizedDisconnect     = false;
    pid_t                               m_managedLockPid                   = -1;
    int                                 m_managedLockPidFd                 = -1;
    wl_event_source*                    m_managedLockPidSource             = nullptr;
    SP<CEventLoopTimer>                 m_respawnTimer;
    std::vector<Time::steady_tp>        m_crashTimestamps;
    CTimer                              m_forceLockTimer;
    std::unordered_set<uint64_t>        m_shieldRenderedMonitors;

    struct {
        CHyprSignalListener newLock;
    } m_listeners;

    void                             onNewSessionLock(SP<CSessionLock> pWlrLock);
    void                             removeSendLockedTimer();
    void                             clearSessionLock();
    void                             clearActiveInputForLock();

    bool                             spawnManagedLockscreen();
    void                             attachAuthorizedClient(wl_client* client);
    void                             detachAuthorizedClientListener();
    void                             attachManagedLockPidWatch(pid_t pid);
    void                             detachManagedLockPidWatch();
    void                             reapManagedLockChild();
    void                             terminateManagedLockClient();
    void                             destroyAuthorizedLockClient();
    void                             cancelRespawnTimer();
    void                             resetManagedLockState(bool clearCrashHistory = true);
    void                             onAuthorizedClientDestroy();
    void                             onManagedLockPidExit();
    bool                             scheduleManagedRespawn(Time::steady_tp now);
    static std::chrono::milliseconds respawnBackoffForAttempt(size_t attempt);
    static void                      onAuthorizedLockClientDestroy(wl_listener* listener, void* data);
    static int                       onManagedLockPidEvent(int fd, uint32_t mask, void* data);
    void                             emitSocket2LockState(bool locked);

    friend class CSessionLockManagerTestAccessor;
};

inline UP<CSessionLockManager> g_pSessionLockManager;

inline bool CSessionLockManager::locked() {
    return g_pSessionLockManager && g_pSessionLockManager->isSessionLocked();
}
