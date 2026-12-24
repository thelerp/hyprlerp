#include "Renderer.hpp"
#include "OcclusionCull.hpp"
#include "../desktop/view/Subsurface.hpp"
#include "SurfaceDamage.hpp"
#include "../Compositor.hpp"
#include "../helpers/math/Math.hpp"
#include <algorithm>
#include <aquamarine/backend/DRM.hpp>
#include <aquamarine/output/Output.hpp>
#include <cerrno>
#include <cmath>
#include <cstring>
#include <drm_mode.h>
#include "../config/ConfigValue.hpp"
#include "../config/ConfigManager.hpp"
#include "../overview/MissionControl.hpp"
#include "../desktop/view/window/Window.hpp"
#include "../desktop/view/window/WindowEffectsController.hpp"
#include "../desktop/view/window/WindowPresentation.hpp"
#include "../desktop/view/LayerSurface.hpp"
#include "../protocols/LayerShell.hpp"
#include "../protocols/core/Compositor.hpp"
#include "../protocols/LinuxDMABUF.hpp"
#include "../layout/LayoutManager.hpp"
#include "../layout/algorithm/Algorithm.hpp"
#include "../layout/algorithm/FloatingAlgorithm.hpp"
#include "../layout/space/Space.hpp"
#include "../desktop/DesktopTypes.hpp"
#include "../output/Monitor.hpp"
#include "../state/MonitorState.hpp"
#include "macros.hpp"
#include "pass/SurfacePassElement.hpp"
#include "SceneResources.hpp"
#include "../debug/log/Logger.hpp"
#include "ElementRenderer.hpp"
#include "Framebuffer.hpp"
#include "gl/GLFramebuffer.hpp"
#include "OpenGL.hpp"
#include "Texture.hpp"
#include "../protocols/types/SurfaceState.hpp"
#include "types.hpp"
#include <hyprgraphics/color/Color.hpp>
#include <hyprutils/math/Mat3x3.hpp>
#include <hyprutils/math/Region.hpp>
#include <hyprutils/math/Vector2D.hpp>
#include <hyprutils/memory/SharedPtr.hpp>
#include <hyprutils/memory/UniquePtr.hpp>
#include <optional>
#include <type_traits>
#include <unordered_map>

using namespace Hyprutils::OS;
using namespace Desktop::View;
using namespace Render;


void IHyprRenderer::setSurfaceScanoutMode(SP<CWLSurfaceResource> surface, PHLMONITOR monitor) {
    if (!PROTO::linuxDma)
        return;

    PROTO::linuxDma->updateScanoutTranche(surface, monitor);
}

// taken from Sway.
// this is just too much of a spaghetti for me to understand
static void applyExclusive(CBox& usableArea, uint32_t anchor, int32_t exclusive, uint32_t exclusiveEdge, int32_t marginTop, int32_t marginRight, int32_t marginBottom,
                           int32_t marginLeft) {
    if (exclusive <= 0) {
        return;
    }
    struct {
        uint32_t singular_anchor;
        uint32_t anchor_triplet;
        double*  positive_axis;
        double*  negative_axis;
        int      margin;
    } edges[] = {
        // Top
        {
            .singular_anchor = ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP,
            .anchor_triplet  = ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT | ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP,
            .positive_axis   = &usableArea.y,
            .negative_axis   = &usableArea.height,
            .margin          = marginTop,
        },
        // Bottom
        {
            .singular_anchor = ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM,
            .anchor_triplet  = ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT | ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM,
            .positive_axis   = nullptr,
            .negative_axis   = &usableArea.height,
            .margin          = marginBottom,
        },
        // Left
        {
            .singular_anchor = ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT,
            .anchor_triplet  = ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT | ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM,
            .positive_axis   = &usableArea.x,
            .negative_axis   = &usableArea.width,
            .margin          = marginLeft,
        },
        // Right
        {
            .singular_anchor = ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT,
            .anchor_triplet  = ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT | ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM,
            .positive_axis   = nullptr,
            .negative_axis   = &usableArea.width,
            .margin          = marginRight,
        },
    };
    for (size_t i = 0; i < sizeof(edges) / sizeof(edges[0]); ++i) {
        if ((exclusiveEdge == edges[i].singular_anchor || anchor == edges[i].singular_anchor || anchor == edges[i].anchor_triplet) && exclusive + edges[i].margin > 0) {
            if (edges[i].positive_axis) {
                *edges[i].positive_axis += exclusive + edges[i].margin;
            }
            if (edges[i].negative_axis) {
                *edges[i].negative_axis -= exclusive + edges[i].margin;
            }
            break;
        }
    }
}

