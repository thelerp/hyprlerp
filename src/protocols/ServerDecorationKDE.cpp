#include "ServerDecorationKDE.hpp"
#include "core/Compositor.hpp"
#include "../desktop/view/WLSurface.hpp"
#include "../desktop/view/window/Window.hpp"
#include "../event/EventBus.hpp"
#include <ranges>

namespace {
    void notifyKdeDecorationChanged(const SP<CWLSurfaceResource>& surf) {
        if (!surf || !Event::bus())
            return;
        const auto HL = Desktop::View::CWLSurface::fromResource(surf);
        const auto W  = HL ? Desktop::View::CWindow::fromView(HL->view()) : nullptr;
        if (W && W->mapped())
            Event::bus()->m_events.window.updateRules.emit(W);
    }
}

CServerDecorationKDE::CServerDecorationKDE(SP<COrgKdeKwinServerDecoration> resource_, SP<CWLSurfaceResource> surf_) : m_surf(surf_), m_resource(resource_) {
    if UNLIKELY (!good())
        return;

    m_resource->setRelease([this](COrgKdeKwinServerDecoration* pMgr) { PROTO::serverDecorationKDE->destroyResource(this); });
    m_resource->setOnDestroy([this](COrgKdeKwinServerDecoration* pMgr) { PROTO::serverDecorationKDE->destroyResource(this); });
    m_resource->setRequestMode([this](COrgKdeKwinServerDecoration*, uint32_t mode) {
        m_mostRecentlyRequested = mode;

        if (m_requestsSent > 3)
            return; // don't start a tug of war

        auto sendMode = kdeModeOnRequestCSD(mode);
        m_resource->sendMode(sendMode);
        m_mostRecentlySent = sendMode;
        m_requestsSent++;
        notifyKdeDecorationChanged(m_surf);
    });

    auto sendMode = kdeDefaultModeCSD();
    m_resource->sendMode(sendMode);
    m_mostRecentlySent = sendMode;
}

bool CServerDecorationKDE::good() {
    return m_resource->resource();
}

bool CServerDecorationKDE::wantsCSD() const {
    return m_mostRecentlyRequested == ORG_KDE_KWIN_SERVER_DECORATION_MANAGER_MODE_CLIENT;
}

uint32_t CServerDecorationKDE::kdeDefaultModeCSD() {
    return ORG_KDE_KWIN_SERVER_DECORATION_MANAGER_MODE_SERVER;
}

uint32_t CServerDecorationKDE::kdeModeOnRequestCSD(uint32_t modeRequestedByClient) {
    switch (modeRequestedByClient) {
        case ORG_KDE_KWIN_SERVER_DECORATION_MANAGER_MODE_NONE:
        case ORG_KDE_KWIN_SERVER_DECORATION_MANAGER_MODE_CLIENT:
        case ORG_KDE_KWIN_SERVER_DECORATION_MANAGER_MODE_SERVER: return modeRequestedByClient;
        default: return ORG_KDE_KWIN_SERVER_DECORATION_MANAGER_MODE_SERVER;
    }
}

uint32_t CServerDecorationKDE::kdeModeOnReleaseCSD() {
    return kdeDefaultModeCSD();
}

CServerDecorationKDEProtocol::CServerDecorationKDEProtocol(const wl_interface* iface, const int& ver, const std::string& name) : IWaylandProtocol(iface, ver, name) {
    ;
}

void CServerDecorationKDEProtocol::bindManager(wl_client* client, void* data, uint32_t ver, uint32_t id) {
    const auto RESOURCE = m_managers.emplace_back(makeUnique<COrgKdeKwinServerDecorationManager>(client, ver, id)).get();
    RESOURCE->setOnDestroy([this](COrgKdeKwinServerDecorationManager* p) { this->onManagerResourceDestroy(p->resource()); });

    RESOURCE->setCreate([this](COrgKdeKwinServerDecorationManager* pMgr, uint32_t id, wl_resource* pointer) { this->createDecoration(pMgr, id, pointer); });

    RESOURCE->sendDefaultMode(kdeDefaultManagerModeCSD());
}

std::optional<bool> CServerDecorationKDEProtocol::clientDecoratedMode(const SP<CWLSurfaceResource>& surf) const {
    for (const auto& deco : m_decos | std::views::reverse) {
        if (deco->m_surf == surf)
            return deco->m_mostRecentlySent != ORG_KDE_KWIN_SERVER_DECORATION_MANAGER_MODE_SERVER;
    }

    return std::nullopt;
}

uint32_t CServerDecorationKDEProtocol::kdeDefaultManagerModeCSD() {
    return ORG_KDE_KWIN_SERVER_DECORATION_MANAGER_MODE_SERVER;
}

void CServerDecorationKDEProtocol::onManagerResourceDestroy(wl_resource* res) {
    std::erase_if(m_managers, [&](const auto& other) { return other->resource() == res; });
}

void CServerDecorationKDEProtocol::destroyResource(CServerDecorationKDE* hayperlaaaand) {
    const auto surf = hayperlaaaand->m_surf;
    std::erase_if(m_decos, [&](const auto& other) { return other.get() == hayperlaaaand; });
    notifyKdeDecorationChanged(surf);
}

void CServerDecorationKDEProtocol::createDecoration(COrgKdeKwinServerDecorationManager* pMgr, uint32_t id, wl_resource* surf) {
    const auto CLIENT  = pMgr->client();
    const auto SURFACE = CWLSurfaceResource::fromResource(surf);
    const auto RESOURCE =
        WP<CServerDecorationKDE>{m_decos.emplace_back(makeUnique<CServerDecorationKDE>(makeShared<COrgKdeKwinServerDecoration>(CLIENT, pMgr->version(), id), SURFACE))};

    if UNLIKELY (!RESOURCE->good()) {
        pMgr->noMemory();
        m_decos.pop_back();
        return;
    }

    if (SURFACE)
        SURFACE->m_kdeDecoration = RESOURCE;
}
