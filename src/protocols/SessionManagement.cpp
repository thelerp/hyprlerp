#include "SessionManagement.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>

#include "XDGShell.hpp"
#include "../Compositor.hpp"
#include "../desktop/view/window/Window.hpp"
#include "../event/EventBus.hpp"
#include "../managers/eventLoop/EventLoopManager.hpp"
#include "../managers/fullscreen/FullscreenController.hpp"
#include "../output/Monitor.hpp"
#include "../workspace/HLWorkspace.hpp"

namespace fs = std::filesystem;

namespace {
    constexpr size_t MAX_TOKEN_BYTES         = 4096;
    constexpr size_t MAX_SESSIONS_IN_STORE   = 256;
    constexpr size_t MAX_SESSIONS_PER_CLIENT = 32;
    constexpr size_t MAX_TOPLEVELS_SESSION   = CSessionStore::MAX_TOPLEVELS_PER_SESSION;
    constexpr int    FLUSH_DEBOUNCE_MS       = 1000;

    bool isValidUtf8(std::string_view s) {
        size_t i = 0;
        while (i < s.size()) {
            const unsigned char c = sc<unsigned char>(s[i]);
            if (c < 0x80) {
                ++i;
                continue;
            }
            size_t   len = 0;
            uint32_t cp  = 0;
            uint32_t min = 0;
            if ((c & 0xE0) == 0xC0) {
                len = 2;
                cp  = c & 0x1F;
                min = 0x80;
            } else if ((c & 0xF0) == 0xE0) {
                len = 3;
                cp  = c & 0x0F;
                min = 0x800;
            } else if ((c & 0xF8) == 0xF0) {
                len = 4;
                cp  = c & 0x07;
                min = 0x10000;
            } else {
                return false;
            }

            if (i + len > s.size())
                return false;

            for (size_t j = 1; j < len; ++j) {
                const unsigned char cont = sc<unsigned char>(s[i + j]);
                if ((cont & 0xC0) != 0x80)
                    return false;
                cp = (cp << 6) | (cont & 0x3F);
            }

            if (cp < min || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF))
                return false;

            i += len;
        }
        return true;
    }

    bool isValidSessionToken(const char* str) {
        if (!str || str[0] == '\0')
            return false;
        const size_t len = ::strnlen(str, MAX_TOKEN_BYTES + 1);
        if (len == 0 || len > MAX_TOKEN_BYTES)
            return false;
        return isValidUtf8({str, len});
    }

    bool isValidReason(xdgSessionManagerV1Reason reason) {
        return reason == XDG_SESSION_MANAGER_V1_REASON_LAUNCH || reason == XDG_SESSION_MANAGER_V1_REASON_RECOVER ||
            reason == XDG_SESSION_MANAGER_V1_REASON_SESSION_RESTORE;
    }

    SSessionToplevelState snapshotFromWindow(PHLWINDOW window) {
        SSessionToplevelState st;
        if (!window)
            return st;

        st.populated = true;
        if (const auto PMON = window->m_monitor.lock())
            st.monitorName = PMON->m_name;
        if (window->m_workspace)
            st.workspaceName = window->m_workspace->addressableName();

        st.floating    = window->isFloating();
        st.hasFloating = true;
        st.pinned      = window->isFloating() && sc<bool>(window->m_state & Desktop::View::WINDOW_STATE_PINNED);

        if (Fullscreen::controller()) {
            const auto MODES = Fullscreen::controller()->getFullscreenModes(window);
            st.fullscreen    = MODES.internal == Fullscreen::FSMODE_FULLSCREEN || MODES.client == Fullscreen::FSMODE_FULLSCREEN;
            st.maximized     = !st.fullscreen && (MODES.internal == Fullscreen::FSMODE_MAXIMIZED || MODES.client == Fullscreen::FSMODE_MAXIMIZED);
        }

        if (window->isFloating() && !st.fullscreen && !st.maximized) {
            const CBox GOAL = window->geometricBox(Desktop::View::IGeometric::GEOMETRIC_GOAL);
            if (CSessionStore::isValidBox(GOAL)) {
                Vector2D origin{};
                if (const auto PMON = window->m_monitor.lock())
                    origin = PMON->logicalBox().pos();
                st.floatingBox    = CBox{GOAL.pos() - origin, GOAL.size()};
                st.hasFloatingBox = true;
            }
        }

        return st;
    }
}