void IHyprRenderer::arrangeLayerArray(PHLMONITOR pMonitor, const std::vector<PHLLSREF>& layerSurfaces, bool exclusiveZone, CBox* usableArea) {
    CBox full_area = {pMonitor->m_position.x, pMonitor->m_position.y, pMonitor->m_size.x, pMonitor->m_size.y};

    for (auto const& ls : layerSurfaces) {
        if (!ls || !ls->m_layerSurface || (ls->m_flags & LAYER_FLAG_DEAD))
            continue;

        const auto PLAYER = ls->m_layerSurface;
        const auto PSTATE = &PLAYER->m_current;
        if (exclusiveZone != (PSTATE->exclusive > 0))
            continue;

        CBox bounds;
        if (PSTATE->exclusive == -1)
            bounds = full_area;
        else
            bounds = *usableArea;

        const Vector2D OLDSIZE = {ls->m_geometry.width, ls->m_geometry.height};

        CBox           box = {{}, PSTATE->desiredSize};
        // Horizontal axis
        const uint32_t both_horiz = ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT;
        if (box.width == 0)
            box.x = bounds.x;
        else if ((PSTATE->anchor & both_horiz) == both_horiz)
            box.x = bounds.x + ((bounds.width / 2) - (box.width / 2));
        else if ((PSTATE->anchor & ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT))
            box.x = bounds.x;
        else if ((PSTATE->anchor & ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT))
            box.x = bounds.x + (bounds.width - box.width);
        else
            box.x = bounds.x + ((bounds.width / 2) - (box.width / 2));

        // Vertical axis
        const uint32_t both_vert = ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM;
        if (box.height == 0)
            box.y = bounds.y;
        else if ((PSTATE->anchor & both_vert) == both_vert)
            box.y = bounds.y + ((bounds.height / 2) - (box.height / 2));
        else if ((PSTATE->anchor & ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP))
            box.y = bounds.y;
        else if ((PSTATE->anchor & ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM))
            box.y = bounds.y + (bounds.height - box.height);
        else
            box.y = bounds.y + ((bounds.height / 2) - (box.height / 2));

        // Margin
        if (box.width == 0) {
            box.x += PSTATE->margin.left;
            box.width = bounds.width - (PSTATE->margin.left + PSTATE->margin.right);
        } else if ((PSTATE->anchor & both_horiz) == both_horiz)
            ; // don't apply margins
        else if ((PSTATE->anchor & ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT))
            box.x += PSTATE->margin.left;
        else if ((PSTATE->anchor & ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT))
            box.x -= PSTATE->margin.right;

        if (box.height == 0) {
            box.y += PSTATE->margin.top;
            box.height = bounds.height - (PSTATE->margin.top + PSTATE->margin.bottom);
        } else if ((PSTATE->anchor & both_vert) == both_vert)
            ; // don't apply margins
        else if ((PSTATE->anchor & ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP))
            box.y += PSTATE->margin.top;
        else if ((PSTATE->anchor & ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM))
            box.y -= PSTATE->margin.bottom;

        if (box.width <= 0 || box.height <= 0) {
            LOG(Log::ERR, "LayerSurface {:x} has a negative/zero w/h???", rc<uintptr_t>(ls.get()));
            continue;
        }

        box.round(); // fix rounding errors

        ls->m_geometry = box;

        applyExclusive(*usableArea, PSTATE->anchor, PSTATE->exclusive, PSTATE->exclusiveEdge, PSTATE->margin.top, PSTATE->margin.right, PSTATE->margin.bottom, PSTATE->margin.left);

        if (Vector2D{box.width, box.height} != OLDSIZE)
            ls->m_layerSurface->configure(box.size());

        ls->setBox(box);
    }
}

