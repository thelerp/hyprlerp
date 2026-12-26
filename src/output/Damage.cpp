#include "Damage.hpp"
#include "SurfaceDamage.hpp"
#include "../config/ConfigValue.hpp"
#include "../debug/log/Logger.hpp"
#include "../desktop/view/LayerSurface.hpp"
#include "../desktop/view/Subsurface.hpp"
#include "../desktop/view/WLSurface.hpp"
#include "../desktop/view/window/Window.hpp"
#include "../desktop/view/window/WindowEffectsController.hpp"
#include "../desktop/view/window/WindowPresentation.hpp"
#include "../overview/MissionControl.hpp"
#include "../render/OcclusionCull.hpp"
#include "Monitor.hpp"
#include "../protocols/core/Compositor.hpp"
#include "../state/MonitorState.hpp"

using namespace Desktop::View;

void Monitor::Damage::surface(SP<CWLSurfaceResource> pSurface, double x, double y, double scale) {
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
                CRegion surfPx{Render::pixelBoxForLogical(SURFACE_BOX->copy().translate(-m->m_position), m->m_scale)};
                Render::cullOccludedWindowDamage(ownerWindow, m, surfPx);
                if (surfPx.empty())
                    continue;
            }
            m->scheduleFrame(Aquamarine::IOutput::AQ_SCHEDULE_NEEDS_FRAME);
        }
    }

    CRegion damage = WLSURF->computeDamage(computeBox);
    if (cropLocal.has_value())
        damage.intersect(*cropLocal);
    if (damage.empty())
        return;

    if (scale != 1.0)
        damage.scale(scale);

    Vector2D position = {x, y};
    if (const auto SUBSURFACE = Desktop::View::CSubsurface::fromView(WLSURF->view())) {
        const auto PROJECTION = SUBSURFACE->renderScale();
        if (PROJECTION != Vector2D{1, 1}) {
            // Match the window-local offset and size used by CSurfacePassElement.
            position += SUBSURFACE->coordsRelativeToParent() * (PROJECTION - Vector2D{1, 1});
            damage.scale(PROJECTION);
            clipSurfaceDamage(damage, pSurface->m_current.size * PROJECTION);
        }
    }
    auto EXTENTS = damage.getExtents().translate(position);
    if (clipGlobal.has_value()) {
        EXTENTS = EXTENTS.intersection(*clipGlobal);
        if (EXTENTS.empty())
            return;
    }

    for (auto const& m : State::monitorState()->monitors()) {
        if (!m->m_output)
            continue;
        if (ownerWindow && g_pMissionControl && g_pMissionControl->shouldRender(m)) {
            g_pMissionControl->damageWindowSurface(ownerWindow);
            continue;
        }
        if (!EXTENTS.overlaps(m->logicalBox()))
            continue;

        auto pixelDamage = surfaceDamageToPixels(damage, position - m->m_position, m->m_scale);
        if (clipGlobal.has_value())
            pixelDamage.intersect(Render::pixelBoxForLogical(clipGlobal->copy().translate(-m->m_position), m->m_scale));
        if (ownerWindow)
            Render::cullOccludedWindowDamage(ownerWindow, m, pixelDamage);
        if (!pixelDamage.empty())
            m->addDamage(pixelDamage);
    }

    static auto PLOGDAMAGE = CConfigValue<Config::BOOL>("debug:log_damage");

    if (*PLOGDAMAGE)
        LOG(Log::DEBUG, "Damage: Surface (extents): xy: {}, {} wh: {}, {}", EXTENTS.x, EXTENTS.y, EXTENTS.w, EXTENTS.h);
}

void Monitor::Damage::window(PHLWINDOW pWindow, bool forceFull) {
    CBox       windowBox        = pWindow->getFullWindowBoundingBox();
    const auto PWINDOWWORKSPACE = pWindow->presentation().workspace();
    if (PWINDOWWORKSPACE && PWINDOWWORKSPACE->m_renderOffset->isBeingAnimated() && !(pWindow->m_state & WINDOW_STATE_PINNED))
        windowBox.translate(PWINDOWWORKSPACE->m_renderOffset->value());
    windowBox.translate(pWindow->presentation().floatingOffset());
    windowBox = pWindow->effects().transformBoxForDamage(windowBox);

    for (auto const& m : State::monitorState()->monitors()) {
        if (forceFull || pWindow->presentation().visibleOn(m)) { // only damage if window is rendered on monitor
            const CBox fixedDamageBox = Render::pixelBoxForLogical({windowBox.x - m->m_position.x, windowBox.y - m->m_position.y, windowBox.width, windowBox.height}, m->m_scale);
            m->addDamage(fixedDamageBox);
        }
    }

    static auto PLOGDAMAGE = CConfigValue<Config::BOOL>("debug:log_damage");

    if (*PLOGDAMAGE)
        LOG(Log::DEBUG, "Damage: Window ({}): xy: {}, {} wh: {}, {}", pWindow->metadata().title(), windowBox.x, windowBox.y, windowBox.width, windowBox.height);
}

void Monitor::Damage::monitor(PHLMONITOR pMonitor) {
    if (!pMonitor || pMonitor->isMirror())
        return;

    CBox fullBox = {0, 0, INT16_MAX, INT16_MAX};
    pMonitor->addDamage(fullBox);

    static auto PLOGDAMAGE = CConfigValue<Config::BOOL>("debug:log_damage");

    if (*PLOGDAMAGE)
        LOG(Log::DEBUG, "Damage: Monitor {}", pMonitor->m_name);
}

void Monitor::Damage::box(const CBox& box, bool skipFrameSchedule) {
    for (auto const& m : State::monitorState()->monitors()) {
        if (m->isMirror())
            continue; // don't damage mirrors traditionally

        if (!skipFrameSchedule) {
            const CBox monitorBox = Render::pixelBoxForLogical(box.copy().translate(-m->m_position), m->m_scale);
            m->addDamage(monitorBox);
        }
    }

    static auto PLOGDAMAGE = CConfigValue<Config::BOOL>("debug:log_damage");

    if (*PLOGDAMAGE)
        LOG(Log::DEBUG, "Damage: Box: xy: {}, {} wh: {}, {}", box.x, box.y, box.w, box.h);
}

void Monitor::Damage::region(const CRegion& rg) {
    rg.forEachRect([](const auto& RECT) { box(CBox{RECT.x1, RECT.y1, RECT.x2 - RECT.x1, RECT.y2 - RECT.y1}); });
}

void Monitor::Damage::mirrorsWith(PHLMONITOR pMonitor, const CRegion& pRegion) {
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