CXDGToplevelSessionV1Resource::CXDGToplevelSessionV1Resource(UP<CXdgToplevelSessionV1>&& resource, WP<CXDGSessionV1Resource> session, SP<CXDGToplevelResource> toplevel,
                                                             std::string name, std::optional<SSessionToplevelState> pendingRestore) :
    m_resource(std::move(resource)), m_session(std::move(session)), m_toplevel(toplevel), m_name(std::move(name)), m_pendingInitialRestore(std::move(pendingRestore)) {
    if UNLIKELY (!good())
        return;

    m_resource->setDestroy([this](CXdgToplevelSessionV1*) {
        if (const auto S = m_session.lock())
            S->removeHandle(this);
    });
    m_resource->setOnDestroy([this](CXdgToplevelSessionV1*) {
        if (const auto S = m_session.lock())
            S->removeHandle(this);
    });
    m_resource->setRename([this](CXdgToplevelSessionV1*, const char* newName) {
        if (PROTO::sessionManagement)
            PROTO::sessionManagement->handleRenameToplevel(this, newName);
    });

    if (toplevel) {
        m_listeners.toplevelDestroy = toplevel->m_events.destroy.listen([this] {
            if (const auto WIN = window(); WIN && PROTO::sessionManagement)
                PROTO::sessionManagement->recordWindowState(WIN);
            m_toplevel.reset();
            m_listeners.surfaceCommit.reset();
        });

        // emit restored on initial commit even if no CWindow is attached yet
        if (const auto OWNER = toplevel->m_owner.lock()) {
            m_listeners.surfaceCommit = OWNER->m_events.commit.listen([this] {
                if (m_pendingInitialRestore && !m_inert && m_resource)
                    (void)consumeInitialRestore();
                m_listeners.surfaceCommit.reset();
            });
        }
    }
}

CXDGToplevelSessionV1Resource::~CXDGToplevelSessionV1Resource() {
    m_listeners = {};
}

bool CXDGToplevelSessionV1Resource::good() const {
    return m_resource && m_resource->resource();
}

bool CXDGToplevelSessionV1Resource::inert() const {
    return m_inert;
}

void CXDGToplevelSessionV1Resource::makeInert() {
    m_inert = true;
    m_pendingInitialRestore.reset();
    m_pendingMapRestore.reset();
    m_pendingFloatingBox.reset();
    m_listeners = {};
}

const std::string& CXDGToplevelSessionV1Resource::name() const {
    return m_name;
}

WP<CXDGToplevelResource> CXDGToplevelSessionV1Resource::toplevel() const {
    return m_toplevel;
}

WP<CXDGSessionV1Resource> CXDGToplevelSessionV1Resource::session() const {
    return m_session;
}

PHLWINDOW CXDGToplevelSessionV1Resource::window() const {
    const auto TL = m_toplevel.lock();
    return TL ? TL->m_window.lock() : nullptr;
}

std::optional<SSessionRestoreData> CXDGToplevelSessionV1Resource::consumeInitialRestore() {
    if (m_inert || !m_pendingInitialRestore)
        return std::nullopt;

    const auto SESSION = m_session.lock();
    if (!SESSION || SESSION->inert()) {
        m_pendingInitialRestore.reset();
        return std::nullopt;
    }

    SSessionRestoreData data{
        .reason = SESSION->reason(),
        .state  = std::move(*m_pendingInitialRestore),
    };
    m_pendingInitialRestore.reset();
    m_pendingMapRestore = data;
    if (data.state.hasFloatingBox)
        m_pendingFloatingBox = data.state.floatingBox;

    if (m_resource && m_resource->resource())
        m_resource->sendRestored();

    return data;
}

std::optional<SSessionRestoreData> CXDGToplevelSessionV1Resource::takeMapRestore() {
    if (m_inert || !m_pendingMapRestore)
        return std::nullopt;

    auto out = std::move(m_pendingMapRestore);
    m_pendingMapRestore.reset();
    return out;
}

