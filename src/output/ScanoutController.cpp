#include "ScanoutController.hpp"
#include "Monitor.hpp"
#include "MonitorColorController.hpp"
#include "MonitorFrameScheduler.hpp"
#include "MonitorWindowTransaction.hpp"
#include "OutputCommitCoordinator.hpp"
#include "../config/ConfigValue.hpp"
#include "../debug/log/Logger.hpp"
#include "../desktop/state/FadingOutState.hpp"
#include "../desktop/state/FocusState.hpp"
#include "../desktop/state/WindowState.hpp"
#include "../desktop/view/LayerSurface.hpp"
#include "../desktop/view/Popup.hpp"
#include "../desktop/view/window/Window.hpp"
#include "../desktop/view/window/WindowEffectsController.hpp"
#include "../desktop/view/window/WindowPresentation.hpp"
#include "../errorOverlay/Overlay.hpp"
#include "../fullscreen/FullscreenController.hpp"
#include "../helpers/Format.hpp"
#include "../helpers/cm/ColorManagement.hpp"
#include "../helpers/math/Math.hpp"
#include "../helpers/time/Time.hpp"
#include "../macros.hpp"
#include "../notification/NotificationOverlay.hpp"
#include "../overview/MissionControl.hpp"
#include "../pointer/PointerManager.hpp"
#include "../protocols/ColorManagement.hpp"
#include "../protocols/LayerShell.hpp"
#include "../protocols/PresentationTime.hpp"
#include "../protocols/core/Compositor.hpp"
#include "../protocols/core/DataDevice.hpp"
#include "../protocols/core/Subcompositor.hpp"
#include "../render/Renderer.hpp"
#include "../screenshare/ScreenshareManager.hpp"
#include "../sessionLock/SessionLockManager.hpp"

#include <aquamarine/output/Output.hpp>
#include <drm_fourcc.h>
#include <hyprutils/utils/ScopeGuard.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <ranges>
#include <utility>
#include <vector>

#ifdef __linux__
#include <linux/sync_file.h>
#include <sys/ioctl.h>
#endif

using namespace Hyprutils::Utils;
using namespace Hyprutils::OS;
using enum NContentType::eContentType;
using namespace NColorManagement;
using namespace Desktop::View;
using namespace Monitor;

bool Monitor::isScanoutFormatModifierSupported(std::span<const Aquamarine::SDRMFormat> formats, uint32_t drmFormat, uint64_t modifier) {
    for (const auto& fmt : formats) {
        if (fmt.drmFormat != drmFormat)
            continue;

        if (modifier == DRM_FORMAT_MOD_INVALID)
            return true;

        if (std::ranges::contains(fmt.modifiers, modifier))
            return true;
    }

    return false;
}

std::optional<SScanoutPlaneBoxes> Monitor::computeScanoutPlaneBoxes(const SScanoutPlaneBoxesInput& in) {
    if (in.bufferSize.x < 1.0 || in.bufferSize.y < 1.0 || in.monitorPixelSize.x < 1.0 || in.monitorPixelSize.y < 1.0 || in.monitorLogicalSize.x <= 0.0 ||
        in.monitorLogicalSize.y <= 0.0 || in.monitorScale <= 0.F)
        return std::nullopt;

    if (in.logicalDstBox.width <= 0.0 || in.logicalDstBox.height <= 0.0)
        return std::nullopt;

    constexpr double EPS = 1e-2;
    if (in.logicalDstBox.x < -EPS || in.logicalDstBox.y < -EPS || in.logicalDstBox.x + in.logicalDstBox.width > in.monitorLogicalSize.x + EPS ||
        in.logicalDstBox.y + in.logicalDstBox.height > in.monitorLogicalSize.y + EPS)
        return std::nullopt;

    CBox src;
    if (in.hasViewportSource) {
        if (in.viewportSource.width <= 0.0 || in.viewportSource.height <= 0.0)
            return std::nullopt;

        src                = in.viewportSource;
        const Vector2D trc = (in.surfaceTransform % 2 == 1) ? Vector2D{in.bufferSize.y, in.bufferSize.x} : in.bufferSize;
        src.scale(std::max(1, in.bufferScale));
        src.transform(Math::wlTransformToHyprutils(Math::invertTransform(in.surfaceTransform)), trc.x, trc.y);
    } else {
        src = CBox{{}, in.bufferSize};
    }

    const double sx0 = std::clamp(src.x, 0.0, in.bufferSize.x);
    const double sy0 = std::clamp(src.y, 0.0, in.bufferSize.y);
    const double sx1 = std::clamp(src.x + src.width, sx0, in.bufferSize.x);
    const double sy1 = std::clamp(src.y + src.height, sy0, in.bufferSize.y);
    src              = CBox{sx0, sy0, sx1 - sx0, sy1 - sy0};
    if (src.width < 1e-3 || src.height < 1e-3)
        return std::nullopt;

    CBox       dst;
    const bool coversFullMonitor = std::abs(in.logicalDstBox.x) <= EPS && std::abs(in.logicalDstBox.y) <= EPS &&
        std::abs(in.logicalDstBox.width - in.monitorLogicalSize.x) <= EPS && std::abs(in.logicalDstBox.height - in.monitorLogicalSize.y) <= EPS;

    if (coversFullMonitor) {
        dst = CBox{{}, in.monitorPixelSize};
    } else {
        dst = in.logicalDstBox;
        dst.scale(in.monitorScale);
        dst.round();
        const Vector2D transformedSize = (in.monitorTransform % 2 == 1) ? Vector2D{in.monitorPixelSize.y, in.monitorPixelSize.x} : in.monitorPixelSize;
        dst.transform(Math::wlTransformToHyprutils(Math::invertTransform(in.monitorTransform)), transformedSize.x, transformedSize.y);

        const double dx0 = std::clamp(std::round(dst.x), 0.0, in.monitorPixelSize.x);
        const double dy0 = std::clamp(std::round(dst.y), 0.0, in.monitorPixelSize.y);
        const double dx1 = std::clamp(std::round(dst.x + dst.width), dx0, in.monitorPixelSize.x);
        const double dy1 = std::clamp(std::round(dst.y + dst.height), dy0, in.monitorPixelSize.y);
        dst              = CBox{dx0, dy0, dx1 - dx0, dy1 - dy0};
        if (dst.width < 1.0 || dst.height < 1.0)
            return std::nullopt;
    }

    const bool fullSrc =
        DELTALESSTHAN(src.x, 0.0, 1e-3) && DELTALESSTHAN(src.y, 0.0, 1e-3) && DELTALESSTHAN(src.width, in.bufferSize.x, 1e-3) && DELTALESSTHAN(src.height, in.bufferSize.y, 1e-3);
    const bool fullDst = DELTALESSTHAN(dst.x, 0.0, 1e-3) && DELTALESSTHAN(dst.y, 0.0, 1e-3) && DELTALESSTHAN(dst.width, in.monitorPixelSize.x, 1e-3) &&
        DELTALESSTHAN(dst.height, in.monitorPixelSize.y, 1e-3);
    const bool sameSize = DELTALESSTHAN(in.bufferSize.x, in.monitorPixelSize.x, 1e-3) && DELTALESSTHAN(in.bufferSize.y, in.monitorPixelSize.y, 1e-3);

    return SScanoutPlaneBoxes{
        .srcBox = src,
        .dstBox = dst,
        .custom = !fullSrc || !fullDst || !sameSize,
    };
}

