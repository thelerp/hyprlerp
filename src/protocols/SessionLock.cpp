#include "SessionLock.hpp"
#include "../seat/SeatManager.hpp"
#include "FractionalScale.hpp"
#include "LockNotify.hpp"
#include "core/Compositor.hpp"
#include "core/Output.hpp"
#include "../output/Monitor.hpp"
#include "../desktop/state/FocusState.hpp"
#include "../pointer/cursor/CursorVisibilityController.hpp"
#include <algorithm>
#include <cmath>

CSessionLockSurface::CSessionLockSurface(SP<CExtSessionLockSurfaceV1> resource_, SP<CWLSurfaceResource> surface_, PHLMONITOR pMonitor_, WP<CSessionLock> owner_) :
    m_resource(resource_), m_sessionLock(owner_), m_surface(surface_), m_monitor(pMonitor_) {
    if UNLIKELY (!m_resource->resource())
        return;

    m_resource->setDestroy([this](CExtSessionLockSurfaceV1* r) {
        m_events.destroy.emit();
        PROTO::sessionLock->destroyResource(this);
    });
    m_resource->setOnDestroy([this](CExtSessionLockSurfaceV1* r) {
        m_events.destroy.emit();
        PROTO::sessionLock->destroyResource(this);
    });

    // Keep the resource destroyable if the output disappeared or the lock was already inert.
    if (!m_monitor || !m_surface || m_sessionLock.expired())
        return;

    m_resource->setAckConfigure([this](CExtSessionLockSurfaceV1* r, uint32_t serial) {
        const auto it = std::ranges::find_if(m_pendingConfigures, [serial](const auto& cfg) { return cfg.serial == serial; });
        if (it == m_pendingConfigures.end()) {
            r->error(EXT_SESSION_LOCK_SURFACE_V1_ERROR_INVALID_SERIAL, "Invalid configure serial");
            return;
        }

        m_ackedWidth    = it->width;
        m_ackedHeight   = it->height;
        m_ackdConfigure = true;
        m_pendingConfigures.erase(m_pendingConfigures.begin(), std::next(it));
        if (m_surface)
            m_surface->m_pending.updated.bits.sessionLock = true;
    });

    m_listeners.surfaceCommit = m_surface->m_events.commit.listen([this] {
        if (!m_surface->m_current.texture) {
            LOG(Log::ERR, "SessionLock attached a null buffer");
            m_resource->error(EXT_SESSION_LOCK_SURFACE_V1_ERROR_NULL_BUFFER, "Null buffer attached");
            return;
        }

        if (!m_ackdConfigure) {
            LOG(Log::ERR, "SessionLock committed without an ack");
            m_resource->error(EXT_SESSION_LOCK_SURFACE_V1_ERROR_COMMIT_BEFORE_FIRST_ACK, "Committed surface before first ack");
            return;
        }

        const auto committedSize = m_surface->m_current.size;
        if (committedSize.x <= 0 || committedSize.y <= 0 || sc<uint32_t>(std::lround(committedSize.x)) != m_ackedWidth ||
            sc<uint32_t>(std::lround(committedSize.y)) != m_ackedHeight) {
            LOG(Log::ERR, "SessionLock committed dimensions {}x{} do not match configured {}x{}", committedSize.x, committedSize.y, m_ackedWidth, m_ackedHeight);
            m_resource->error(EXT_SESSION_LOCK_SURFACE_V1_ERROR_DIMENSIONS_MISMATCH, "Committed dimensions do not match configured output size");
            return;
        }

        if (m_committed)
            m_events.commit.emit();
        else {
            m_surface->map();
            m_events.map.emit();
        }
        m_committed = true;
    });

    m_listeners.surfaceDestroy = m_surface->m_events.destroy.listen([this] {
        LOG(Log::WARN, "SessionLockSurface object remains but surface is being destroyed???");
        m_surface->unmap();
        m_listeners.surfaceCommit.reset();
        m_listeners.surfaceDestroy.reset();
        if (Desktop::focusState()->surface() == m_surface)
            Desktop::focusState()->resetSurfaceFocus();

        m_surface.reset();
    });

    if (m_monitor) {
        PROTO::fractional->sendScale(surface_, m_monitor->m_scale);

        if (m_surface)
            m_surface->enter(m_monitor.lock());

        m_listeners.monitorMode = m_monitor->m_events.modeChanged.listen([this] { sendConfigure(); });
    }

    sendConfigure();
}

CSessionLockSurface::~CSessionLockSurface() {
    if (m_surface && m_surface->m_mapped)
        m_surface->unmap();
    m_listeners.surfaceCommit.reset();
    m_listeners.surfaceDestroy.reset();
    m_events.destroy.emit(); // just in case.
}