std::optional<CBox> CXDGToplevelSessionV1Resource::takeFloatingBoxRestore() {
    if (m_inert || !m_pendingFloatingBox)
        return std::nullopt;

    auto out = std::move(m_pendingFloatingBox);
    m_pendingFloatingBox.reset();
    return out;
}

CXDGSessionV1Resource::CXDGSessionV1Resource(UP<CXdgSessionV1>&& resource, std::string sessionId, xdgSessionManagerV1Reason reason) :
    m_resource(std::move(resource)), m_sessionId(std::move(sessionId)), m_reason(reason) {
    if UNLIKELY (!good())
        return;

    m_resource->setDestroy([this](CXdgSessionV1*) {
        if (PROTO::sessionManagement)
            PROTO::sessionManagement->destroySession(this, false);
    });
    m_resource->setOnDestroy([this](CXdgSessionV1*) {
        if (PROTO::sessionManagement)
            PROTO::sessionManagement->destroySession(this, false);
    });
    m_resource->setRemove([this](CXdgSessionV1*) {
        if (PROTO::sessionManagement)
            PROTO::sessionManagement->destroySession(this, true);
    });
    m_resource->setAddToplevel([this](CXdgSessionV1*, uint32_t id, wl_resource* toplevelRes, const char* name) {
        if (PROTO::sessionManagement)
            PROTO::sessionManagement->handleAddOrRestoreToplevel(this, id, toplevelRes, name, false);
    });
    m_resource->setRestoreToplevel([this](CXdgSessionV1*, uint32_t id, wl_resource* toplevelRes, const char* name) {
        if (PROTO::sessionManagement)
            PROTO::sessionManagement->handleAddOrRestoreToplevel(this, id, toplevelRes, name, true);
    });
    m_resource->setRemoveToplevel([this](CXdgSessionV1*, const char* name) {
        if (PROTO::sessionManagement)
            PROTO::sessionManagement->handleRemoveToplevel(this, name);
    });
}

CXDGSessionV1Resource::~CXDGSessionV1Resource() {
    for (auto& handle : m_toplevels) {
        if (handle)
            handle->makeInert();
    }
    m_toplevels.clear();
}

bool CXDGSessionV1Resource::good() const {
    return m_resource && m_resource->resource();
}

bool CXDGSessionV1Resource::inert() const {
    return m_inert;
}

void CXDGSessionV1Resource::makeInert() {
    m_inert = true;
    for (auto& handle : m_toplevels) {
        if (handle)
            handle->makeInert();
    }
}

void CXDGSessionV1Resource::sendCreated() {
    if (good())
        m_resource->sendCreated(m_sessionId.c_str());
}

void CXDGSessionV1Resource::sendRestored() {
    if (good())
        m_resource->sendRestored();
}

void CXDGSessionV1Resource::sendReplaced() {
    if (good())
        m_resource->sendReplaced();
}

wl_client* CXDGSessionV1Resource::client() const {
    return good() ? m_resource->client() : nullptr;
}

const std::string& CXDGSessionV1Resource::sessionId() const {
    return m_sessionId;
}

xdgSessionManagerV1Reason CXDGSessionV1Resource::reason() const {
    return m_reason;
}

bool CXDGSessionV1Resource::hasActiveName(const std::string& name) const {
    return std::ranges::any_of(m_toplevels, [&](const auto& h) { return h && !h->inert() && h->name() == name; });
}

bool CXDGSessionV1Resource::hasActiveToplevel(const SP<CXDGToplevelResource>& toplevel) const {
    if (!toplevel)
        return false;
    return std::ranges::any_of(m_toplevels, [&](const auto& h) { return h && !h->inert() && h->toplevel().lock() == toplevel; });
}

void CXDGSessionV1Resource::removeHandle(CXDGToplevelSessionV1Resource* handle) {
    if (!handle)
        return;
    if (!handle->inert() && PROTO::sessionManagement) {
        if (const auto WIN = handle->window())
            PROTO::sessionManagement->recordWindowState(WIN);
    }
    std::erase_if(m_toplevels, [&](const auto& h) { return h.get() == handle; });
}

