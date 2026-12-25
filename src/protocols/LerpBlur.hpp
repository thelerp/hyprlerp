#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <unordered_map>
#include <vector>
#include "WaylandProtocol.hpp"
#include "lerp-blur-v1.hpp"
#include "../helpers/signal/Signal.hpp"
#include "../render/blur/Provider.hpp"

class CWLSurfaceResource;
class CLerpBlurProtocol;

struct SLerpBlurState {
    bool                             active         = false;
    bool                             disabled       = false;
    std::optional<Render::eBlurType> variant;
    Render::eBlurMode                mode           = Render::eBlurMode::BLUR_MODE_NORMAL;
    float                            strength       = 1.F;
    bool                             hasCornerRadii = false;
    std::array<uint32_t, 4>          cornerRadii    = {}; // tl, tr, br, bl
    bool                             hasCsdPadding  = false;
    std::array<uint32_t, 4>          csdPadding     = {}; // top, right, bottom, left
};

class CLerpBlurSurface {
  public:
    CLerpBlurSurface(CLerpBlurProtocol* proto, SP<CLerpBlurSurfaceV1> resource, SP<CWLSurfaceResource> surface);
    ~CLerpBlurSurface();

    bool good() const;
    void setResource(SP<CLerpBlurSurfaceV1> resource);

  private:
    CLerpBlurProtocol*               m_proto = nullptr;
    SP<CLerpBlurSurfaceV1>           m_resource;
    WP<CWLSurfaceResource>           m_surface;

    bool                             m_pendingDisabled       = false;
    std::optional<Render::eBlurType> m_pendingVariant;
    Render::eBlurMode                m_pendingMode           = Render::eBlurMode::BLUR_MODE_NORMAL;
    float                            m_pendingStrength       = 1.F;
    std::vector<Render::SBlurShape>  m_pendingShapes;
    Vector2D                         m_pendingShapeBlend     = {};
    bool                             m_pendingHasCornerRadii = false;
    std::array<uint32_t, 4>          m_pendingCornerRadii    = {};
    bool                             m_pendingHasCsdPadding  = false;
    std::array<uint32_t, 4>          m_pendingCsdPadding     = {};
    bool                             m_pendingDirty          = true;

    SLerpBlurState                   m_current;
    const wl_client*                 m_liquidKeyClient = nullptr;

    void                             destroy();
    void                             markPending();
    void                             applyCommitted();
    bool                             acquireLiquidKeySlot(const wl_client* client);
    void                             releaseLiquidKeySlot();

    struct {
        CHyprSignalListener surfaceCommitted;
        CHyprSignalListener surfaceDestroyed;
    } m_listeners;

    friend class CLerpBlurProtocol;
};

class CLerpBlurProtocol : public IWaylandProtocol {
  public:
    static constexpr uint32_t MAX_CORNER_RADIUS                 = 1024;
    static constexpr uint32_t MAX_CSD_PADDING                   = 512;
    static constexpr size_t   MAX_SANDBOXED_LIQUID_KEY_SURFACES = 4;

    CLerpBlurProtocol(const wl_interface* iface, const int& ver, const std::string& name);
    ~CLerpBlurProtocol() override;

    virtual void                           bindManager(wl_client* client, void* data, uint32_t ver, uint32_t id);

    std::optional<SLerpBlurState>          stateFor(const SP<CWLSurfaceResource>& surface) const;
    std::optional<std::array<uint32_t, 4>> cornerRadiiFor(const SP<CWLSurfaceResource>& surface) const;
    std::optional<std::array<uint32_t, 4>> csdPaddingFor(const SP<CWLSurfaceResource>& surface) const;
    size_t                                 liquidKeyCountForClient(const wl_client* client) const;

  private:
    void                                                             destroyManager(CLerpBlurManagerV1* res);
    void                                                             destroyBlur(CLerpBlurSurface* blur);
    void                                                             getBlur(CLerpBlurManagerV1* manager, uint32_t id, SP<CWLSurfaceResource> surface);
    void                                                             incrementLiquidKeyCount(const wl_client* client);
    void                                                             decrementLiquidKeyCount(const wl_client* client);

    std::unordered_map<const wl_client*, size_t>                     m_liquidKeyCounts;
    std::vector<UP<CLerpBlurManagerV1>>                              m_managers;
    std::unordered_map<WP<CWLSurfaceResource>, UP<CLerpBlurSurface>> m_blurs;

    friend class CLerpBlurSurface;
};

namespace PROTO {
    inline UP<CLerpBlurProtocol> lerpBlur;
}