void CSessionLockSurface::sendConfigure() {
    if (!m_monitor) {
        LOG(Log::ERR, "sendConfigure: monitor is gone");
        return;
    }

    const auto     SERIAL = Seat::mgr()->nextSerial(Seat::mgr()->seatResourceForClient(m_resource->client()));
    const uint32_t width  = sc<uint32_t>(std::max(0.0, m_monitor->m_size.x));
    const uint32_t height = sc<uint32_t>(std::max(0.0, m_monitor->m_size.y));

    constexpr size_t MAX_PENDING_CONFIGURES = 64;
    if (m_pendingConfigures.size() >= MAX_PENDING_CONFIGURES)
        m_pendingConfigures.pop_front();
    m_pendingConfigures.push_back(SPendingConfigure{.serial = SERIAL, .width = width, .height = height});

    m_resource->sendConfigure(SERIAL, width, height);
}

bool CSessionLockSurface::good() {
    return m_resource->resource();
}

bool CSessionLockSurface::inert() {
    return m_sessionLock.expired();
}

PHLMONITOR CSessionLockSurface::monitor() {
    return m_monitor.lock();
}

SP<CWLSurfaceResource> CSessionLockSurface::surface() {
    return m_surface.lock();
}

CSessionLock::CSessionLock(SP<CExtSessionLockV1> resource_) : m_resource(resource_) {
    if UNLIKELY (!m_resource->resource())
        return;

    m_resource->setDestroy([this](CExtSessionLockV1* r) {
        if (!m_inert) {
            r->error(EXT_SESSION_LOCK_V1_ERROR_INVALID_DESTROY, "Cannot destroy an active session lock; use unlock_and_destroy");
            return;
        }
        PROTO::sessionLock->destroyResource(this);
    });
    m_resource->setOnDestroy([this](CExtSessionLockV1* r) { PROTO::sessionLock->destroyResource(this); });

    m_resource->setGetLockSurface([this](CExtSessionLockV1* r, uint32_t id, wl_resource* surf, wl_resource* output) {
        PROTO::sessionLock->onGetLockSurface(r, id, surf, output);
    });

    m_resource->setUnlockAndDestroy([this](CExtSessionLockV1* r) {
        if (m_inert || !m_lockedSent) {
            r->error(EXT_SESSION_LOCK_V1_ERROR_INVALID_UNLOCK, "Cannot unlock a session lock that has not received locked");
            return;
        }

        PROTO::sessionLock->m_locked = false;

        if (PROTO::lockNotify)
            PROTO::lockNotify->onUnlocked();

        m_events.unlockAndDestroy.emit();

        // if lock tools have hidden it and doesn't restore it, we won't receive a new cursor until the cursorshape protocol gives us one.
        // so set it to left_ptr so the "desktop/wallpaper" doesn't end up missing a cursor until hover over a window sending us a shape.
        if (Pointer::Cursor::visibility())
            Pointer::Cursor::visibility()->requestFromName("left_ptr");

        m_inert = true;
        PROTO::sessionLock->destroyResource(this);
    });
}

CSessionLock::~CSessionLock() {
    m_events.destroyed.emit();
}

void CSessionLock::sendLocked() {
    if (m_inert || m_lockedSent)
        return;

    m_lockedSent = true;
    m_resource->sendLocked();
    if (PROTO::lockNotify)
        PROTO::lockNotify->onLocked();
}

bool CSessionLock::good() {
    return m_resource->resource();
}

wl_client* CSessionLock::client() {
    return m_resource ? m_resource->client() : nullptr;
}

void CSessionLock::sendDenied() {
    if (m_inert)
        return;

    m_inert = true;
    m_resource->sendFinished();
}

CSessionLockProtocol::CSessionLockProtocol(const wl_interface* iface, const int& ver, const std::string& name) : IWaylandProtocol(iface, ver, name) {
    ;
}

void CSessionLockProtocol::bindManager(wl_client* client, void* data, uint32_t ver, uint32_t id) {
    const auto RESOURCE = m_managers.emplace_back(makeUnique<CExtSessionLockManagerV1>(client, ver, id)).get();
    RESOURCE->setOnDestroy([this](CExtSessionLockManagerV1* p) { this->onManagerResourceDestroy(p->resource()); });

    RESOURCE->setDestroy([this](CExtSessionLockManagerV1* pMgr) { this->onManagerResourceDestroy(pMgr->resource()); });
    RESOURCE->setLock([this](CExtSessionLockManagerV1* pMgr, uint32_t id) { this->onLock(pMgr, id); });
}

void CSessionLockProtocol::onManagerResourceDestroy(wl_resource* res) {
    std::erase_if(m_managers, [&](const auto& other) { return other->resource() == res; });
}

void CSessionLockProtocol::destroyResource(CSessionLock* lock) {
    std::erase_if(m_locks, [&](const auto& other) { return other.get() == lock; });
}

void CSessionLockProtocol::destroyResource(CSessionLockSurface* surf) {
    std::erase_if(m_lockSurfaces, [&](const auto& other) { return other.get() == surf; });
}

