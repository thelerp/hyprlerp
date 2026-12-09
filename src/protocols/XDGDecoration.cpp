#include "XDGDecoration.hpp"
#include "XDGShell.hpp"
#include "../desktop/view/WLSurface.hpp"
#include "../desktop/view/window/Window.hpp"
#include "../event/EventBus.hpp"
#include <algorithm>

namespace {
    void notifyDecorationModeChanged(const WP<CXDGToplevelResource>& toplevelRef) {
        if (!Event::bus())
            return;
        const auto TOPLEVEL = toplevelRef.lock();
        if (!TOPLEVEL || !TOPLEVEL->m_owner || !TOPLEVEL->m_owner->m_surface)
            return;
        const auto HL = Desktop::View::CWLSurface::fromResource(TOPLEVEL->m_owner->m_surface.lock());
        const auto W  = HL ? Desktop::View::CWindow::fromView(HL->view()) : nullptr;
        if (W && W->mapped())
            Event::bus()->m_events.window.updateRules.emit(W);
    }
}

CXDGDecoration::CXDGDecoration(SP<CZxdgToplevelDecorationV1> resource_, wl_resource* toplevel) :
    m_resource(resource_), m_toplevelResource(toplevel), m_toplevel(CXDGToplevelResource::fromResource(toplevel)) {
    if UNLIKELY (!m_resource->resource())
        return;

    m_resource->setDestroy([this](CZxdgToplevelDecorationV1* pMgr) { PROTO::xdgDecoration->destroyDecoration(this); });
    m_resource->setOnDestroy([this](CZxdgToplevelDecorationV1* pMgr) { PROTO::xdgDecoration->destroyDecoration(this); });

    m_resource->setSetMode([this](CZxdgToplevelDecorationV1*, zxdgToplevelDecorationV1Mode mode) {
        std::string modeString;
        switch (mode) {
            case ZXDG_TOPLEVEL_DECORATION_V1_MODE_CLIENT_SIDE: modeString = "MODE_CLIENT_SIDE"; break;
            case ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE: modeString = "MODE_SERVER_SIDE"; break;
            default: modeString = "INVALID"; break;
        }

        auto sendMode = xdgModeOnRequestCSD(mode);
        LOG(Log::DEBUG, "setMode: {}. Sending {} as reply.", modeString, sendMode == ZXDG_TOPLEVEL_DECORATION_V1_MODE_CLIENT_SIDE ? "MODE_CLIENT_SIDE" : "MODE_SERVER_SIDE");
        m_resource->sendConfigure(sendMode);
        mostRecentlySent      = sendMode;
        mostRecentlyRequested = mode;

        if (const auto TOPLEVEL = m_toplevel.lock(); TOPLEVEL && TOPLEVEL->m_owner)
            TOPLEVEL->m_owner->scheduleConfigure();
        notifyDecorationModeChanged(m_toplevel);
    });

    m_resource->setUnsetMode([this](CZxdgToplevelDecorationV1*) {
        LOG(Log::DEBUG, "unsetMode. Sending MODE_SERVER_SIDE.");
        auto sendMode = xdgModeOnReleaseCSD();
        m_resource->sendConfigure(sendMode);
        mostRecentlySent      = sendMode;
        mostRecentlyRequested = 0;

        if (const auto TOPLEVEL = m_toplevel.lock(); TOPLEVEL && TOPLEVEL->m_owner)
            TOPLEVEL->m_owner->scheduleConfigure();
        notifyDecorationModeChanged(m_toplevel);
    });

    auto sendMode = xdgDefaultModeCSD();
    m_resource->sendConfigure(sendMode);
    mostRecentlySent = sendMode;
}

zxdgToplevelDecorationV1Mode CXDGDecoration::xdgDefaultModeCSD() {
    return ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE;
}

zxdgToplevelDecorationV1Mode CXDGDecoration::xdgModeOnRequestCSD(uint32_t modeRequestedByClient) {
    if (modeRequestedByClient == ZXDG_TOPLEVEL_DECORATION_V1_MODE_CLIENT_SIDE)
        return ZXDG_TOPLEVEL_DECORATION_V1_MODE_CLIENT_SIDE;

    return ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE;
}

zxdgToplevelDecorationV1Mode CXDGDecoration::xdgModeOnReleaseCSD() {
    return xdgDefaultModeCSD();
}

bool CXDGDecoration::good() {
    return m_resource->resource();
}

bool CXDGDecoration::wantsCSD() const {
    return mostRecentlyRequested == ZXDG_TOPLEVEL_DECORATION_V1_MODE_CLIENT_SIDE;
}

wl_resource* CXDGDecoration::toplevelResource() {
    return m_toplevelResource;
}

CXDGDecorationProtocol::CXDGDecorationProtocol(const wl_interface* iface, const int& ver, const std::string& name) : IWaylandProtocol(iface, ver, name) {
    ;
}

void CXDGDecorationProtocol::bindManager(wl_client* client, void* data, uint32_t ver, uint32_t id) {
    const auto RESOURCE = m_managers.emplace_back(makeUnique<CZxdgDecorationManagerV1>(client, ver, id)).get();
    RESOURCE->setOnDestroy([this](CZxdgDecorationManagerV1* p) { this->onManagerResourceDestroy(p->resource()); });

    RESOURCE->setDestroy([this](CZxdgDecorationManagerV1* pMgr) { this->onManagerResourceDestroy(pMgr->resource()); });
    RESOURCE->setGetToplevelDecoration([this](CZxdgDecorationManagerV1* pMgr, uint32_t id, wl_resource* xdgToplevel) { this->onGetDecoration(pMgr, id, xdgToplevel); });
}

void CXDGDecorationProtocol::onManagerResourceDestroy(wl_resource* res) {
    std::erase_if(m_managers, [&](const auto& other) { return other->resource() == res; });
}

void CXDGDecorationProtocol::destroyDecoration(CXDGDecoration* decoration) {
    const auto toplevel = decoration->toplevel();
    m_decorations.erase(decoration->toplevelResource());
    notifyDecorationModeChanged(toplevel);
}

std::optional<bool> CXDGDecorationProtocol::clientDecoratedMode(wl_resource* xdgToplevel) const {
    const auto IT = m_decorations.find(xdgToplevel);
    if (IT == m_decorations.end())
        return std::nullopt;

    return IT->second->mostRecentlySent == ZXDG_TOPLEVEL_DECORATION_V1_MODE_CLIENT_SIDE;
}

void CXDGDecorationProtocol::onGetDecoration(CZxdgDecorationManagerV1* pMgr, uint32_t id, wl_resource* xdgToplevel) {
    if UNLIKELY (m_decorations.contains(xdgToplevel)) {
        pMgr->error(ZXDG_TOPLEVEL_DECORATION_V1_ERROR_ALREADY_CONSTRUCTED, "Decoration object already exists");
        return;
    }

    const auto CLIENT   = pMgr->client();
    const auto RESOURCE = WP<CXDGDecoration>{
        m_decorations.emplace(xdgToplevel, makeUnique<CXDGDecoration>(makeShared<CZxdgToplevelDecorationV1>(CLIENT, pMgr->version(), id), xdgToplevel)).first->second};

    if UNLIKELY (!RESOURCE->good()) {
        pMgr->noMemory();
        m_decorations.erase(xdgToplevel);
        return;
    }

    if (const auto TOPLEVEL = CXDGToplevelResource::fromResource(xdgToplevel); TOPLEVEL)
        TOPLEVEL->m_decoration = RESOURCE;
}