#ifdef AQUAMARINE_HAS_OVERLAY_PLANES
bool Monitor::boxIntersectsRoundedCorners(const CBox& innerBox, const CBox& outerBox, const Math::SCornerRadii& radii) {
    if (!radii.isRounded() || outerBox.empty() || innerBox.empty())
        return false;

    constexpr double EPS = 0.5;
    if (innerBox.x < outerBox.x - EPS || innerBox.y < outerBox.y - EPS || innerBox.x + innerBox.width > outerBox.x + outerBox.width + EPS ||
        innerBox.y + innerBox.height > outerBox.y + outerBox.height + EPS)
        return true;

    const auto r          = radii.clamped(outerBox.size());
    const auto hitsCorner = [&](double cx, double cy, double rad) {
        if (rad <= 0.0)
            return false;
        const double pad = rad + EPS;
        return CBox{cx, cy, pad, pad}.overlaps(innerBox);
    };

    return hitsCorner(outerBox.x, outerBox.y, r.topLeft) || hitsCorner(outerBox.x + outerBox.width - (r.topRight + EPS), outerBox.y, r.topRight) ||
        hitsCorner(outerBox.x + outerBox.width - (r.bottomRight + EPS), outerBox.y + outerBox.height - (r.bottomRight + EPS), r.bottomRight) ||
        hitsCorner(outerBox.x, outerBox.y + outerBox.height - (r.bottomLeft + EPS), r.bottomLeft);
}

bool Monitor::isOverlayCandidateEligible(const SOverlayEligibilityInput& in) {
    return in.configEnabled && in.hasOverlayPlanes && in.monitorEnabled && in.dpmsOn && !in.isMirror && !in.hasMirrors && !in.directScanoutActive && !in.sessionLocked &&
        !in.overviewActive && !in.outputCaptured && !in.multiGpu && !in.softwareCursor && !in.screenShaderActive && !in.hasRoundedCorners && !in.occluded && !in.hasEffectsOrBlur &&
        !in.hasPopups && in.opaque && in.isDmaBuf && in.formatSupported && in.transformMatches && in.colorManagementOk && in.insideMonitorBounds;
}

bool Monitor::selectOverlayCandidate(CMonitor& monitor) {
    return monitor.m_scanout.selectOverlayCandidate();
}
#endif

CScanoutController::CScanoutController(CMonitor& monitor) : m_monitor(monitor) {
    ;
}

uint16_t CScanoutController::isDSBlocked(bool full) {
    uint16_t    reasons        = 0;
    static auto PDIRECTSCANOUT = CConfigValue<Config::INTEGER>("render:direct_scanout");
    static auto PNONSHADER     = CConfigValue<Config::INTEGER>("render:non_shader_cm");
    const auto  PWORKSPACE     = m_monitor.m_activeWorkspace;

    if (m_monitor.m_windowTransaction && m_monitor.m_windowTransaction->hasPendingPresentation()) {
        reasons |= CMonitor::DS_BLOCK_TRANSFORM;
        if (!full)
            return reasons;
    }

    // Fast reject for the hot render path; full=true callers still collect
    // the remaining blockers for hyprctl/debug output below.
    if (!canAttemptDirectScanoutFast()) {
        reasons |= CMonitor::DS_BLOCK_CANDIDATE;
        if (!full)
            return reasons;
    }

    if (*PDIRECTSCANOUT == 0) {
        reasons |= CMonitor::DS_BLOCK_USER;
        if (!full)
            return reasons;
    }

    if (*PDIRECTSCANOUT == 2) {
        const auto FSWINDOW = Fullscreen::controller()->getFullscreenWindow(m_monitor.m_self.lock());

        if (!PWORKSPACE || !FSWINDOW || Fullscreen::controller()->getFullscreenModes(FSWINDOW).internal != Fullscreen::FSMODE_FULLSCREEN) {
            reasons |= CMonitor::DS_BLOCK_WINDOWED;
            if (!full)
                return reasons;
        } else if (FSWINDOW->getContentType() != CONTENT_TYPE_GAME) {
            reasons |= CMonitor::DS_BLOCK_CONTENT;
            if (!full)
                return reasons;
        }
    }

    if (!m_monitor.m_mirrors.empty() || m_monitor.isMirror()) {
        reasons |= CMonitor::DS_BLOCK_MIRROR;
        if (!full)
            return reasons;
    }

    if (Screenshare::mgr()->isOutputDSBlocked(m_monitor.m_self.lock())) {
        reasons |= CMonitor::DS_BLOCK_RECORD;
        if (!full)
            return reasons;
    }

    if (Pointer::mgr()->needsSoftwareCursorOn(m_monitor.m_self.lock())) {
        reasons |= CMonitor::DS_BLOCK_SW;
        if (!full)
            return reasons;
    }

    const auto PCANDIDATE = m_monitor.m_solitaryClient.lock();
    if (!PCANDIDATE) {
        reasons |= CMonitor::DS_BLOCK_CANDIDATE;
        return reasons;
    }

    if (PCANDIDATE->effects().blocksDirectScanout()) {
        reasons |= CMonitor::DS_BLOCK_TRANSFORM;
        if (!full)
            return reasons;
    }

    if (PCANDIDATE->m_ruleApplicator->noScreenShare().valueOrDefault() && Screenshare::mgr()->isOutputBeingCaptured(m_monitor.m_self.lock())) {
        reasons |= CMonitor::DS_BLOCK_NO_SCREEN_SHARE;
        if (!full)
            return reasons;
    }

    const auto PSURFACE = PCANDIDATE->getSolitaryResource();
    if (!PSURFACE || !PSURFACE->m_current.texture || !PSURFACE->m_current.buffer) {
        reasons |= CMonitor::DS_BLOCK_SURFACE;
        return reasons;
    }

#ifdef AQUAMARINE_HAS_PLANE_BOXES
    if (PSURFACE->m_current.transform != m_monitor.m_transform || PSURFACE->m_current.bufferSize.x < 1 || PSURFACE->m_current.bufferSize.y < 1 ||
        !computeScanoutBoxesForSurface(PCANDIDATE, PSURFACE).has_value()) {
        reasons |= CMonitor::DS_BLOCK_TRANSFORM;
        if (!full)
            return reasons;
    }
#else
    if (PSURFACE->m_current.bufferSize != m_monitor.m_pixelSize || PSURFACE->m_current.transform != m_monitor.m_transform) {
        reasons |= CMonitor::DS_BLOCK_TRANSFORM;
        if (!full)
            return reasons;
    }
#endif

    const auto params = PSURFACE->m_current.buffer->dmabuf();
    if (!params.success || !PSURFACE->m_current.texture->isDMA()) {
        reasons |= CMonitor::DS_BLOCK_DMA;
        if (!full)
            return reasons;
    } else if (NFormatUtils::isFormatYUV(params.format)) {
        const auto renderFormats = m_monitor.m_output ? m_monitor.m_output->getRenderFormats() : std::vector<Aquamarine::SDRMFormat>{};
        if (!isScanoutFormatModifierSupported(renderFormats, params.format, DRM_FORMAT_MOD_INVALID)) {
            reasons |= CMonitor::DS_BLOCK_DMA;
            if (!full)
                return reasons;
        }
    }

    const auto& CM           = PSURFACE->m_colorManagement;
    const bool  surfaceIsHDR = CM.valid() && CM->isHDR();

    if (CM.valid() && !CM->isScanoutable())
        reasons |= CMonitor::DS_BLOCK_CM; // block content the display can't decode
    else if (surfaceIsHDR != m_monitor.inHDR())
        reasons |= CMonitor::DS_BLOCK_CM; // block content that doesn't match the monitor's mode
    else if (*PNONSHADER != CM_NS_IGNORE) {
        if (!surfaceIsHDR && m_monitor.needsCM() && !m_monitor.canNoShaderCM(true))
            reasons |= CMonitor::DS_BLOCK_CM; // block SDR that needs CM while non-shader CM isn't available
        else if (surfaceIsHDR && CM->imageDescription().getPrimaries() != NColorPrimaries::BT2020)
            reasons |= CMonitor::DS_BLOCK_CM; // block HDR with primaries other than the signalled ones
    }

    return reasons;
}