void CSessionLockProtocol::onLock(CExtSessionLockManagerV1* pMgr, uint32_t id) {

    LOG(Log::DEBUG, "New sessionLock with id {}", id);

    const auto CLIENT   = pMgr->client();
    const auto RESOURCE = m_locks.emplace_back(makeShared<CSessionLock>(makeShared<CExtSessionLockV1>(CLIENT, pMgr->version(), id)));

    if UNLIKELY (!RESOURCE->good()) {
        pMgr->noMemory();
        m_locks.pop_back();
        return;
    }

    m_events.newLock.emit(RESOURCE);

    if (!RESOURCE->m_inert)
        m_locked = true;
}

void CSessionLockProtocol::onGetLockSurface(CExtSessionLockV1* lock, uint32_t id, wl_resource* surface, wl_resource* output) {
    LOG(Log::DEBUG, "New sessionLockSurface with id {}", id);

    SP<CSessionLock> sessionLock;
    for (auto const& l : m_locks) {
        if (l->m_resource.get() == lock) {
            sessionLock = l;
            break;
        }
    }

    auto surfaceRes = makeShared<CExtSessionLockSurfaceV1>(lock->client(), lock->version(), id);
    if UNLIKELY (!surfaceRes->resource()) {
        lock->noMemory();
        return;
    }

    auto makeInertSurface = [&]() {
        m_lockSurfaces.emplace_back(makeShared<CSessionLockSurface>(surfaceRes, nullptr, nullptr, WP<CSessionLock>{}));
    };

    if (!sessionLock || sessionLock->m_inert) {
        LOG(Log::DEBUG, "onGetLockSurface: lock is inert, creating inert lock surface");
        makeInertSurface();
        return;
    }

    auto PSURFACE = surface ? CWLSurfaceResource::fromResource(surface) : nullptr;
    if (!PSURFACE) {
        LOG(Log::ERR, "onGetLockSurface: invalid surface resource");
        makeInertSurface();
        lock->error(EXT_SESSION_LOCK_V1_ERROR_ROLE, "Invalid surface");
        return;
    }

    if (PSURFACE->m_current.buffer || PSURFACE->m_current.texture || PSURFACE->m_pending.buffer) {
        LOG(Log::ERR, "onGetLockSurface: surface already has a buffer attached");
        makeInertSurface();
        lock->error(EXT_SESSION_LOCK_V1_ERROR_ALREADY_CONSTRUCTED, "Surface already has a buffer attached");
        return;
    }

    const bool alreadyLockSurface = std::ranges::any_of(m_lockSurfaces, [&](const auto& existing) { return existing && existing->surface() == PSURFACE; });
    if ((PSURFACE->m_role && PSURFACE->m_role->role() != SURFACE_ROLE_UNASSIGNED) || alreadyLockSurface) {
        LOG(Log::ERR, "onGetLockSurface: surface already has a role");
        makeInertSurface();
        lock->error(EXT_SESSION_LOCK_V1_ERROR_ROLE, "Surface already has a role");
        return;
    }

    auto OUTPUTRES = output ? CWLOutputResource::fromResource(output) : nullptr;
    auto PMONITOR  = OUTPUTRES ? OUTPUTRES->m_monitor.lock() : nullptr;
    if (!PMONITOR) {
        LOG(Log::DEBUG, "onGetLockSurface: output is inert/dead, creating inert lock surface");
        makeInertSurface();
        return;
    }

    const bool duplicateOutput = std::ranges::any_of(m_lockSurfaces, [&](const auto& existing) {
        return existing && !existing->inert() && existing->m_sessionLock.lock() == sessionLock && existing->monitor() == PMONITOR;
    });
    if (duplicateOutput) {
        LOG(Log::ERR, "onGetLockSurface: duplicate output for session lock");
        makeInertSurface();
        lock->error(EXT_SESSION_LOCK_V1_ERROR_DUPLICATE_OUTPUT, "Lock surface already created for this output");
        return;
    }

    const auto RESOURCE = m_lockSurfaces.emplace_back(makeShared<CSessionLockSurface>(surfaceRes, PSURFACE, PMONITOR, sessionLock));
    sessionLock->m_events.newLockSurface.emit(RESOURCE);
}

bool CSessionLockProtocol::isLocked() {
    return m_locked;
}

void CSessionLockProtocol::forceUnlock() {
    m_locked = false;

    for (const auto& l : m_locks) {
        l->sendDenied();
    }

    if (PROTO::lockNotify)
        PROTO::lockNotify->onUnlocked();
}

void CSessionLockProtocol::forceLock() {
    m_locked = true;

    for (const auto& l : m_locks) {
        if (l->m_inert)
            continue;
        l->sendLocked();
    }

    if (PROTO::lockNotify)
        PROTO::lockNotify->onLocked();
}
