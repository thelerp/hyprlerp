#include "LerpBlur.hpp"
#include "../output/Damage.hpp"
#include "SecurityContext.hpp"
#include "../desktop/view/WLSurface.hpp"
#include "../desktop/view/window/Window.hpp"
#include "../desktop/view/window/WindowPresentation.hpp"
#include "../fullscreen/FullscreenController.hpp"
#include "../render/Renderer.hpp"
#include "core/Compositor.hpp"

#include <algorithm>
#include <cmath>
#include <wayland-server.h>

static bool decodeVariant(lerpBlurSurfaceV1Variant v, bool& outDisabled, std::optional<Render::eBlurType>& outVariant) {
    outDisabled = false;
    outVariant.reset();

    switch (v) {
        case LERP_BLUR_SURFACE_V1_VARIANT_DEFAULT: return true;
        case LERP_BLUR_SURFACE_V1_VARIANT_NONE: outDisabled = true; return true;
        case LERP_BLUR_SURFACE_V1_VARIANT_KAWASE: outVariant = Render::eBlurType::BLUR_DUAL_KAWASE; return true;
        case LERP_BLUR_SURFACE_V1_VARIANT_FROST: outVariant = Render::eBlurType::BLUR_FROST; return true;
        case LERP_BLUR_SURFACE_V1_VARIANT_RIPPLE: outVariant = Render::eBlurType::BLUR_RIPPLE; return true;
        case LERP_BLUR_SURFACE_V1_VARIANT_DROPS: outVariant = Render::eBlurType::BLUR_DROPS; return true;
        case LERP_BLUR_SURFACE_V1_VARIANT_WATER: outVariant = Render::eBlurType::BLUR_WATER; return true;
        case LERP_BLUR_SURFACE_V1_VARIANT_FLUID_JAR: outVariant = Render::eBlurType::BLUR_FLUID_JAR; return true;
        case LERP_BLUR_SURFACE_V1_VARIANT_PRISM: outVariant = Render::eBlurType::BLUR_PRISM; return true;
        case LERP_BLUR_SURFACE_V1_VARIANT_HEAT_SHIMMER: outVariant = Render::eBlurType::BLUR_HEAT_SHIMMER; return true;
        case LERP_BLUR_SURFACE_V1_VARIANT_ACRYLIC: outVariant = Render::eBlurType::BLUR_ACRYLIC; return true;
        case LERP_BLUR_SURFACE_V1_VARIANT_AURORA: outVariant = Render::eBlurType::BLUR_AURORA; return true;
        case LERP_BLUR_SURFACE_V1_VARIANT_HAZE: outVariant = Render::eBlurType::BLUR_HAZE; return true;
        case LERP_BLUR_SURFACE_V1_VARIANT_LIQUID: outVariant = Render::eBlurType::BLUR_LIQUID; return true;
        case LERP_BLUR_SURFACE_V1_VARIANT_LIQUID_CLEAR: outVariant = Render::eBlurType::BLUR_LIQUID_CLEAR; return true;
        case LERP_BLUR_SURFACE_V1_VARIANT_LIQUID_CONTROL: outVariant = Render::eBlurType::BLUR_LIQUID_CONTROL; return true;
    }

    return false;
}

static bool decodeMode(lerpBlurSurfaceV1Mode m, Render::eBlurMode& outMode) {
    switch (m) {
        case LERP_BLUR_SURFACE_V1_MODE_NORMAL: outMode = Render::eBlurMode::BLUR_MODE_NORMAL; return true;
        case LERP_BLUR_SURFACE_V1_MODE_MASK: outMode = Render::eBlurMode::BLUR_MODE_MASK; return true;
        case LERP_BLUR_SURFACE_V1_MODE_LIQUID_KEY: outMode = Render::eBlurMode::BLUR_MODE_LIQUID_KEY; return true;
        case LERP_BLUR_SURFACE_V1_MODE_SHAPES: outMode = Render::eBlurMode::BLUR_MODE_SHAPES; return true;
    }

    return false;
}

CLerpBlurSurface::CLerpBlurSurface(CLerpBlurProtocol* proto, SP<CLerpBlurSurfaceV1> resource, SP<CWLSurfaceResource> surface) : m_proto(proto), m_surface(surface) {
    setResource(std::move(resource));
}