std::optional<SScanoutPlaneBoxes> CScanoutController::computeScanoutBoxesForSurface(const PHLWINDOW& candidate, const SP<CWLSurfaceResource>& surface) const {
    if (!candidate || !surface)
        return std::nullopt;

    const Vector2D winLocalPos = candidate->position(Desktop::View::IGeometric::GEOMETRIC_CURRENT) - m_monitor.m_position;
    CBox           logicalDstBox;

    if (!candidate->wlSurface() || surface == candidate->wlSurface()->resource()) {
        logicalDstBox = CBox{winLocalPos, candidate->size(Desktop::View::IGeometric::GEOMETRIC_CURRENT)};
    } else {
        Vector2D subPos;
        bool     foundSub = false;
        if (surface->m_role && surface->m_role->role() == SURFACE_ROLE_SUBSURFACE) {
            if (const auto subRole = dynamicPointerCast<CSubsurfaceRole>(surface->m_role); subRole && subRole->m_subsurface) {
                subPos   = subRole->m_subsurface->posRelativeToParent();
                foundSub = true;
            }
        }
        if (!foundSub && candidate->wlSurface()->resource()) {
            for (const auto& sub : candidate->wlSurface()->resource()->m_subsurfaces) {
                if (sub && sub->m_surface.lock() == surface) {
                    subPos   = sub->m_position;
                    foundSub = true;
                    break;
                }
            }
        }
        if (!foundSub)
            return std::nullopt;

        logicalDstBox = CBox{winLocalPos + subPos, surface->m_current.size};
    }

    return computeScanoutPlaneBoxes(SScanoutPlaneBoxesInput{
        .bufferSize         = surface->m_current.bufferSize,
        .bufferScale        = surface->m_current.scale,
        .surfaceTransform   = surface->m_current.transform,
        .hasViewportSource  = surface->m_current.viewport.hasSource,
        .viewportSource     = surface->m_current.viewport.source,
        .logicalDstBox      = logicalDstBox,
        .monitorLogicalSize = m_monitor.m_size,
        .monitorPixelSize   = m_monitor.m_pixelSize,
        .monitorTransform   = m_monitor.m_transform,
        .monitorScale       = m_monitor.m_scale,
    });
}

#ifdef AQUAMARINE_HAS_OVERLAY_PLANES
bool CScanoutController::isActiveOverlaySurface(const SP<CWLSurfaceResource>& surface) const {
    return surface && m_activeOverlaySurface.lock() == surface;
}

bool CScanoutController::hasActiveOverlay() const {
    return !m_activeOverlaySurface.expired();
}

void CScanoutController::clearActiveOverlay(bool damagePrimary) {
    const bool hadOverlay = !m_activeOverlaySurface.expired() || !m_pendingOverlayBuffer.expired() || m_activeOverlayBox.has_value();
    const auto prevBox    = std::exchange(m_activeOverlayBox, std::nullopt);
    m_activeOverlaySurface.reset();
    m_pendingOverlayBuffer.reset();
    m_activeOverlayKey.reset();
    m_overlayInFence.reset();

    if (m_monitor.m_output && m_monitor.m_output->state)
        m_monitor.m_output->state->clearOverlayPlanes();

    if (hadOverlay && damagePrimary) {
        if (prevBox.has_value() && !prevBox->empty()) {
            CBox dmg = *prevBox;
            dmg.scale(m_monitor.m_scale);
            dmg.expand(2.0);
            dmg.round();
            m_monitor.m_damage.damage(dmg);
        } else {
            m_monitor.m_damage.damageEntire();
        }
    }
}

WP<IHLBuffer> CScanoutController::takePendingOverlayBuffer() {
    auto pending = std::exchange(m_pendingOverlayBuffer, {});
    if (!m_monitor.m_output || !m_monitor.m_output->state || m_monitor.m_output->state->overlayPlanes().empty())
        return {};
    return pending;
}

void CScanoutController::setPendingOverlayBuffer(const WP<IHLBuffer>& buffer) {
    m_pendingOverlayBuffer = buffer;
}

