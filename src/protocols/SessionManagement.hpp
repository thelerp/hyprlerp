#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include <hyprutils/math/Box.hpp>
#include <hyprutils/math/Vector2D.hpp>

#include "SessionStore.hpp"
#include "WaylandProtocol.hpp"
#include "xdg-session-management-v1.hpp"
#include "../helpers/signal/Signal.hpp"
#include "../desktop/DesktopTypes.hpp"

class CXDGToplevelResource;
class CEventLoopTimer;
class CEventLoopManager;
class CXDGSessionV1Resource;
class CXDGToplevelSessionV1Resource;
class CXDGSessionManagementProtocol;

struct SSessionRestoreData {
    xdgSessionManagerV1Reason reason = XDG_SESSION_MANAGER_V1_REASON_LAUNCH;
    SSessionToplevelState     state;
};

class CXDGToplevelSessionV1Resource {
  public:
    CXDGToplevelSessionV1Resource(UP<CXdgToplevelSessionV1>&& resource, WP<CXDGSessionV1Resource> session, SP<CXDGToplevelResource> toplevel, std::string name,
                                  std::optional<SSessionToplevelState> pendingRestore);
    ~CXDGToplevelSessionV1Resource();

    bool                              good() const;
    bool                              inert() const;
    void                              makeInert();
    const std::string&                name() const;
    WP<CXDGToplevelResource>          toplevel() const;
    WP<CXDGSessionV1Resource>         session() const;
    PHLWINDOW                         window() const;

    std::optional<SSessionRestoreData> consumeInitialRestore();
    std::optional<SSessionRestoreData> takeMapRestore();
    std::optional<CBox>                takeFloatingBoxRestore();

  private:
    UP<CXdgToplevelSessionV1>            m_resource;
    WP<CXDGSessionV1Resource>            m_session;
    WP<CXDGToplevelResource>             m_toplevel;
    std::string                          m_name;
    bool                                 m_inert = false;
    std::optional<SSessionToplevelState> m_pendingInitialRestore;
    std::optional<SSessionRestoreData>   m_pendingMapRestore;
    std::optional<CBox>                  m_pendingFloatingBox;

    struct {
        CHyprSignalListener toplevelDestroy;
        CHyprSignalListener surfaceCommit;
    } m_listeners;

    friend class CXDGSessionV1Resource;
    friend class CXDGSessionManagementProtocol;
};

class CXDGSessionV1Resource {
  public:
    CXDGSessionV1Resource(UP<CXdgSessionV1>&& resource, std::string sessionId, xdgSessionManagerV1Reason reason);
    ~CXDGSessionV1Resource();

    bool                      good() const;
    bool                      inert() const;
    void                      makeInert();
    void                      sendCreated();
    void                      sendRestored();
    void                      sendReplaced();

    wl_client*                client() const;
    const std::string&        sessionId() const;
    xdgSessionManagerV1Reason reason() const;

  private:
    UP<CXdgSessionV1>                           m_resource;
    std::string                                 m_sessionId;
    xdgSessionManagerV1Reason                   m_reason = XDG_SESSION_MANAGER_V1_REASON_LAUNCH;
    bool                                        m_inert  = false;
    WP<CXDGSessionV1Resource>                   m_self;
    std::vector<SP<CXDGToplevelSessionV1Resource>> m_toplevels;

    bool                                        hasActiveName(const std::string& name) const;
    bool                                        hasActiveToplevel(const SP<CXDGToplevelResource>& toplevel) const;
    void                                        removeHandle(CXDGToplevelSessionV1Resource* handle);

    friend class CXDGToplevelSessionV1Resource;
    friend class CXDGSessionManagementProtocol;
};

class CXDGSessionManagerV1Resource {
  public:
    CXDGSessionManagerV1Resource(UP<CXdgSessionManagerV1>&& resource);

    bool good() const;

  private:
    UP<CXdgSessionManagerV1> m_resource;
};

class CXDGSessionManagementProtocol : public IWaylandProtocol {
  public:
    CXDGSessionManagementProtocol(const wl_interface* iface, const int& ver, const std::string& name);
    ~CXDGSessionManagementProtocol();

    virtual void                       bindManager(wl_client* client, void* data, uint32_t ver, uint32_t id);

    std::optional<SSessionRestoreData> consumeInitialRestore(PHLWINDOW window);
    std::optional<SSessionRestoreData> takeMapRestore(PHLWINDOW window);
    std::optional<CBox>                takeFloatingBoxRestore(PHLWINDOW window);
    void                               recordWindowState(PHLWINDOW window);
    void                               flush();

    void                               setStorageDirForTesting(std::optional<std::filesystem::path> dir);

  private:
    void                                            destroyManager(CXDGSessionManagerV1Resource* manager);
    void                                            destroySession(CXDGSessionV1Resource* session, bool removeFromStore);
    void                                            handleGetSession(CXdgSessionManagerV1* manager, uint32_t id, xdgSessionManagerV1Reason reason, const char* requestedId);
    void                                            handleAddOrRestoreToplevel(CXDGSessionV1Resource* session, uint32_t id, wl_resource* toplevelRes, const char* name, bool restore);
    void                                            handleRemoveToplevel(CXDGSessionV1Resource* session, const char* name);
    void                                            handleRenameToplevel(CXDGToplevelSessionV1Resource* handle, const char* newName);

    bool                                            isToplevelAddedByClient(wl_client* client, const SP<CXDGToplevelResource>& toplevel) const;
    SP<CXDGToplevelSessionV1Resource>               findHandleForWindow(PHLWINDOW window) const;
    void                                            captureSessionWindows(CXDGSessionV1Resource* session);
    void                                            captureAllActiveWindows();

    bool                                            loadSessionFromDisk(const std::string& sessionId);
    void                                            scheduleFlush(const std::string& sessionId);

    std::vector<UP<CXDGSessionManagerV1Resource>>   m_managers;
    std::vector<SP<CXDGSessionV1Resource>>          m_sessions;
    std::unordered_map<std::string, WP<CXDGSessionV1Resource>> m_activeById;
    std::unordered_map<std::string, SPersistedSession>         m_store;

    CSessionStore                                   m_diskStore;
    SP<CEventLoopTimer>                             m_flushTimer;
    CEventLoopManager*                              m_timerManager = nullptr;

    struct {
        CHyprSignalListener windowClose;
        CHyprSignalListener windowMoveWS;
        CHyprSignalListener windowFullscreen;
        CHyprSignalListener windowFloating;
        CHyprSignalListener windowPin;
        CHyprSignalListener exit;
    } m_listeners;

    friend class CXDGSessionManagerV1Resource;
    friend class CXDGSessionV1Resource;
    friend class CXDGToplevelSessionV1Resource;
};

namespace PROTO {
    inline UP<CXDGSessionManagementProtocol> sessionManagement;
}