void IHyprRenderer::arrangeLayersForMonitor(const MONITORID& monitor) {
    const auto PMONITOR = State::monitorState()->query().id(monitor).run();

    if (!PMONITOR || PMONITOR->m_size.x <= 0 || PMONITOR->m_size.y <= 0)
        return;

    const CBox PREV_USABLE_AREA = PMONITOR->logicalBoxMinusReserved();

    // Reset the reserved
    PMONITOR->m_reservedArea.resetType(Desktop::RESERVED_DYNAMIC_TYPE_LS);

    const CBox ORIGINAL_USABLE_AREA = PMONITOR->logicalBoxMinusReserved();
    CBox       usableArea           = ORIGINAL_USABLE_AREA;

    for (auto& la : PMONITOR->m_layerSurfaceLayers) {
        std::ranges::stable_sort(
            la, [](const PHLLSREF& a, const PHLLSREF& b) { return a->m_ruleApplicator->order().valueOrDefault() > b->m_ruleApplicator->order().valueOrDefault(); });
    }

    for (auto const& la : PMONITOR->m_layerSurfaceLayers)
        arrangeLayerArray(PMONITOR, la, true, &usableArea);

    for (auto const& la : PMONITOR->m_layerSurfaceLayers)
        arrangeLayerArray(PMONITOR, la, false, &usableArea);

    PMONITOR->m_reservedArea.addType(Desktop::RESERVED_DYNAMIC_TYPE_LS, Desktop::CReservedArea{ORIGINAL_USABLE_AREA, usableArea});

    const CBox NEW_USABLE_AREA = PMONITOR->logicalBoxMinusReserved();
    if (NEW_USABLE_AREA != PREV_USABLE_AREA) {
        // damage the monitor if can
        damageMonitor(PMONITOR);

        Layout::mgr()->invalidateMonitorGeometries(PMONITOR);
        PMONITOR->clearDirty(Monitor::MONITOR_DIRTY_LAYERS | Monitor::MONITOR_DIRTY_WORKAREA | Monitor::MONITOR_DIRTY_LAYOUT);
    } else {
        PMONITOR->clearDirty(Monitor::MONITOR_DIRTY_LAYERS);
    }
}