bool CScanoutController::selectOverlayCandidate() {
    static auto POVERLAYPLANES = CConfigValue<Config::BOOL>("render:overlay_planes");
    static auto PDEBUGOVERLAY  = CConfigValue<Config::BOOL>("debug:overlay");
    static auto PDAMAGEBLINK   = CConfigValue<Config::BOOL>("debug:damage_blink");
    static auto PNONSHADER     = CConfigValue<Config::INTEGER>("render:non_shader_cm");
    static auto PSCREENSHADER  = CConfigValue<std::string>("decoration:screen_shader");

    const auto  MON                = m_monitor.m_self.lock();
    const auto& screenShaderPath   = *PSCREENSHADER;
    const bool  screenShaderActive = (!screenShaderPath.empty() && screenShaderPath != STRVAL_EMPTY) || (Render::renderer() && Render::renderer()->m_crashingInProgress);

    SOverlayEligibilityInput baseInput{
        .configEnabled       = *POVERLAYPLANES,
        .hasOverlayPlanes    = m_monitor.m_output && m_monitor.m_output->hasOverlayPlanes(),
        .monitorEnabled      = m_monitor.m_enabled,
        .dpmsOn              = m_monitor.m_dpmsStatus && m_monitor.m_dpmsBlackOpacity->value() == 0.F && !m_monitor.m_pendingDpmsAnimation,
        .isMirror            = m_monitor.isMirror(),
        .hasMirrors          = !m_monitor.m_mirrors.empty(),
        .directScanoutActive = m_monitor.m_directScanoutIsActive || !m_monitor.m_lastScanout.expired(),
        .sessionLocked       = SessionLock::mgr() && SessionLock::mgr()->isSessionLocked(),
        .overviewActive      = g_pMissionControl && MON && g_pMissionControl->shouldRender(MON),
        .outputCaptured      = Screenshare::mgr() && MON && (Screenshare::mgr()->isOutputBeingCaptured(MON) || Screenshare::mgr()->isOutputDSBlocked(MON)),
        .multiGpu            = m_monitor.isMultiGPU(),
        .softwareCursor      = Pointer::mgr() && MON && (Pointer::mgr()->softwareLockedFor(MON) || Pointer::mgr()->needsSoftwareCursorOn(MON)),
        .screenShaderActive  = screenShaderActive,
    };

    const bool extraBlocked = !MON || !m_monitor.m_activeWorkspace || m_monitor.m_activeSpecialWorkspace != nullptr || m_monitor.m_deferInitialCommit || *PDEBUGOVERLAY ||
        *PDAMAGEBLINK || m_monitor.m_cursorZoom->value() != 1.F || m_monitor.m_zoomAnimProgress->value() != 1.F || m_monitor.m_specialDim->value() != 0.F ||
        m_monitor.m_specialBlur->value() != 0.F || m_monitor.m_activeWorkspace->m_alpha->value() != 1.F || m_monitor.m_activeWorkspace->m_renderOffset->value() != Vector2D{} ||
        (PROTO::data && PROTO::data->dndActive()) || (Notification::overlay() && Notification::overlay()->hasAny()) ||
        (ErrorOverlay::overlay() && ErrorOverlay::overlay()->active() && Desktop::focusState() && Desktop::focusState()->monitor() == m_monitor.m_self) || !m_monitor.m_output ||
        !m_monitor.m_output->state || !m_monitor.m_output->state->state().buffer;

    if (extraBlocked || !isOverlayCandidateEligible(baseInput)) {
        clearActiveOverlay(true);
        return false;
    }

    if (Desktop::fadingOutState()) {
        for (const auto& fadeout : Desktop::fadingOutState()->fadeouts()) {
            if (fadeout && fadeout->monitor() == m_monitor.m_self) {
                clearActiveOverlay(true);
                return false;
            }
        }
    }

    const auto overlayFormats = m_monitor.m_output->getOverlayFormats();
    if (overlayFormats.empty()) {
        clearActiveOverlay(true);
        return false;
    }

    std::vector<CBox> occluders;
    std::vector<CBox> popupOccluders;
    const auto        collectPopups = [&](const SP<Desktop::View::CPopup>& head) {
        if (!head)
            return;
        head->breadthfirst(
            [&](SP<Desktop::View::CPopup> p, void*) {
                if (!p || !p->mapped() || !p->wlSurface() || !p->wlSurface()->resource())
                    return;
                const CBox popupLocalBox{p->coordsGlobal() - m_monitor.m_position, p->size()};
                if (!popupLocalBox.empty())
                    popupOccluders.push_back(popupLocalBox);
            },
            nullptr);
    };

    for (const auto layerIdx : {ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY, ZWLR_LAYER_SHELL_V1_LAYER_TOP, ZWLR_LAYER_SHELL_V1_LAYER_BOTTOM, ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND}) {
        for (const auto& ls : m_monitor.m_layerSurfaceLayers[layerIdx]) {
            if (!ls || !ls->mapped() || !ls->alphaNonZero())
                continue;
            if (layerIdx == ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY || layerIdx == ZWLR_LAYER_SHELL_V1_LAYER_TOP) {
                if (!ls->m_geometry.empty())
                    occluders.push_back(ls->m_geometry);
                const CBox curBox = ls->geometricBox(Desktop::View::IGeometric::GEOMETRIC_CURRENT);
                if (!curBox.empty())
                    occluders.push_back(curBox);
            }
            if (ls->popupTreeSize() > 0)
                collectPopups(ls->popupHead());
        }
    }

    if (Desktop::windowState()) {
        for (const auto& win : Desktop::windowState()->windows()) {
            if (!win || !win->mapped() || win->isHidden() || !win->alphaNonZero() || win->popupTreeSize() == 0)
                continue;
            if (win->m_workspace && !win->m_workspace->visible() && !(win->isFloating() && (win->m_state & WINDOW_STATE_PINNED)))
                continue;
            collectPopups(win->popupHead());
        }
    }

    std::vector<PHLWINDOW> orderedWindows;
    if (Desktop::windowState()) {
        const auto& allWindows = Desktop::windowState()->windows();
        const auto  ws         = m_monitor.m_activeWorkspace;
        const auto  fsWin      = Fullscreen::controller() ? Fullscreen::controller()->getPresentedFullscreenWindow(ws) : nullptr;

        auto        isVisibleOnMonitor = [&](const PHLWINDOW& w) {
            return w && w->mapped() && !w->isHidden() && w->alphaNonZero() && w->m_monitor == m_monitor.m_self &&
                (w->m_workspace == ws || (w->isFloating() && (w->m_state & WINDOW_STATE_PINNED)));
        };

        for (auto it = allWindows.rbegin(); it != allWindows.rend(); ++it) {
            const auto& w = *it;
            if (isVisibleOnMonitor(w) && w->isFloating() && (w->m_state & WINDOW_STATE_PINNED))
                orderedWindows.push_back(w);
        }

        if (fsWin) {
            for (auto it = allWindows.rbegin(); it != allWindows.rend(); ++it) {
                const auto& w = *it;
                if (w == fsWin || !isVisibleOnMonitor(w) || !w->isFloating() || (w->m_state & WINDOW_STATE_PINNED))
                    continue;
                if (w->presentation().shouldRenderOverFullscreen())
                    orderedWindows.push_back(w);
            }
            if (isVisibleOnMonitor(fsWin))
                orderedWindows.push_back(fsWin);
        } else if (Desktop::CWindowState::tiledAboveFloating(allWindows, ws)) {
            for (auto it = allWindows.rbegin(); it != allWindows.rend(); ++it) {
                const auto& w = *it;
                if (isVisibleOnMonitor(w) && !(w->isFloating() && (w->m_state & WINDOW_STATE_PINNED)))
                    orderedWindows.push_back(w);
            }
        } else {
            for (auto it = allWindows.rbegin(); it != allWindows.rend(); ++it) {
                const auto& w = *it;
                if (isVisibleOnMonitor(w) && w->isFloating() && !(w->m_state & WINDOW_STATE_PINNED))
                    orderedWindows.push_back(w);
            }

            const auto focused = Desktop::focusState() ? Desktop::focusState()->window() : nullptr;
            if (focused && isVisibleOnMonitor(focused) && !focused->isFloating())
                orderedWindows.push_back(focused);

            for (auto it = allWindows.rbegin(); it != allWindows.rend(); ++it) {
                const auto& w = *it;
                if (w == focused || !isVisibleOnMonitor(w) || w->isFloating())
                    continue;
                orderedWindows.push_back(w);
            }
        }
    }

    const auto isOccludedByAny = [&occluders](const CBox& box) { return std::ranges::any_of(occluders, [&box](const CBox& occ) { return occ.overlaps(box); }); };

    auto       isSurfaceOpaque = [](const SP<CWLSurfaceResource>& s, uint32_t drmFmt) {
        if (!s || !s->m_current.texture)
            return false;
        if (s->m_current.texture->m_opaque || NFormatUtils::isFormatYUV(drmFmt))
            return true;
        if (s->m_current.size.x > 0 && s->m_current.size.y > 0) {
            const CBox     box{{}, s->m_current.size};
            pixman_box32_t pb{0, 0, sc<int>(std::ceil(box.width)), sc<int>(std::ceil(box.height))};
            CRegion        inv = s->m_current.opaque;
            inv.invert(&pb).intersect(box);
            return inv.empty();
        }
        return false;
    };

    auto findOverlayCandidateSurface = [&](const PHLWINDOW& w, const CBox& winLocalBox, bool& outIsSubsurface, CBox& outSurfLocalBox) -> SP<CWLSurfaceResource> {
        outIsSubsurface = false;
        outSurfLocalBox = winLocalBox;

        if (const auto solitary = w->getSolitaryResource(); solitary && solitary->m_current.buffer && solitary->m_current.texture) {
            if (w->wlSurface() && solitary != w->wlSurface()->resource()) {
                outIsSubsurface = true;
                if (solitary->m_role && solitary->m_role->role() == SURFACE_ROLE_SUBSURFACE) {
                    if (const auto subRole = dynamicPointerCast<CSubsurfaceRole>(solitary->m_role); subRole && subRole->m_subsurface)
                        outSurfLocalBox = CBox{winLocalBox.pos() + subRole->m_subsurface->posRelativeToParent(), solitary->m_current.size};
                }
            }
            return solitary;
        }

        // Windowed video players / browsers often present video on an opaque DMA-BUF wl_subsurface
        // stacked above the parent window surface (not covering the entire parent).
        if (w->backend().isX11() || w->popupTreeSize() > 0 || !w->wlSurface() || !w->wlSurface()->resource())
            return nullptr;

        const auto parentRes = w->wlSurface()->resource();
        if (parentRes->m_subsurfaces.empty())
            return nullptr;

        std::vector<CBox> siblingOccluders;
        for (auto it = parentRes->m_subsurfaces.rbegin(); it != parentRes->m_subsurfaces.rend(); ++it) {
            const auto sub = it->lock();
            if (!sub || sub->m_surface.expired() || sub->m_zIndex <= 0)
                continue;

            const auto s = sub->m_surface.lock();
            if (!s || s->m_current.size.x <= 0 || s->m_current.size.y <= 0)
                continue;

            const CBox subBox{winLocalBox.pos() + sub->posRelativeToParent(), s->m_current.size};
            const bool occludedBySibling = std::ranges::any_of(siblingOccluders, [&](const CBox& occ) { return occ.overlaps(subBox); });
            siblingOccluders.push_back(subBox);

            if (occludedBySibling || s->hasVisibleSubsurface() || !s->m_current.buffer || !s->m_current.texture)
                continue;
            if (s->m_current.size.x < 64.0 || s->m_current.size.y < 64.0)
                continue;

            const auto subParams = s->m_current.buffer->dmabuf();
            if (!subParams.success || !s->m_current.texture->isDMA() || !isSurfaceOpaque(s, subParams.format))
                continue;

            outIsSubsurface = true;
            outSurfLocalBox = subBox;
            return s;
        }

        return nullptr;
    };

    for (const auto& w : orderedWindows) {
        const CBox        winLocalBox{w->position(Desktop::View::IGeometric::GEOMETRIC_CURRENT) - m_monitor.m_position, w->size(Desktop::View::IGeometric::GEOMETRIC_CURRENT)};
        const CScopeGuard recordOccluder([&] {
            if (!winLocalBox.empty())
                occluders.push_back(winLocalBox);
        });

        bool              isSubsurface = false;
        CBox              surfLocalBox = winLocalBox;
        const auto        surf         = findOverlayCandidateSurface(w, winLocalBox, isSubsurface, surfLocalBox);
        if (!surf || !surf->m_current.buffer || !surf->m_current.texture)
            continue;

        const auto planeBoxes = computeScanoutBoxesForSurface(w, surf);
        if (!planeBoxes)
            continue;

        const auto  params = surf->m_current.buffer->dmabuf();
        const bool  isDma  = params.success && surf->m_current.texture->isDMA();

        const auto& cm           = surf->m_colorManagement;
        const bool  surfaceIsHDR = cm.valid() && cm->isHDR();
        bool        cmOk         = true;
        if (cm.valid() && !cm->isScanoutable())
            cmOk = false;
        else if (surfaceIsHDR != m_monitor.inHDR())
            cmOk = false;
        else if (*PNONSHADER != CM_NS_IGNORE) {
            if (!surfaceIsHDR && m_monitor.needsCM() && !m_monitor.canNoShaderCM(true))
                cmOk = false;
            else if (surfaceIsHDR && cm->imageDescription().getPrimaries() != NColorPrimaries::BT2020)
                cmOk = false;
        }

        const bool isFullFS    = Fullscreen::controller() && Fullscreen::controller()->isPresentedFullscreen(w, Fullscreen::FSMODE_FULLSCREEN);
        const auto winRadii    = w->presentation().surfaceRounding();
        const bool hasRounding = !isFullFS && winRadii.isRounded() && (!isSubsurface || boxIntersectsRoundedCorners(surfLocalBox, winLocalBox, winRadii));
        const bool hasEffects  = w->effects().hasActiveTransformers() || w->effects().blocksDirectScanout() || w->positionAnimation()->isBeingAnimated() ||
            w->sizeAnimation()->isBeingAnimated() || w->m_ruleApplicator->dimAround().valueOrDefault() || w->presentation().dimPercent() > 0.F ||
            w->presentation().notRespondingTint() > 0.F;

        const bool windowFullAlpha = w->presentation().alphaValue(Desktop::View::WINDOW_ALPHA_FADE) == 1.F &&
            w->presentation().alphaValue(Desktop::View::WINDOW_ALPHA_FULLSCREEN) == 1.F && w->presentation().alphaValue(Desktop::View::WINDOW_ALPHA_ACTIVE) == 1.F;
        const bool surfaceOpaque = isSubsurface ? (windowFullAlpha && isSurfaceOpaque(surf, params.format)) :
                                                  (w->presentation().opaque() && (surf->m_current.texture->m_opaque || NFormatUtils::isFormatYUV(params.format)));

        const bool popupOverlaps = std::ranges::any_of(popupOccluders, [&surfLocalBox](const CBox& box) { return box.overlaps(surfLocalBox); });

        auto       candInput          = baseInput;
        candInput.hasRoundedCorners   = hasRounding;
        candInput.occluded            = isOccludedByAny(surfLocalBox);
        candInput.hasEffectsOrBlur    = hasEffects;
        candInput.hasPopups           = w->popupTreeSize() > 0 || popupOverlaps;
        candInput.opaque              = surfaceOpaque;
        candInput.isDmaBuf            = isDma;
        candInput.formatSupported     = isDma && isScanoutFormatModifierSupported(overlayFormats, params.format, params.modifier);
        candInput.transformMatches    = surf->m_current.transform == m_monitor.m_transform;
        candInput.colorManagementOk   = cmOk;
        candInput.insideMonitorBounds = surfLocalBox.x >= -0.5 && surfLocalBox.y >= -0.5 && surfLocalBox.x + surfLocalBox.width <= m_monitor.m_size.x + 0.5 &&
            surfLocalBox.y + surfLocalBox.height <= m_monitor.m_size.y + 0.5 && surfLocalBox.width >= 1.0 && surfLocalBox.height >= 1.0;

        if (!isOverlayCandidateEligible(candInput))
            continue;

        Aquamarine::eOutputColorRange colorRange = Aquamarine::AQ_OUTPUT_COLOR_RANGE_AUTO;
        if (surf->m_current.colorRepresentation.range == NColorManagement::CM_YCBCR_RANGE_FULL)
            colorRange = Aquamarine::AQ_OUTPUT_COLOR_RANGE_FULL;
        else if (surf->m_current.colorRepresentation.range == NColorManagement::CM_YCBCR_RANGE_LIMITED)
            colorRange = Aquamarine::AQ_OUTPUT_COLOR_RANGE_LIMITED;

        const CBox            roundedSrc = planeBoxes->srcBox.copy().round();
        const CBox            roundedDst = planeBoxes->dstBox.copy().round();
        const SOverlayTestKey overlayKey{
            .surface    = surf,
            .format     = params.format,
            .modifier   = params.modifier,
            .size       = params.size,
            .srcBox     = roundedSrc,
            .dstBox     = roundedDst,
            .colorRange = colorRange,
        };
        if (m_failedOverlay && m_failedOverlay->matches(surf, params.format, params.modifier, params.size, roundedSrc, roundedDst, colorRange))
            continue;

        CFileDescriptor inFenceDup;
        if (surf->m_current.scanoutInFence.isValid() && !surf->m_current.scanoutInFence.isReadable()) {
            if (!m_monitor.m_output->supportsExplicit)
                continue;

            inFenceDup = surf->m_current.scanoutInFence.duplicate();
            if (!inFenceDup.isValid())
                continue;
        }

        Aquamarine::SOverlayPlaneState overlay{
            .buffer          = surf->m_current.buffer.m_buffer,
            .srcBox          = planeBoxes->srcBox,
            .dstBox          = planeBoxes->dstBox,
            .explicitInFence = inFenceDup.isValid() ? inFenceDup.get() : -1,
            .opacity         = 1.F,
            .colorRange      = colorRange,
            .zpos            = 1,
        };

        m_monitor.m_output->state->setOverlayPlanes({overlay});
        const bool needsTest = !m_activeOverlayKey || !m_activeOverlayKey->matches(surf, params.format, params.modifier, params.size, roundedSrc, roundedDst, colorRange);
        if (needsTest && !m_monitor.m_output->test()) {
            m_monitor.m_output->state->clearOverlayPlanes();
            m_failedOverlay = overlayKey;
            continue;
        }

        const auto prevSurf = m_activeOverlaySurface.lock();
        const auto prevBox  = m_activeOverlayBox;
        if (prevBox.has_value() && (prevSurf != surf || *prevBox != surfLocalBox)) {
            CBox dmg = *prevBox;
            dmg.scale(m_monitor.m_scale);
            dmg.expand(2.0);
            dmg.round();
            m_monitor.m_damage.damage(dmg);
        }

        m_activeOverlaySurface = surf;
        m_pendingOverlayBuffer = surf->m_current.buffer.m_buffer;
        m_activeOverlayBox     = surfLocalBox;
        m_activeOverlayKey     = overlayKey;
        m_failedOverlay.reset();
        m_overlayInFence = std::move(inFenceDup);

        return true;
    }

    clearActiveOverlay(true);
    return false;
}
#endif