CLerpBlurSurface::~CLerpBlurSurface() {
    releaseLiquidKeySlot();
}

bool CLerpBlurSurface::good() const {
    return m_resource && m_resource->resource();
}

bool CLerpBlurSurface::acquireLiquidKeySlot(const wl_client* client) {
    if (m_liquidKeyClient == client && client != nullptr)
        return true;

    if (m_liquidKeyClient != nullptr)
        releaseLiquidKeySlot();

    if (!client || !m_proto)
        return true;

    const bool isSandboxed = PROTO::securityContext && PROTO::securityContext->isClientSandboxed(client);
    if (isSandboxed && m_proto->liquidKeyCountForClient(client) >= CLerpBlurProtocol::MAX_SANDBOXED_LIQUID_KEY_SURFACES) {
        LOG(Log::WARN, "LerpBlur: sandboxed client {:x} exceeded BLUR_MODE_LIQUID_KEY cap ({}), downgrading to BLUR_MODE_NORMAL", rc<uintptr_t>(client),
            CLerpBlurProtocol::MAX_SANDBOXED_LIQUID_KEY_SURFACES);
        return false;
    }

    m_proto->incrementLiquidKeyCount(client);
    m_liquidKeyClient = client;
    return true;
}

void CLerpBlurSurface::releaseLiquidKeySlot() {
    if (!m_liquidKeyClient)
        return;

    if (m_proto)
        m_proto->decrementLiquidKeyCount(m_liquidKeyClient);
    m_liquidKeyClient = nullptr;
}