CXDGSessionManagerV1Resource::CXDGSessionManagerV1Resource(UP<CXdgSessionManagerV1>&& resource) : m_resource(std::move(resource)) {
    if UNLIKELY (!good())
        return;

    m_resource->setDestroy([this](CXdgSessionManagerV1*) {
        if (PROTO::sessionManagement)
            PROTO::sessionManagement->destroyManager(this);
    });
    m_resource->setOnDestroy([this](CXdgSessionManagerV1*) {
        if (PROTO::sessionManagement)
            PROTO::sessionManagement->destroyManager(this);
    });
    m_resource->setGetSession([](CXdgSessionManagerV1* r, uint32_t id, xdgSessionManagerV1Reason reason, const char* sessionId) {
        if (PROTO::sessionManagement)
            PROTO::sessionManagement->handleGetSession(r, id, reason, sessionId);
    });
}

bool CXDGSessionManagerV1Resource::good() const {
    return m_resource && m_resource->resource();
}

CXDGSessionManagementProtocol::CXDGSessionManagementProtocol(const wl_interface* iface, const int& ver, const std::string& name) : IWaylandProtocol(iface, ver, name) {
    if (Event::bus()) {
        m_listeners.windowClose      = Event::bus()->m_events.window.close.listen([this](PHLWINDOW w) { recordWindowState(w); });
        m_listeners.windowMoveWS     = Event::bus()->m_events.window.moveToWorkspace.listen([this](PHLWINDOW w, PHLWORKSPACE) { recordWindowState(w); });
        m_listeners.windowFullscreen = Event::bus()->m_events.window.fullscreen.listen([this](PHLWINDOW w) { recordWindowState(w); });
        m_listeners.windowFloating   = Event::bus()->m_events.window.floating.listen([this](PHLWINDOW w) { recordWindowState(w); });
        m_listeners.windowPin        = Event::bus()->m_events.window.pin.listen([this](PHLWINDOW w) { recordWindowState(w); });
        m_listeners.exit             = Event::bus()->m_events.exit.listen([this] {
            captureAllActiveWindows();
            flush();
        });
    }
}

CXDGSessionManagementProtocol::~CXDGSessionManagementProtocol() {
    m_listeners = {};
    try {
        captureAllActiveWindows();
        flush();
    } catch (...) { ; }
    if (m_flushTimer && m_timerManager && g_pEventLoopManager && m_timerManager == g_pEventLoopManager.get())
        g_pEventLoopManager->removeTimer(m_flushTimer);
    m_flushTimer.reset();
    m_timerManager = nullptr;
}

void CXDGSessionManagementProtocol::bindManager(wl_client* client, void* data, uint32_t ver, uint32_t id) {
    auto res = makeUnique<CXDGSessionManagerV1Resource>(makeUnique<CXdgSessionManagerV1>(client, ver, id));
    if UNLIKELY (!res->good()) {
        wl_client_post_no_memory(client);
        return;
    }
    m_managers.emplace_back(std::move(res));
}

void CXDGSessionManagementProtocol::destroyManager(CXDGSessionManagerV1Resource* manager) {
    std::erase_if(m_managers, [&](const auto& p) { return p.get() == manager; });
}

void CXDGSessionManagementProtocol::destroySession(CXDGSessionV1Resource* session, bool removeFromStore) {
    if (!session)
        return;

    const std::string id = session->sessionId();
    if (!session->inert()) {
        if (removeFromStore) {
            m_store.erase(id);
            m_diskStore.remove(id);
        } else {
            captureSessionWindows(session);
            if (const auto IT = m_store.find(id); IT != m_store.end() && IT->second.dirty)
                scheduleFlush(id);
        }

        if (const auto IT = m_activeById.find(id); IT != m_activeById.end() && IT->second.lock().get() == session)
            m_activeById.erase(IT);

        session->makeInert();
    }

    std::erase_if(m_sessions, [&](const auto& s) { return s.get() == session; });
}