void CScanoutController::updateScanoutFeedbackCandidate(const SP<CWLSurfaceResource>& surface) {
    if (!surface) {
        noteScanoutFeedbackMiss();
        return;
    }

    const auto currentCandidate = m_scanoutCandidateSurface.lock();
    if (currentCandidate == surface) {
        m_scanoutMissFrames = 0;
        if (m_scanoutCandidateFrames < SCANOUT_FEEDBACK_DEBOUNCE_FRAMES)
            ++m_scanoutCandidateFrames;
    } else {
        if (const auto prevFeedback = m_scanoutFeedbackSurface.lock(); prevFeedback && prevFeedback != surface && Render::renderer())
            Render::renderer()->setSurfaceScanoutMode(prevFeedback, nullptr);
        m_scanoutFeedbackSurface.reset();
        m_scanoutCandidateSurface = surface;
        m_scanoutCandidateFrames  = 1;
        m_scanoutMissFrames       = 0;
    }

    if (m_scanoutCandidateFrames >= SCANOUT_FEEDBACK_DEBOUNCE_FRAMES && m_scanoutFeedbackSurface.lock() != surface && Render::renderer()) {
        Render::renderer()->setSurfaceScanoutMode(surface, m_monitor.m_self.lock());
        m_scanoutFeedbackSurface = surface;
    }
}