void IHyprRenderer::damageSurface(SP<CWLSurfaceResource> pSurface, double x, double y, double scale) {
    if (!pSurface)
        return; // wut?

    const auto WLSURF = Desktop::View::CWLSurface::fromResource(pSurface);
    if (!WLSURF) {
        LOG(Log::ERR, "BUG THIS: No CWLSurface for surface in damageSurface!!!");
        return;
    }

    const auto          SURFACE_BOX = WLSURF->getSurfaceBoxGlobal();
    std::optional<CBox> computeBox  = SURFACE_BOX;
    std::optional<CBox> cropLocal;
    std::optional<CBox> clipGlobal;
    const auto          VIEW        = WLSURF->view();
    const auto          WINDOW      = Desktop::View::CWindow::fromView(VIEW);
    PHLWINDOW           ownerWindow = WINDOW;

    if (WINDOW && !WINDOW->backend().isX11() && pSurface == WINDOW->wlSurface()->resource()) {
        if (const auto CROP = WINDOW->clientGeometryCrop(); CROP.has_value()) {
            computeBox = std::nullopt;
            cropLocal  = CROP;
            clipGlobal = WINDOW->geometricBox(Desktop::View::IGeometric::GEOMETRIC_GOAL);
        } else if (WINDOW->backend().geometry().box.pos() != Vector2D{})
            computeBox = std::nullopt;
    } else if (const auto SUB = Desktop::View::CSubsurface::fromView(VIEW); SUB) {
        if (const auto OWNER = SUB->windowOwner(); OWNER) {
            ownerWindow = OWNER;
            if (OWNER->clientGeometryCrop().has_value())
                clipGlobal = OWNER->getWindowMainSurfaceBox();
        }
    } else if (const auto LAYER = Desktop::View::CLayerSurface::fromView(VIEW); LAYER && pSurface == LAYER->wlSurface()->resource()) {
        if (const auto CLIP = LAYER->commitDamageClipBox(); CLIP.has_value())
            clipGlobal = CLIP;
    }

    // hack: schedule frame events (skip if the entire window is occluded by opaque windows above)
    if (!pSurface->m_current.callbacks.empty() && SURFACE_BOX && !SURFACE_BOX->empty()) {
        const bool keepUnfocused = ownerWindow && ownerWindow->m_ruleApplicator->renderUnfocused().valueOrDefault();
        for (auto const& m : State::monitorState()->monitors()) {
            if (!m->m_output || !SURFACE_BOX->overlaps(m->logicalBox()))
                continue;
            if (ownerWindow && !keepUnfocused) {
                CRegion surfPx{pixelBoxForLogical(SURFACE_BOX->copy().translate(-m->m_position), m->m_scale)};
                cullOccludedWindowDamage(ownerWindow, m, surfPx);
                if (surfPx.empty())
                    continue;
            }
            m->scheduleFrame(Aquamarine::IOutput::AQ_SCHEDULE_NEEDS_FRAME);
        }
    }

    CRegion damageBox = WLSURF->computeDamage(computeBox);
    if (cropLocal.has_value())
        damageBox.intersect(*cropLocal);
    if (damageBox.empty())
        return;

    if (scale != 1.0)
        damageBox.scale(scale);

    Vector2D position = {x, y};
    if (const auto SUBSURFACE = Desktop::View::CSubsurface::fromView(WLSURF->view())) {
        const auto PROJECTION = SUBSURFACE->renderScale();
        if (PROJECTION != Vector2D{1, 1}) {
            // Match the window-local offset and size used by CSurfacePassElement.
            position += SUBSURFACE->coordsRelativeToParent() * (PROJECTION - Vector2D{1, 1});
            damageBox.scale(PROJECTION);
            clipSurfaceDamage(damageBox, pSurface->m_current.size * PROJECTION);
        }
    }
    auto extents = damageBox.getExtents().translate(position);
    if (clipGlobal.has_value()) {
        extents = extents.intersection(*clipGlobal);
        if (extents.empty())
            return;
    }

    for (auto const& m : State::monitorState()->monitors()) {
        if (!m->m_output)
            continue;
        if (ownerWindow && g_pMissionControl && g_pMissionControl->shouldRender(m)) {
            g_pMissionControl->damageWindowSurface(ownerWindow);
            continue;
        }
        if (!extents.overlaps(m->logicalBox()))
            continue;

        auto pixelDamage = surfaceDamageToPixels(damageBox, position - m->m_position, m->m_scale);
        if (clipGlobal.has_value())
            pixelDamage.intersect(pixelBoxForLogical(clipGlobal->copy().translate(-m->m_position), m->m_scale));
        if (ownerWindow)
            cullOccludedWindowDamage(ownerWindow, m, pixelDamage);
        if (!pixelDamage.empty())
            m->addDamage(pixelDamage);
    }

    static auto PLOGDAMAGE = CConfigValue<Config::BOOL>("debug:log_damage");

    if (*PLOGDAMAGE)
        LOG(Log::DEBUG, "Damage: Surface (extents): xy: {}, {} wh: {}, {}", extents.x, extents.y, extents.w, extents.h);
}