void CLerpBlurSurface::setResource(SP<CLerpBlurSurfaceV1> resource) {
    m_resource = std::move(resource);

    if UNLIKELY (!m_resource || !m_resource->resource())
        return;

    m_resource->setDestroy([this](CLerpBlurSurfaceV1*) { destroy(); });
    m_resource->setOnDestroy([this](CLerpBlurSurfaceV1*) { destroy(); });

    m_resource->setSetVariant([this](CLerpBlurSurfaceV1*, lerpBlurSurfaceV1Variant variant) {
        if UNLIKELY (!m_surface) {
            m_resource->error(LERP_BLUR_SURFACE_V1_ERROR_SURFACE_DESTROYED, "set_variant called for destroyed wl_surface");
            return;
        }

        bool                             disabled = false;
        std::optional<Render::eBlurType> decoded;
        if UNLIKELY (!decodeVariant(variant, disabled, decoded)) {
            m_resource->error(LERP_BLUR_SURFACE_V1_ERROR_INVALID_VARIANT, "unknown blur variant");
            return;
        }

        m_pendingDisabled = disabled;
        m_pendingVariant  = decoded;
        markPending();
    });

    m_resource->setSetMode([this](CLerpBlurSurfaceV1*, lerpBlurSurfaceV1Mode mode) {
        if UNLIKELY (!m_surface) {
            m_resource->error(LERP_BLUR_SURFACE_V1_ERROR_SURFACE_DESTROYED, "set_mode called for destroyed wl_surface");
            return;
        }

        Render::eBlurMode decoded = Render::eBlurMode::BLUR_MODE_NORMAL;
        if UNLIKELY (!decodeMode(mode, decoded)) {
            m_resource->error(LERP_BLUR_SURFACE_V1_ERROR_INVALID_MODE, "unknown blur mode");
            return;
        }

        m_pendingMode = decoded;
        markPending();
    });

    m_resource->setSetStrength([this](CLerpBlurSurfaceV1*, wl_fixed_t strength) {
        if UNLIKELY (!m_surface) {
            m_resource->error(LERP_BLUR_SURFACE_V1_ERROR_SURFACE_DESTROYED, "set_strength called for destroyed wl_surface");
            return;
        }

        m_pendingStrength = std::clamp(sc<float>(wl_fixed_to_double(strength)), 0.F, 1.F);
        markPending();
    });

    m_resource->setClearShapes([this](CLerpBlurSurfaceV1*) {
        if UNLIKELY (!m_surface) {
            m_resource->error(LERP_BLUR_SURFACE_V1_ERROR_SURFACE_DESTROYED, "clear_shapes called for destroyed wl_surface");
            return;
        }

        m_pendingShapes.clear();
        markPending();
    });

    m_resource->setAddShape([this](CLerpBlurSurfaceV1*, wl_fixed_t x, wl_fixed_t y, wl_fixed_t w, wl_fixed_t h, wl_fixed_t r, wl_fixed_t a) {
        if UNLIKELY (!m_surface) {
            m_resource->error(LERP_BLUR_SURFACE_V1_ERROR_SURFACE_DESTROYED, "add_shape called for destroyed wl_surface");
            return;
        }

        if (m_pendingShapes.size() >= Render::MAX_BLUR_SHAPES)
            return;

        constexpr double MAX_SHAPE_COORD = 32768.0;
        const double     fx              = wl_fixed_to_double(x);
        const double     fy              = wl_fixed_to_double(y);
        const double     fw              = wl_fixed_to_double(w);
        const double     fh              = wl_fixed_to_double(h);
        const float      fa              = std::clamp(sc<float>(wl_fixed_to_double(a)), 0.F, 1.F);
        if (fw <= 0.0 || fh <= 0.0 || fa <= 1e-4F || fx < -MAX_SHAPE_COORD || fx > MAX_SHAPE_COORD || fy < -MAX_SHAPE_COORD || fy > MAX_SHAPE_COORD || fw > MAX_SHAPE_COORD ||
            fh > MAX_SHAPE_COORD)
            return;

        const float maxRadius = sc<float>(0.5 * std::min(fw, fh));
        m_pendingShapes.push_back(Render::SBlurShape{
            .box    = CBox{fx, fy, fw, fh},
            .radius = std::clamp(sc<float>(wl_fixed_to_double(r)), 0.F, maxRadius),
            .alpha  = fa,
        });
        markPending();
    });

    m_resource->setSetCornerRadii([this](CLerpBlurSurfaceV1*, uint32_t tl, uint32_t tr, uint32_t br, uint32_t bl) {
        if UNLIKELY (!m_surface) {
            m_resource->error(LERP_BLUR_SURFACE_V1_ERROR_SURFACE_DESTROYED, "set_corner_radii called for destroyed wl_surface");
            return;
        }

        m_pendingHasCornerRadii = true;
        m_pendingCornerRadii    = {
            std::min(tl, CLerpBlurProtocol::MAX_CORNER_RADIUS),
            std::min(tr, CLerpBlurProtocol::MAX_CORNER_RADIUS),
            std::min(br, CLerpBlurProtocol::MAX_CORNER_RADIUS),
            std::min(bl, CLerpBlurProtocol::MAX_CORNER_RADIUS),
        };
        markPending();
    });

    m_resource->setSetCsdPadding([this](CLerpBlurSurfaceV1*, uint32_t top, uint32_t right, uint32_t bottom, uint32_t left) {
        if UNLIKELY (!m_surface) {
            m_resource->error(LERP_BLUR_SURFACE_V1_ERROR_SURFACE_DESTROYED, "set_csd_padding called for destroyed wl_surface");
            return;
        }

        m_pendingHasCsdPadding = true;
        m_pendingCsdPadding    = {
            std::min(top, CLerpBlurProtocol::MAX_CSD_PADDING),
            std::min(right, CLerpBlurProtocol::MAX_CSD_PADDING),
            std::min(bottom, CLerpBlurProtocol::MAX_CSD_PADDING),
            std::min(left, CLerpBlurProtocol::MAX_CSD_PADDING),
        };
        markPending();
    });

    m_resource->setSetShapeBlend([this](CLerpBlurSurfaceV1*, wl_fixed_t primaryK, wl_fixed_t groupK) {
        if UNLIKELY (!m_surface) {
            m_resource->error(LERP_BLUR_SURFACE_V1_ERROR_SURFACE_DESTROYED, "set_shape_blend called for destroyed wl_surface");
            return;
        }

        constexpr double MAX_BLEND_K = 128.0;
        m_pendingShapeBlend          = {
            std::clamp(wl_fixed_to_double(primaryK), 0.0, MAX_BLEND_K),
            std::clamp(wl_fixed_to_double(groupK), 0.0, MAX_BLEND_K),
        };
        markPending();
    });

    markPending();

    m_listeners.surfaceCommitted = m_surface->m_events.commit.listen([this] { applyCommitted(); });

    m_listeners.surfaceDestroyed = m_surface->m_events.destroy.listen([this] {
        releaseLiquidKeySlot();
        if (!m_resource && m_proto)
            m_proto->destroyBlur(this);
    });
}