void CScanoutController::noteScanoutFeedbackMiss() {
    if (m_scanoutCandidateSurface.expired() && m_scanoutFeedbackSurface.expired()) {
        m_scanoutCandidateFrames = 0;
        m_scanoutMissFrames      = 0;
        return;
    }

    ++m_scanoutMissFrames;
    if (m_scanoutMissFrames >= SCANOUT_FEEDBACK_DEBOUNCE_FRAMES)
        resetScanoutFeedback();
}

void CScanoutController::resetScanoutFeedback() {
    if (const auto feedbackSurf = m_scanoutFeedbackSurface.lock(); feedbackSurf && Render::renderer())
        Render::renderer()->setSurfaceScanoutMode(feedbackSurf, nullptr);

    m_scanoutFeedbackSurface.reset();
    m_scanoutCandidateSurface.reset();
    m_scanoutCandidateFrames = 0;
    m_scanoutMissFrames      = 0;
}

void CScanoutController::setPipelinedScanoutSurface(const SP<CWLSurfaceResource>& surface) {
    const auto prev = m_pipelinedScanoutSurface.lock();
    if (prev == surface) {
        if (surface && !surface->isDirectScanoutPipelined())
            surface->setDirectScanoutPipelined(true);
        return;
    }

    if (prev)
        prev->setDirectScanoutPipelined(false);

    m_pipelinedScanoutSurface = surface;
    if (surface)
        surface->setDirectScanoutPipelined(true);
}