void CXDGSessionManagementProtocol::handleGetSession(CXdgSessionManagerV1* manager, uint32_t id, xdgSessionManagerV1Reason reason, const char* requestedId) {
    if (!isValidReason(reason)) {
        manager->error(XDG_SESSION_MANAGER_V1_ERROR_INVALID_REASON, "Invalid session reason");
        return;
    }

    if (requestedId && !isValidSessionToken(requestedId)) {
        manager->error(XDG_SESSION_MANAGER_V1_ERROR_INVALID_SESSION_ID, "Invalid session identifier");
        return;
    }

    const size_t clientSessions = std::ranges::count_if(m_sessions, [&](const auto& s) { return s && s->client() == manager->client(); });
    if (clientSessions >= MAX_SESSIONS_PER_CLIENT) {
        manager->noMemory();
        return;
    }

    std::string sessionId;
    bool        restored = false;

    if (requestedId) {
        const std::string req{requestedId};
        if (const auto IT = m_activeById.find(req); IT != m_activeById.end()) {
            if (const auto EXISTING = IT->second.lock(); EXISTING && !EXISTING->inert()) {
                if (EXISTING->client() == manager->client()) {
                    manager->error(XDG_SESSION_MANAGER_V1_ERROR_IN_USE, "Requested session is already in use by this client");
                    return;
                }
                captureSessionWindows(EXISTING.get());
                EXISTING->sendReplaced();
                EXISTING->makeInert();
                m_activeById.erase(IT);
            } else {
                m_activeById.erase(IT);
            }
        }

        if (m_store.contains(req) || loadSessionFromDisk(req)) {
            sessionId = req;
            restored  = true;
        }
    }

    if (!restored) {
        sessionId = CSessionStore::generateSessionId();
        if (m_store.size() >= MAX_SESSIONS_IN_STORE) {
            for (auto it = m_store.begin(); it != m_store.end();) {
                if (!m_activeById.contains(it->first) && !it->second.dirty) {
                    it = m_store.erase(it);
                    if (m_store.size() < MAX_SESSIONS_IN_STORE)
                        break;
                } else {
                    ++it;
                }
            }
        }
        m_store.try_emplace(sessionId);
    }

    auto res = makeShared<CXDGSessionV1Resource>(makeUnique<CXdgSessionV1>(manager->client(), manager->version(), id), sessionId, reason);
    if UNLIKELY (!res->good()) {
        manager->noMemory();
        return;
    }

    res->m_self             = res;
    m_activeById[sessionId] = res;
    m_sessions.emplace_back(res);

    if (restored)
        res->sendRestored();
    else
        res->sendCreated();
}

void CXDGSessionManagementProtocol::handleAddOrRestoreToplevel(CXDGSessionV1Resource* session, uint32_t id, wl_resource* toplevelRes, const char* name, bool restore) {
    if (!session || !session->good())
        return;

    if (!isValidSessionToken(name)) {
        session->m_resource->error(XDG_SESSION_V1_ERROR_INVALID_NAME, "Invalid toplevel session name");
        return;
    }

    const auto TOPLEVEL = CXDGToplevelResource::fromResource(toplevelRes);
    if (!TOPLEVEL) {
        session->m_resource->error(XDG_SESSION_V1_ERROR_INVALID_NAME, "Invalid xdg_toplevel resource");
        return;
    }

    if (session->m_toplevels.size() >= MAX_TOPLEVELS_SESSION) {
        session->m_resource->noMemory();
        return;
    }

    if (session->inert()) {
        auto inertHandle = makeShared<CXDGToplevelSessionV1Resource>(makeUnique<CXdgToplevelSessionV1>(session->client(), session->m_resource->version(), id), session->m_self,
                                                                     nullptr, name, std::nullopt);
        if UNLIKELY (!inertHandle->good()) {
            session->m_resource->noMemory();
            return;
        }
        inertHandle->makeInert();
        session->m_toplevels.emplace_back(std::move(inertHandle));
        return;
    }

    if (restore) {
        const auto OWNER = TOPLEVEL->m_owner.lock();
        if (!OWNER || !OWNER->m_initialCommit || OWNER->m_mapped) {
            session->m_resource->error(XDG_SESSION_V1_ERROR_ALREADY_MAPPED, "restore_toplevel called after initial commit");
            return;
        }
    }

    if (isToplevelAddedByClient(session->client(), TOPLEVEL)) {
        session->m_resource->error(XDG_SESSION_V1_ERROR_ALREADY_ADDED, "Toplevel is already added to a session");
        return;
    }

    const std::string key{name};
    auto&             persisted = m_store[session->sessionId()];

    if (session->hasActiveName(key) || (!restore && persisted.toplevels.contains(key))) {
        session->m_resource->error(XDG_SESSION_V1_ERROR_NAME_IN_USE, "Toplevel name is already in use in this session");
        return;
    }

    std::optional<SSessionToplevelState> pendingRestore;
    if (restore) {
        if (const auto IT = persisted.toplevels.find(key); IT != persisted.toplevels.end() && IT->second.populated)
            pendingRestore = IT->second;
    }

    if (!persisted.toplevels.contains(key) && persisted.toplevels.size() < MAX_TOPLEVELS_SESSION)
        persisted.toplevels.try_emplace(key);

    auto handle = makeShared<CXDGToplevelSessionV1Resource>(makeUnique<CXdgToplevelSessionV1>(session->client(), session->m_resource->version(), id), session->m_self, TOPLEVEL,
                                                            key, std::move(pendingRestore));
    if UNLIKELY (!handle->good()) {
        session->m_resource->noMemory();
        return;
    }

    session->m_toplevels.emplace_back(std::move(handle));
}