void CLerpBlurSurface::applyCommitted() {
    auto hlSurface = Desktop::View::CWLSurface::fromResource(m_surface.lock());

    if (!m_resource) {
        const bool hadCsdPadding  = m_current.hasCsdPadding || (hlSurface && hlSurface->m_backdrop.hasCsdPadding);
        const bool hadCornerRadii = m_current.hasCornerRadii || (hlSurface && hlSurface->m_backdrop.hasCornerRadii);
        releaseLiquidKeySlot();
        m_current = {};

        if (hlSurface) {
            hlSurface->m_backdrop = {};
            const auto window     = Desktop::View::CWindow::fromView(hlSurface->view());
            const bool isMainWin  = window && window->wlSurface() == hlSurface;
            if (hadCsdPadding && isMainWin && !window->backend().isX11() && window->backend().clientDecorated()) {
                if (Fullscreen::controller())
                    window->setCsdContentInset({});
                else
                    window->m_csdContentInset = {};
            }
            if (hadCornerRadii && isMainWin) {
                if (Render::renderer())
                    Monitor::Damage::window(window, true);
                if (window->mapped())
                    window->presentation().updateDecorations();
            } else if (Render::renderer()) {
                if (auto box = hlSurface->getSurfaceBoxGlobal(); box.has_value())
                    Monitor::Damage::box(*box);
            }
        }
        if (m_proto)
            m_proto->destroyBlur(this);
        return;
    }

    const bool needsSyncToHlSurface = hlSurface && !hlSurface->m_backdrop.active;
    if (!m_pendingDirty && m_current.active && !needsSyncToHlSurface)
        return;

    const bool pendingWasDirty = m_pendingDirty;
    m_pendingDirty             = false;

    if (pendingWasDirty || !m_current.active) {
        Render::eBlurMode effectiveMode = m_pendingMode;
        const bool        wantLiquidKey = (m_pendingMode == Render::eBlurMode::BLUR_MODE_LIQUID_KEY && !m_pendingDisabled);
        if (wantLiquidKey) {
            if (!acquireLiquidKeySlot(m_resource->client()))
                effectiveMode = Render::eBlurMode::BLUR_MODE_NORMAL;
        } else {
            releaseLiquidKeySlot();
        }

        m_current.active         = true;
        m_current.disabled       = m_pendingDisabled;
        m_current.variant        = m_pendingVariant;
        m_current.mode           = effectiveMode;
        m_current.strength       = m_pendingStrength;
        m_current.hasCornerRadii = m_pendingHasCornerRadii;
        m_current.cornerRadii    = m_pendingCornerRadii;
        m_current.hasCsdPadding  = m_pendingHasCsdPadding;
        m_current.csdPadding     = m_pendingCsdPadding;
    }

    if (!hlSurface)
        return;

    auto&                                                  bd = hlSurface->m_backdrop;
    std::vector<Desktop::View::CWLSurface::SBackdropShape> nextShapes;
    nextShapes.reserve(m_pendingShapes.size());
    for (const auto& sh : m_pendingShapes)
        nextShapes.push_back({.box = sh.box, .radius = sh.radius, .alpha = sh.alpha});

    const bool propsChanged =
        !bd.active || bd.disabled != m_current.disabled || bd.variant != m_current.variant || bd.mode != m_current.mode || std::abs(bd.strength - m_current.strength) > 1e-4F;
    const bool cornersChanged = bd.hasCornerRadii != m_current.hasCornerRadii || bd.cornerRadii != m_current.cornerRadii;
    const bool paddingChanged = bd.hasCsdPadding != m_current.hasCsdPadding || bd.csdPadding != m_current.csdPadding;
    const bool hintsChanged   = cornersChanged || paddingChanged;
    const bool blendChanged   = std::abs(bd.shapeBlend.x - m_pendingShapeBlend.x) > 1e-3 || std::abs(bd.shapeBlend.y - m_pendingShapeBlend.y) > 1e-3;
    const bool shapesChanged  = bd.shapes != nextShapes || blendChanged;

    if (!propsChanged && !hintsChanged && !shapesChanged)
        return;

    const auto prevShapes = bd.shapes;
    const auto prevBlend  = bd.shapeBlend;

    bd.active         = true;
    bd.disabled       = m_current.disabled;
    bd.variant        = m_current.variant;
    bd.mode           = m_current.mode;
    bd.strength       = m_current.strength;
    bd.hasCornerRadii = m_current.hasCornerRadii;
    bd.cornerRadii    = m_current.cornerRadii;
    bd.hasCsdPadding  = m_current.hasCsdPadding;
    bd.csdPadding     = m_current.csdPadding;
    bd.shapes         = std::move(nextShapes);
    bd.shapeBlend     = m_pendingShapeBlend;
    bd.commitRev++;

    if (bd.mode == Render::eBlurMode::BLUR_MODE_LIQUID_KEY && !bd.disabled) {
        if (!bd.liquidMaskCache)
            bd.liquidMaskCache = makeShared<Render::SLiquidMaskCache>();
    } else if (bd.liquidMaskCache) {
        bd.liquidMaskCache->valid = false;
        bd.liquidMaskCache->finalFB.reset();
        bd.liquidMaskCache.reset();
    }

    if (bd.hasCsdPadding) {
        if (auto window = Desktop::View::CWindow::fromView(hlSurface->view());
            window && window->wlSurface() == hlSurface && !window->backend().isX11() && window->backend().clientDecorated()) {
            const Desktop::View::CWindow::SCsdContentInset inset{
                .left   = sc<double>(bd.csdPadding[3]),
                .top    = sc<double>(bd.csdPadding[0]),
                .right  = sc<double>(bd.csdPadding[1]),
                .bottom = sc<double>(bd.csdPadding[2]),
            };
            window->setSelfFramedCSD(false);
            if (Fullscreen::controller())
                window->setCsdContentInset(inset);
            else
                window->m_csdContentInset = inset;
        }
    }

    bool damagedWindow = false;
    if (cornersChanged) {
        if (auto window = Desktop::View::CWindow::fromView(hlSurface->view()); window && window->wlSurface() == hlSurface) {
            if (Render::renderer()) {
                Monitor::Damage::window(window, true);
                damagedWindow = true;
            }
            if (window->mapped())
                window->presentation().updateDecorations();
        }
    }

    if (!damagedWindow && Render::renderer()) {
        if (auto box = hlSurface->getSurfaceBoxGlobal(); box.has_value()) {
            if (!propsChanged && !hintsChanged && bd.mode == Render::eBlurMode::BLUR_MODE_SHAPES) {
                const double blendPad = std::max({prevBlend.x, prevBlend.y, bd.shapeBlend.x, bd.shapeBlend.y});
                CRegion      dmg;
                for (const auto& sh : prevShapes) {
                    CBox b = sh.box.copy().translate(box->pos()).expand(48.0 + blendPad).intersection(*box);
                    if (b.width > 0.0 && b.height > 0.0)
                        dmg.add(b);
                }
                for (const auto& sh : bd.shapes) {
                    CBox b = sh.box.copy().translate(box->pos()).expand(48.0 + blendPad).intersection(*box);
                    if (b.width > 0.0 && b.height > 0.0)
                        dmg.add(b);
                }
                if (!dmg.empty())
                    Monitor::Damage::region(dmg);
            } else {
                Monitor::Damage::box(*box);
            }
        }
    }
}