bool CScanoutController::attemptDirectScanout() {
    static const auto PSAME     = CConfigValue<Config::BOOL>("debug:ds_handle_same_buffer");
    static const auto PSAMEFIFO = CConfigValue<Config::BOOL>("debug:ds_handle_same_buffer_fifo");

    const auto        blockedReason = isDSBlocked();
    if (blockedReason) {
        setPipelinedScanoutSurface(nullptr);
        noteScanoutFeedbackMiss();
        return false;
    }

    const auto PCANDIDATE = m_monitor.m_solitaryClient.lock();
    const auto PSURFACE   = PCANDIDATE->getSolitaryResource();
    auto       PBUFFER    = PSURFACE->m_current.buffer.m_buffer;

#ifdef AQUAMARINE_HAS_OVERLAY_PLANES
    clearActiveOverlay(false);
#endif

#ifdef AQUAMARINE_HAS_PLANE_BOXES
    const auto planeBoxes = computeScanoutBoxesForSurface(PCANDIDATE, PSURFACE);
    if (!planeBoxes) {
        setPipelinedScanoutSurface(nullptr);
        return false;
    }
    const CBox roundedSrc = planeBoxes->srcBox.copy().round();
    const CBox roundedDst = planeBoxes->dstBox.copy().round();

    const auto prevPrimarySrc    = m_monitor.m_output->state->primarySrcBox();
    const auto prevPrimaryDst    = m_monitor.m_output->state->primaryDstBox();
    const bool primaryBoxChanged = planeBoxes->custom ? (!prevPrimarySrc || !prevPrimaryDst || *prevPrimarySrc != planeBoxes->srcBox || *prevPrimaryDst != planeBoxes->dstBox) :
                                                        (prevPrimarySrc.has_value() || prevPrimaryDst.has_value());
#else
    const CBox roundedSrc{};
    const CBox roundedDst{};
    const bool primaryBoxChanged = false;
#endif

    const bool singleOutputSurface = PSURFACE->m_enteredOutputs.empty() || (PSURFACE->m_enteredOutputs.size() == 1 && PSURFACE->m_enteredOutputs[0] == m_monitor.m_self);
    const bool multiGpu            = m_monitor.isMultiGPU();
    const bool canPipelineScanout  = m_monitor.m_output && m_monitor.m_output->supportsExplicit && !multiGpu && m_monitor.m_mirrors.empty() && !m_monitor.isMirror() &&
        (!Screenshare::mgr() || !Screenshare::mgr()->isOutputBeingCaptured(m_monitor.m_self.lock())) && singleOutputSurface;

    updateScanoutFeedbackCandidate(PSURFACE);

    // #TODO this entire bit needs figuring out, vrr goes down the drain without it
    if (PBUFFER == m_monitor.m_output->state->state().buffer && *PSAME && !primaryBoxChanged) {
        const bool CURSORUPDATED = m_monitor.m_scanoutNeedsCursorUpdate;
        if (m_monitor.m_scanoutNeedsCursorUpdate) {
            if (!m_monitor.m_output->test()) {
                LOG(Log::TRACE, "attemptDirectScanout: failed basic test on cursor update");
                setPipelinedScanoutSurface(nullptr);
                return false;
            }

            PSURFACE->presentFeedback(Time::steadyNow(), m_monitor.m_self.lock());
            PROTO::presentation->tagQueued(m_monitor.m_self.lock(), 0, m_monitor.m_tearingState.activelyTearing, m_monitor.m_vrrActive);

            if (!m_monitor.m_output->commit()) {
                LOG(Log::TRACE, "attemptDirectScanout: failed to commit cursor update");
                PROTO::presentation->discardQueued(m_monitor.m_self.lock(), 0);
                m_monitor.m_lastScanout.reset();
                setPipelinedScanoutSurface(nullptr);
                return false;
            }

            m_monitor.m_scanoutNeedsCursorUpdate = false;
        } else {
            PSURFACE->presentFeedback(Time::steadyNow(), m_monitor.m_self.lock(), true);
        }

        // #TODO this entire bit is bootleg deluxe, above bit is to not make vrr go down the drain, returning early here means fifo gets forever locked.
        if (PSURFACE->m_fifo && !m_monitor.m_tearingState.activelyTearing && *PSAMEFIFO)
            PSURFACE->m_stateQueue.unlockFirst(LOCK_REASON_FIFO);

        setPipelinedScanoutSurface(canPipelineScanout ? PSURFACE : nullptr);

        // unchanged buffer, only serve captures if the cursor moved or it's their first frame
        if (Screenshare::mgr())
            Screenshare::mgr()->onOutputCommit(m_monitor.m_self.lock(), false, CURSORUPDATED);

        return true;
    }

    const auto params = PSURFACE->m_current.buffer->dmabuf();

    if (m_failedScanout && m_failedScanout->matches(PSURFACE, params.format, params.modifier, params.size, m_monitor.m_tearingState.activelyTearing, roundedSrc, roundedDst)) {
        setPipelinedScanoutSurface(nullptr);
        return false;
    }

    const auto renderFormats = m_monitor.m_output ? m_monitor.m_output->getRenderFormats() : std::vector<Aquamarine::SDRMFormat>{};
    if (!renderFormats.empty() && !isScanoutFormatModifierSupported(renderFormats, params.format, params.modifier)) {
        LOG(Log::TRACE, "attemptDirectScanout: skipping unsupported format {} with modifier {}", NFormatUtils::drmFormatToString(params.format),
            NFormatUtils::drmModifierName(params.modifier));
        m_failedScanout = SFailedScanoutKey{
            .surface  = PSURFACE,
            .format   = params.format,
            .modifier = params.modifier,
            .size     = params.size,
            .srcBox   = roundedSrc,
            .dstBox   = roundedDst,
            .tearing  = m_monitor.m_tearingState.activelyTearing,
        };
        setPipelinedScanoutSurface(nullptr);
        return false;
    }

    // Never hand an unsignaled pipelined buffer to KMS when explicit IN_FENCE_FD is unavailable or on multi-GPU.
    if ((multiGpu || !m_monitor.m_output || !m_monitor.m_output->supportsExplicit) && PSURFACE->m_current.scanoutInFence.isValid() &&
        !PSURFACE->m_current.scanoutInFence.isReadable()) {
        setPipelinedScanoutSurface(nullptr);
        return false;
    }

    LOG(Log::TRACE, "attemptDirectScanout: surface {:x} passed, will attempt, buffer {} fmt: {} -> {} (mod {})", rc<uintptr_t>(PSURFACE.get()),
        rc<uintptr_t>(PSURFACE->m_current.buffer.m_buffer.get()), NFormatUtils::drmFormatToString(m_monitor.m_drmFormat), NFormatUtils::drmFormatToString(params.format),
        NFormatUtils::drmModifierName(params.modifier));

    // entering into scanout, so save monitor format
    if (m_monitor.m_lastScanout.expired())
        m_monitor.m_prevDrmFormat = m_monitor.m_drmFormat;

    const auto  previousFormat           = m_monitor.m_drmFormat;
    const auto  previousBuffer           = m_monitor.m_output->state->state().buffer;
    const auto  previousPresentationMode = m_monitor.m_output->state->state().presentationMode;
    bool        scanoutCommitted         = false;
    CScopeGuard rollbackState            = {[this, previousFormat, previousBuffer, previousPresentationMode,
#ifdef AQUAMARINE_HAS_PLANE_BOXES
                                  prevPrimarySrc, prevPrimaryDst,
#endif
                                  &scanoutCommitted]() {
        if (scanoutCommitted)
            return;

        m_monitor.m_drmFormat = previousFormat;
        m_monitor.m_output->state->setFormat(previousFormat);
        m_monitor.m_output->state->setBuffer(previousBuffer);
        m_monitor.m_output->state->setPresentationMode(previousPresentationMode);
#ifdef AQUAMARINE_HAS_PLANE_BOXES
        if (prevPrimarySrc.has_value() && prevPrimaryDst.has_value())
            m_monitor.m_output->state->setPrimaryBox(*prevPrimarySrc, *prevPrimaryDst);
        else
            m_monitor.m_output->state->clearPrimaryBox();
#endif
        m_monitor.m_output->state->resetExplicitFences();
    }};

    const bool NEEDS_TEST = !m_monitor.m_lastScanout || m_monitor.m_drmFormat != params.format || primaryBoxChanged; // retest on entry, format change, or plane box change
    if (m_monitor.m_drmFormat != params.format) {
        m_monitor.m_output->state->setFormat(params.format);
        m_monitor.m_drmFormat = params.format;
    }

    m_monitor.m_output->state->setBuffer(PBUFFER);
#ifdef AQUAMARINE_HAS_PLANE_BOXES
    if (planeBoxes->custom)
        m_monitor.m_output->state->setPrimaryBox(planeBoxes->srcBox, planeBoxes->dstBox);
    else
        m_monitor.m_output->state->clearPrimaryBox();
#endif
    LOG(Log::TRACE, "attemptDirectScanout: setting presentation mode");
    m_monitor.m_output->state->setPresentationMode(m_monitor.m_tearingState.activelyTearing ? Aquamarine::eOutputPresentationMode::AQ_OUTPUT_PRESENTATION_IMMEDIATE :
                                                                                              Aquamarine::eOutputPresentationMode::AQ_OUTPUT_PRESENTATION_VSYNC);

    if (NEEDS_TEST && !m_monitor.m_output->test()) {
        LOG(Log::TRACE, "attemptDirectScanout: failed basic test");
        m_failedScanout = SFailedScanoutKey{
            .surface  = PSURFACE,
            .format   = params.format,
            .modifier = params.modifier,
            .size     = params.size,
            .srcBox   = roundedSrc,
            .dstBox   = roundedDst,
            .tearing  = m_monitor.m_tearingState.activelyTearing,
        };
        setPipelinedScanoutSurface(nullptr);
        return false;
    }

    CFileDescriptor scanoutInFenceDup;
    const bool      needsScanoutInFence =
        !multiGpu && m_monitor.m_output && m_monitor.m_output->supportsExplicit && PSURFACE->m_current.scanoutInFence.isValid() && !PSURFACE->m_current.scanoutInFence.isReadable();
    if (needsScanoutInFence) {
        scanoutInFenceDup = PSURFACE->m_current.scanoutInFence.duplicate();
        if (!scanoutInFenceDup.isValid()) {
            m_monitor.m_inFence.reset();
            m_monitor.m_output->state->resetExplicitFences();
            setPipelinedScanoutSurface(nullptr);
            return false;
        }
    }

    PSURFACE->presentFeedback(Time::steadyNow(), m_monitor.m_self.lock());

    auto    damageTransaction = m_monitor.m_damage.beginTransaction();
    CRegion scanoutDamage;
#ifdef AQUAMARINE_HAS_PLANE_BOXES
    if (planeBoxes->custom) {
        scanoutDamage = CBox{{}, PSURFACE->m_current.bufferSize};
    } else
#endif
    {
        scanoutDamage = damageTransaction.getBufferDamage(1);
        // the ring is in transformed space, the fb we hand to KMS is in pixel space
        scanoutDamage.transform(Math::wlTransformToHyprutils(Math::invertTransform(m_monitor.m_transform)), m_monitor.m_transformedSize.x, m_monitor.m_transformedSize.y);
        // expand to not miss pixels from rounding, being a bit over is safe, going below is stale pixels.
        scanoutDamage.expand(1).intersect(CBox{{}, m_monitor.m_pixelSize});
    }
    m_monitor.m_output->state->addDamage(scanoutDamage);

    // multigpu needs a fence to trigger fence syncing blits and also committing with the recreated dgpu fence
    if (Render::renderer()->explicitSyncSupported() && multiGpu) {
        auto sync = Render::renderer()->createSyncFDManager();

        if (sync && sync->isValid()) {
            m_monitor.m_inFence = sync->takeFd();
            m_monitor.m_output->state->setExplicitInFence(m_monitor.m_inFence.get());
        } else {
            m_monitor.m_inFence.reset();
            m_monitor.m_output->state->resetExplicitFences(); // good luck.
        }
    } else if (needsScanoutInFence) {
        m_monitor.m_inFence = std::move(scanoutInFenceDup);
#ifdef SYNC_IOC_SET_DEADLINE
        if (m_monitor.m_refreshRate > 0.F) {
            const auto        now        = Time::steadyNow();
            const auto        target     = (m_monitor.m_frameScheduler && m_monitor.m_frameScheduler->targetVBlank().has_value()) ? *m_monitor.m_frameScheduler->targetVBlank() :
                                                                                                                                    m_monitor.predictNextPresentTime(now);
            const auto        interval   = m_monitor.refreshInterval();
            const auto        lead       = std::clamp(interval / 4, std::chrono::nanoseconds(1'500'000), std::chrono::nanoseconds(3'500'000));
            const auto        deadline   = std::max(now, target - lead);
            const int64_t     deadlineNs = std::max<int64_t>(0, std::chrono::duration_cast<std::chrono::nanoseconds>(deadline.time_since_epoch()).count());
            sync_set_deadline args{.deadline_ns = sc<uint64_t>(deadlineNs), .pad = 0};
            ioctl(m_monitor.m_inFence.get(), SYNC_IOC_SET_DEADLINE, &args);
        }
#endif
        m_monitor.m_output->state->setExplicitInFence(m_monitor.m_inFence.get());
    } else {
        m_monitor.m_inFence.reset();
        m_monitor.m_output->state->resetExplicitFences();
    }

    COutputCommitCoordinator::SFrame frame{
        .kind              = COutputCommitCoordinator::FRAME_DIRECT_SCANOUT,
        .damage            = std::move(damageTransaction),
        .scanoutCandidate  = PCANDIDATE,
        .rollbackSwapchain = false,
        .tearing           = m_monitor.m_tearingState.activelyTearing,
        .vrr               = m_monitor.m_vrrActive,
        .previousFormat    = previousFormat,
    };

    const auto result = m_monitor.m_commitCoordinator->submit(std::move(frame));
    if (result == COutputCommitCoordinator::SUBMIT_FAILED) {
        LOG(Log::TRACE, "attemptDirectScanout: failed to scanout surface");
        m_monitor.m_lastScanout.reset();
        m_failedScanout = SFailedScanoutKey{
            .surface  = PSURFACE,
            .format   = params.format,
            .modifier = params.modifier,
            .size     = params.size,
            .srcBox   = roundedSrc,
            .dstBox   = roundedDst,
            .tearing  = m_monitor.m_tearingState.activelyTearing,
        };
        setPipelinedScanoutSurface(nullptr);
        return false;
    }

    m_failedScanout.reset();
    scanoutCommitted = true;
    setPipelinedScanoutSurface(canPipelineScanout ? PSURFACE : nullptr);

    if (m_monitor.m_tearingState.activelyTearing)
        m_monitor.m_tearingState.busy = true;

    m_monitor.m_scanoutNeedsCursorUpdate = false;

    if (!PBUFFER->lockedByBackend || PBUFFER->m_hlEvents.backendRelease)
        return true;

    // lock buffer while DRM/KMS is using it, then release it when page flip happens since DRM/KMS should be done by then
    // btw buffer's syncReleaser will take care of signaling release point, so we don't do that here
    PBUFFER->lock();
    PBUFFER->onBackendRelease([wb = WP<IHLBuffer>{PBUFFER}] {
        if (wb)
            wb->unlock();
    });

    return true;
}