void IHyprRenderer::damageWindow(PHLWINDOW pWindow, bool forceFull) {
    CBox       windowBox        = pWindow->getFullWindowBoundingBox();
    const auto PWINDOWWORKSPACE = pWindow->presentation().workspace();
    if (PWINDOWWORKSPACE && PWINDOWWORKSPACE->m_renderOffset->isBeingAnimated() && !(pWindow->m_state & WINDOW_STATE_PINNED))
        windowBox.translate(PWINDOWWORKSPACE->m_renderOffset->value());
    windowBox.translate(pWindow->presentation().floatingOffset());
    windowBox = pWindow->effects().transformBoxForDamage(windowBox);

    for (auto const& m : State::monitorState()->monitors()) {
        if (forceFull || shouldRenderWindow(pWindow, m)) { // only damage if window is rendered on monitor
            CBox fixedDamageBox = {windowBox.x - m->m_position.x, windowBox.y - m->m_position.y, windowBox.width, windowBox.height};
            fixedDamageBox.scale(m->m_scale).round();
            m->addDamage(fixedDamageBox);
        }
    }

    static auto PLOGDAMAGE = CConfigValue<Config::BOOL>("debug:log_damage");

    if (*PLOGDAMAGE)
        LOG(Log::DEBUG, "Damage: Window ({}): xy: {}, {} wh: {}, {}", pWindow->metadata().title(), windowBox.x, windowBox.y, windowBox.width, windowBox.height);
}

void IHyprRenderer::damageMonitor(PHLMONITOR pMonitor) {
    if (!pMonitor || pMonitor->isMirror())
        return;

    CBox damageBox = {0, 0, INT16_MAX, INT16_MAX};
    pMonitor->addDamage(damageBox);

    static auto PLOGDAMAGE = CConfigValue<Config::BOOL>("debug:log_damage");

    if (*PLOGDAMAGE)
        LOG(Log::DEBUG, "Damage: Monitor {}", pMonitor->m_name);
}

void IHyprRenderer::damageBox(const CBox& box, bool skipFrameSchedule) {
    for (auto const& m : State::monitorState()->monitors()) {
        if (m->isMirror())
            continue; // don't damage mirrors traditionally

        if (!skipFrameSchedule) {
            CBox damageBox = box.copy().translate(-m->m_position).scale(m->m_scale).round();
            m->addDamage(damageBox);
        }
    }

    static auto PLOGDAMAGE = CConfigValue<Config::BOOL>("debug:log_damage");

    if (*PLOGDAMAGE)
        LOG(Log::DEBUG, "Damage: Box: xy: {}, {} wh: {}, {}", box.x, box.y, box.w, box.h);
}

void IHyprRenderer::damageBox(const int& x, const int& y, const int& w, const int& h) {
    CBox box = {x, y, w, h};
    damageBox(box);
}

void IHyprRenderer::damageRegion(const CRegion& rg) {
    rg.forEachRect([this](const auto& RECT) { damageBox(RECT.x1, RECT.y1, RECT.x2 - RECT.x1, RECT.y2 - RECT.y1); });
}

void IHyprRenderer::damageMirrorsWith(PHLMONITOR pMonitor, const CRegion& pRegion) {
    for (auto const& mirror : pMonitor->m_mirrors) {
        const auto monitor = mirror.lock();
        if (!monitor)
            continue;

        // transform the damage here, so it won't get clipped by the monitor damage ring
        CRegion transformed{pRegion};

        // we want to transform to the same box as in CHyprOpenGLImpl::renderMirrored
        double scale  = std::min(monitor->m_transformedSize.x / pMonitor->m_transformedSize.x, monitor->m_transformedSize.y / pMonitor->m_transformedSize.y);
        CBox   monbox = {0, 0, pMonitor->m_transformedSize.x * scale, pMonitor->m_transformedSize.y * scale};
        monbox.x      = (monitor->m_transformedSize.x - monbox.w) / 2;
        monbox.y      = (monitor->m_transformedSize.y - monbox.h) / 2;

        transformed.scale(scale);
        transformed.translate(Vector2D(monbox.x, monbox.y));

        monitor->addDamage(transformed);
        monitor->scheduleFrame(Aquamarine::IOutput::AQ_SCHEDULE_DAMAGE);
    }
}