void CLerpBlurSurface::markPending() {
    m_pendingDirty = true;
    if (m_surface)
        m_surface->m_pending.updated.bits.backgroundEffect = true;
}

void CLerpBlurSurface::destroy() {
    m_resource.reset();
    m_pendingDisabled       = false;
    m_pendingVariant.reset();
    m_pendingMode           = Render::eBlurMode::BLUR_MODE_NORMAL;
    m_pendingStrength       = 1.F;
    m_pendingShapes.clear();
    m_pendingShapeBlend     = {};
    m_pendingHasCornerRadii = false;
    m_pendingCornerRadii    = {};
    m_pendingHasCsdPadding  = false;
    m_pendingCsdPadding     = {};
    markPending();
    if (!m_surface) {
        releaseLiquidKeySlot();
        if (m_proto)
            m_proto->destroyBlur(this);
    }
}

CLerpBlurProtocol::CLerpBlurProtocol(const wl_interface* iface, const int& ver, const std::string& name) : IWaylandProtocol(iface, ver, name) {
    ;
}

CLerpBlurProtocol::~CLerpBlurProtocol() {
    m_blurs.clear();
    m_managers.clear();
    m_liquidKeyCounts.clear();
}

void CLerpBlurProtocol::bindManager(wl_client* client, void* data, uint32_t ver, uint32_t id) {
    auto manager = m_managers.emplace_back(makeUnique<CLerpBlurManagerV1>(client, ver, id)).get();
    manager->setOnDestroy([this](CLerpBlurManagerV1* m) { destroyManager(m); });
    manager->setDestroy([this](CLerpBlurManagerV1* m) { destroyManager(m); });

    manager->setGetBlur([this](CLerpBlurManagerV1* m, uint32_t id, wl_resource* surface) { getBlur(m, id, CWLSurfaceResource::fromResource(surface)); });
}