void CScanoutController::handleDSleave() {
    LOG(Log::DEBUG, "Left a direct scanout.");
    setPipelinedScanoutSurface(nullptr);
    m_monitor.m_lastScanout.reset();
    m_failedScanout.reset();
    if (m_monitor.m_colorController)
        m_monitor.m_colorController->invalidate(); // recalc fs settings
    m_monitor.m_directScanoutIsActive = false;

    // reset DRM format, but only if needed since it might modeset
    if (m_monitor.m_output && m_monitor.m_output->state->state().drmFormat != m_monitor.m_prevDrmFormat)
        m_monitor.m_output->state->setFormat(m_monitor.m_prevDrmFormat);

#ifdef AQUAMARINE_HAS_PLANE_BOXES
    if (m_monitor.m_output && m_monitor.m_output->state)
        m_monitor.m_output->state->clearPrimaryBox();
#endif

    m_monitor.m_drmFormat   = m_monitor.m_prevDrmFormat;
    m_monitor.m_blurFBDirty = true;
    m_monitor.m_damage.damageEntire();

    // if swapchain in DS is an 8-bit format whilst we are configured for 10-bit, we may see a visible flicker
    // when leaving DS. Update the swapchain format here before any further rendering to avoid that
    m_monitor.m_state.updateSwapchain();
}

bool CScanoutController::canAttemptDirectScanoutFast() const {
    return !m_monitor.m_solitaryClient.expired() || !m_monitor.m_lastScanout.expired() || m_monitor.m_directScanoutIsActive;
}

void CScanoutController::resetFailedScanout() {
    m_failedScanout.reset();
#ifdef AQUAMARINE_HAS_OVERLAY_PLANES
    m_failedOverlay.reset();
#endif
}

void CScanoutController::resetOnDisconnect() {
    setPipelinedScanoutSurface(nullptr);
    resetScanoutFeedback();
    resetFailedScanout();
#ifdef AQUAMARINE_HAS_OVERLAY_PLANES
    clearActiveOverlay(false);
#endif
}

void CScanoutController::resetOnDestroy() {
    setPipelinedScanoutSurface(nullptr);
#ifdef AQUAMARINE_HAS_OVERLAY_PLANES
    clearActiveOverlay(false);
    m_failedOverlay.reset();
#endif
}