void CXDGSessionManagementProtocol::handleRemoveToplevel(CXDGSessionV1Resource* session, const char* name) {
    if (!session || !session->good())
        return;

    if (!isValidSessionToken(name)) {
        session->m_resource->error(XDG_SESSION_V1_ERROR_INVALID_NAME, "Invalid toplevel session name");
        return;
    }

    if (session->inert())
        return;

    const std::string key{name};
    for (auto& handle : session->m_toplevels) {
        if (handle && !handle->inert() && handle->name() == key)
            handle->makeInert();
    }

    if (const auto IT = m_store.find(session->sessionId()); IT != m_store.end()) {
        if (IT->second.toplevels.erase(key) > 0)
            scheduleFlush(session->sessionId());
    }
}

void CXDGSessionManagementProtocol::handleRenameToplevel(CXDGToplevelSessionV1Resource* handle, const char* newName) {
    if (!handle || handle->inert() || !handle->good())
        return;

    const auto SESSION = handle->session().lock();
    if (!SESSION || SESSION->inert())
        return;

    if (!isValidSessionToken(newName)) {
        handle->m_resource->error(XDG_SESSION_V1_ERROR_INVALID_NAME, "Invalid toplevel session name");
        return;
    }

    const std::string next{newName};
    if (next == handle->m_name)
        return;

    auto& persisted = m_store[SESSION->sessionId()];
    if (SESSION->hasActiveName(next) || persisted.toplevels.contains(next)) {
        handle->m_resource->error(XDG_SESSION_V1_ERROR_NAME_IN_USE, "Toplevel name is already in use in this session");
        return;
    }

    if (const auto IT = persisted.toplevels.find(handle->m_name); IT != persisted.toplevels.end()) {
        auto state = std::move(IT->second);
        persisted.toplevels.erase(IT);
        persisted.toplevels[next] = std::move(state);
    } else if (persisted.toplevels.size() < MAX_TOPLEVELS_SESSION) {
        persisted.toplevels.try_emplace(next);
    }

    handle->m_name = next;
    scheduleFlush(SESSION->sessionId());
}

bool CXDGSessionManagementProtocol::isToplevelAddedByClient(wl_client* client, const SP<CXDGToplevelResource>& toplevel) const {
    if (!client || !toplevel)
        return false;

    for (const auto& session : m_sessions) {
        if (!session || session->inert() || session->client() != client)
            continue;
        if (session->hasActiveToplevel(toplevel))
            return true;
    }
    return false;
}

SP<CXDGToplevelSessionV1Resource> CXDGSessionManagementProtocol::findHandleForWindow(PHLWINDOW window) const {
    if (!window)
        return nullptr;

    for (const auto& session : m_sessions) {
        if (!session || session->inert())
            continue;
        for (const auto& handle : session->m_toplevels) {
            if (handle && !handle->inert() && handle->window() == window)
                return handle;
        }
    }
    return nullptr;
}