std::optional<SLerpBlurState> CLerpBlurProtocol::stateFor(const SP<CWLSurfaceResource>& surface) const {
    if (!surface)
        return std::nullopt;
    const auto IT = m_blurs.find(surface);
    if (IT == m_blurs.end() || !IT->second->m_current.active)
        return std::nullopt;
    return IT->second->m_current;
}

std::optional<std::array<uint32_t, 4>> CLerpBlurProtocol::cornerRadiiFor(const SP<CWLSurfaceResource>& surface) const {
    const auto STATE = stateFor(surface);
    if (!STATE || !STATE->hasCornerRadii)
        return std::nullopt;
    return STATE->cornerRadii;
}

std::optional<std::array<uint32_t, 4>> CLerpBlurProtocol::csdPaddingFor(const SP<CWLSurfaceResource>& surface) const {
    const auto STATE = stateFor(surface);
    if (!STATE || !STATE->hasCsdPadding)
        return std::nullopt;
    return STATE->csdPadding;
}

size_t CLerpBlurProtocol::liquidKeyCountForClient(const wl_client* client) const {
    if (!client)
        return 0;
    const auto IT = m_liquidKeyCounts.find(client);
    return IT == m_liquidKeyCounts.end() ? 0 : IT->second;
}

void CLerpBlurProtocol::incrementLiquidKeyCount(const wl_client* client) {
    if (!client)
        return;
    ++m_liquidKeyCounts[client];
}

void CLerpBlurProtocol::decrementLiquidKeyCount(const wl_client* client) {
    if (!client)
        return;
    const auto IT = m_liquidKeyCounts.find(client);
    if (IT == m_liquidKeyCounts.end())
        return;
    if (IT->second <= 1)
        m_liquidKeyCounts.erase(IT);
    else
        --IT->second;
}

void CLerpBlurProtocol::destroyManager(CLerpBlurManagerV1* manager) {
    std::erase_if(m_managers, [&](const auto& p) { return p.get() == manager; });
}

void CLerpBlurProtocol::destroyBlur(CLerpBlurSurface* blur) {
    if (!blur)
        return;
    if (const auto IT = m_blurs.find(blur->m_surface); IT != m_blurs.end() && IT->second.get() == blur) {
        m_blurs.erase(IT);
        return;
    }
    std::erase_if(m_blurs, [blur](const auto& kv) { return kv.second.get() == blur; });
}

void CLerpBlurProtocol::getBlur(CLerpBlurManagerV1* manager, uint32_t id, SP<CWLSurfaceResource> surface) {
    if UNLIKELY (!surface) {
        manager->error(-1, "Invalid surface");
        return;
    }

    CLerpBlurSurface* blur = nullptr;
    auto              iter = m_blurs.find(surface);

    if (iter != m_blurs.end()) {
        if (iter->second->m_resource) {
            LOG(Log::ERR, "LerpBlur already present for surface {:x}", (uintptr_t)surface.get());
            manager->error(LERP_BLUR_MANAGER_V1_ERROR_BLUR_EXISTS, "LerpBlur already present");
            return;
        }
        iter->second->setResource(makeShared<CLerpBlurSurfaceV1>(manager->client(), manager->version(), id));
        blur = iter->second.get();
    } else {
        blur = m_blurs.emplace(surface, makeUnique<CLerpBlurSurface>(this, makeShared<CLerpBlurSurfaceV1>(manager->client(), manager->version(), id), surface))
                   .first->second.get();
    }

    if UNLIKELY (!blur->good()) {
        manager->noMemory();
        m_blurs.erase(surface);
        return;
    }
}