std::optional<SSessionRestoreData> CXDGSessionManagementProtocol::consumeInitialRestore(PHLWINDOW window) {
    const auto HANDLE = findHandleForWindow(window);
    return HANDLE ? HANDLE->consumeInitialRestore() : std::nullopt;
}

std::optional<SSessionRestoreData> CXDGSessionManagementProtocol::takeMapRestore(PHLWINDOW window) {
    const auto HANDLE = findHandleForWindow(window);
    return HANDLE ? HANDLE->takeMapRestore() : std::nullopt;
}

std::optional<CBox> CXDGSessionManagementProtocol::takeFloatingBoxRestore(PHLWINDOW window) {
    const auto HANDLE = findHandleForWindow(window);
    return HANDLE ? HANDLE->takeFloatingBoxRestore() : std::nullopt;
}

void CXDGSessionManagementProtocol::recordWindowState(PHLWINDOW window) {
    if (!window || !window->mapped())
        return;

    const auto HANDLE = findHandleForWindow(window);
    if (!HANDLE)
        return;

    const auto SESSION = HANDLE->session().lock();
    if (!SESSION || SESSION->inert())
        return;

    auto& persisted = m_store[SESSION->sessionId()];
    if (!persisted.toplevels.contains(HANDLE->name()) && persisted.toplevels.size() >= MAX_TOPLEVELS_SESSION)
        return;

    auto updated = snapshotFromWindow(window);
    // keep the last floating box while temporarily maximized or fullscreen
    if (!updated.hasFloatingBox) {
        if (const auto IT = persisted.toplevels.find(HANDLE->name()); IT != persisted.toplevels.end() && IT->second.hasFloatingBox) {
            updated.floatingBox    = IT->second.floatingBox;
            updated.hasFloatingBox = true;
        }
    }

    persisted.toplevels[HANDLE->name()] = std::move(updated);
    scheduleFlush(SESSION->sessionId());
}

void CXDGSessionManagementProtocol::captureSessionWindows(CXDGSessionV1Resource* session) {
    if (!session || session->inert())
        return;

    for (const auto& handle : session->m_toplevels) {
        if (!handle || handle->inert())
            continue;
        if (const auto WIN = handle->window(); WIN && WIN->mapped())
            recordWindowState(WIN);
    }
}

void CXDGSessionManagementProtocol::captureAllActiveWindows() {
    for (const auto& session : m_sessions) {
        if (session && !session->inert())
            captureSessionWindows(session.get());
    }
}

void CXDGSessionManagementProtocol::setStorageDirForTesting(std::optional<fs::path> dir) {
    m_diskStore.setStorageDirOverride(std::move(dir));
}

bool CXDGSessionManagementProtocol::loadSessionFromDisk(const std::string& sessionId) {
    auto loaded = m_diskStore.load(sessionId);
    if (!loaded)
        return false;

    m_store[sessionId] = std::move(*loaded);
    return true;
}

void CXDGSessionManagementProtocol::scheduleFlush(const std::string& sessionId) {
    if (const auto IT = m_store.find(sessionId); IT != m_store.end())
        IT->second.dirty = true;

    if (!g_pEventLoopManager) {
        flush();
        return;
    }

    if (!m_flushTimer || m_timerManager != g_pEventLoopManager.get()) {
        m_timerManager = g_pEventLoopManager.get();
        m_flushTimer   = makeShared<CEventLoopTimer>(std::nullopt, [this](SP<CEventLoopTimer>, void*) { flush(); }, nullptr);
        g_pEventLoopManager->addTimer(m_flushTimer);
    }

    m_flushTimer->updateTimeout(std::chrono::milliseconds(FLUSH_DEBOUNCE_MS));
}

void CXDGSessionManagementProtocol::flush() {
    if (m_flushTimer)
        m_flushTimer->updateTimeout(std::nullopt);

    for (auto& [sessionId, session] : m_store) {
        if (!session.dirty)
            continue;
        session.dirty = false;
        m_diskStore.save(sessionId, session);
    }
}
