#include "Renderer.hpp"
#include "OcclusionCull.hpp"
#include "../desktop/rule/BlurRuleEffects.hpp"
#include "../desktop/view/Subsurface.hpp"
#include "SurfaceDamage.hpp"
#include "transformer/Transformer.hpp"
#include "../Compositor.hpp"
#include "../helpers/math/Math.hpp"
#include <algorithm>
#include <aquamarine/backend/DRM.hpp>
#include <aquamarine/output/Output.hpp>
#include <cerrno>
#include <charconv>
#include <cmath>
#include <cstring>
#include <drm_mode.h>
#include <fcntl.h>
#include <unistd.h>
#include <xf86drmMode.h>
#include <filesystem>
#include "decorations/titlebar/WindowMotion.hpp"
#include "../config/ConfigValue.hpp"
#include "../config/ConfigManager.hpp"
#include "../pointer/cursor/CursorManager.hpp"
#include "../pointer/PointerManager.hpp"
#include "../input/InputManager.hpp"
#include "../overview/MissionControl.hpp"
#include "../animation/AnimationManager.hpp"
#include "../fullscreen/FullscreenController.hpp"
#include "../screenshare/ScreenshareManager.hpp"
#include "../desktop/view/window/Window.hpp"
#include "../desktop/view/window/WindowEffectsController.hpp"
#include "../desktop/view/window/WindowPresentation.hpp"
#include "../desktop/view/LayerSurface.hpp"
#include "../desktop/view/GlobalViewMethods.hpp"
#include "../desktop/state/FocusState.hpp"
#include "../desktop/state/FadingOutState.hpp"
#include "../protocols/SessionLock.hpp"
#include "../protocols/LayerShell.hpp"
#include "../protocols/PresentationTime.hpp"
#include "../protocols/core/DataDevice.hpp"
#include "../protocols/core/Compositor.hpp"
#include "../protocols/DRMSyncobj.hpp"
#include "../protocols/LinuxDMABUF.hpp"
#include "../protocols/InputCapture.hpp"
#include "../errorOverlay/Overlay.hpp"
#include "../debug/Overlay.hpp"
#include "../notification/NotificationOverlay.hpp"
#include "../layout/LayoutManager.hpp"
#include "../layout/algorithm/Algorithm.hpp"
#include "../layout/algorithm/FloatingAlgorithm.hpp"
#include "../layout/space/Space.hpp"
#include "../i18n/Engine.hpp"
#include "../desktop/DesktopTypes.hpp"
#include "../event/EventBus.hpp"
#include "../helpers/CursorShapes.hpp"
#include "../helpers/MainLoopExecutor.hpp"
#include "../output/Monitor.hpp"
#include "../output/OutputCommitCoordinator.hpp"
#include "../output/MonitorWindowTransaction.hpp"
#include "../state/MonitorState.hpp"
#include "../state/workspace/State.hpp"
#include "macros.hpp"
#include "pass/TexPassElement.hpp"
#include "pass/ClearPassElement.hpp"
#include "pass/RectPassElement.hpp"
#include "pass/RendererHintsPassElement.hpp"
#include "pass/SurfacePassElement.hpp"
#include "pass/BackdropScopePassElement.hpp"
#include "scene/MonitorScene.hpp"
#include "scene/SceneSelection.hpp"
#include "SceneResources.hpp"
#include "../debug/log/Logger.hpp"
#include "../protocols/ColorManagement.hpp"
#include "../protocols/types/ContentType.hpp"
#include "AsyncResourceGatherer.hpp"
#include "ElementRenderer.hpp"
#include "Framebuffer.hpp"
#include "gl/GLFramebuffer.hpp"
#include "OpenGL.hpp"
#include "Texture.hpp"
#include "./pass/PreBlurElement.hpp"
#include "../protocols/types/SurfaceState.hpp"
#include "types.hpp"
#include <hyprgraphics/color/Color.hpp>
#include <hyprutils/math/Mat3x3.hpp>
#include <hyprutils/math/Region.hpp>
#include <hyprutils/math/Vector2D.hpp>
#include <hyprutils/memory/SharedPtr.hpp>
#include <hyprutils/memory/UniquePtr.hpp>
#include <optional>
#include <pango/pangocairo.h>
#include <type_traits>
#include <unordered_map>

#include <hyprutils/utils/ScopeGuard.hpp>
#include <random>
using namespace Hyprutils::Utils;
using namespace Hyprutils::OS;
using enum NContentType::eContentType;
using namespace NColorManagement;
using namespace Desktop::View;
using namespace Render;

UP<IHyprRenderer>& Render::renderer() {
    static UP<IHyprRenderer> p;
    return p;
}

extern "C" {
#include <xf86drm.h>
}

static void scheduleCursorTicker(wl_event_source* ticker, bool hiddenOnTimeout) {
    if (!ticker || !Config::mgr() || !Input::mgr())
        return;

    static auto PCURSORTIMEOUT = CConfigValue<Config::FLOAT>("cursor:inactive_timeout");
    if (*PCURSORTIMEOUT <= 0.F || hiddenOnTimeout) {
        wl_event_source_timer_update(ticker, 0);
        return;
    }

    const double remainingSec = *PCURSORTIMEOUT - Input::mgr()->m_lastCursorMovement.getSeconds();
    const int    delayMs      = std::max(50, sc<int>(std::ceil(remainingSec * 1000.0)) + 10);
    wl_event_source_timer_update(ticker, delayMs);
}

static int cursorTicker(void* data) {
    Render::renderer()->ensureCursorRenderingMode();
    return 0;
}

IHyprRenderer::IHyprRenderer() {
    m_globalTimer.reset();

    if (Core::compositor()->m_aqBackend->hasSession()) {
        size_t drmDevices = 0;
        for (auto const& dev : Core::compositor()->m_aqBackend->session->sessionDevices) {
            const auto DRMV = drmGetVersion(dev->fd);
            if (!DRMV)
                continue;
            drmDevices++;
            std::string name = std::string{DRMV->name, DRMV->name_len};
            std::ranges::transform(name, name.begin(), tolower);

            if (name.contains("nvidia"))
                m_nvidia = true;
            else if (name.contains("i915"))
                m_intel = true;

            LOG(Log::DEBUG, "DRM driver information: {} v{}.{}.{} from {} description {}", name, DRMV->version_major, DRMV->version_minor, DRMV->version_patchlevel,
                std::string{DRMV->date, DRMV->date_len}, std::string{DRMV->desc, DRMV->desc_len});

            drmFreeVersion(DRMV);
        }
        m_mgpu = drmDevices > 1;
    } else {
        LOG(Log::DEBUG, "Aq backend has no session, omitting full DRM node checks");

        const auto DRMV = drmGetVersion(Core::compositor()->m_drm.fd);

        if (DRMV) {
            std::string name = std::string{DRMV->name, DRMV->name_len};
            std::ranges::transform(name, name.begin(), tolower);

            if (name.contains("nvidia"))
                m_nvidia = true;
            else if (name.contains("i915"))
                m_intel = true;

            LOG(Log::DEBUG, "Primary DRM driver information: {} v{}.{}.{} from {} description {}", name, DRMV->version_major, DRMV->version_minor, DRMV->version_patchlevel,
                std::string{DRMV->date, DRMV->date_len}, std::string{DRMV->desc, DRMV->desc_len});
        } else {
            LOG(Log::DEBUG, "No primary DRM driver information found");
        }

        drmFreeVersion(DRMV);
    }

    if (m_nvidia)
        LOG(Log::WARN, "NVIDIA detected, please remember to follow nvidia instructions on the wiki");

    if (const char* seamlessWall = getenv("GREETD_SEAMLESS_WALLPAPER"); seamlessWall && *seamlessWall) {
        static constexpr uintmax_t MAX_SEAMLESS_WALLPAPER_BYTES = 64ULL * 1024ULL * 1024ULL;
        std::error_code            ec;
        if (std::filesystem::is_regular_file(seamlessWall, ec) && !ec) {
            const auto sz = std::filesystem::file_size(seamlessWall, ec);
            if (!ec && sz > 0 && sz <= MAX_SEAMLESS_WALLPAPER_BYTES) {
                m_seamlessWallpaper     = true;
                m_seamlessWallpaperPath = seamlessWall;
                requestBackgroundResource();
            }
        }
        unsetenv("GREETD_SEAMLESS_WALLPAPER");
    }

    if (const char* readyFdEnv = getenv("GREETD_SEAMLESS_READY_FD"); readyFdEnv && *readyFdEnv) {
        const std::string_view sv{readyFdEnv};
        int                    parsedFd = -1;
        const auto [ptr, ec]            = std::from_chars(sv.data(), sv.data() + sv.size(), parsedFd);
        if (ec == std::errc{} && ptr == sv.data() + sv.size() && parsedFd >= 3) {
            const int flags = ::fcntl(parsedFd, F_GETFD);
            if (flags != -1) {
                (void)::fcntl(parsedFd, F_SETFD, flags | FD_CLOEXEC);
                m_seamlessReadyFD = parsedFd;
            }
        }
        unsetenv("GREETD_SEAMLESS_READY_FD");
    }

    // cursor hiding stuff

    m_listeners.keyboardKey = Event::bus()->m_events.input.keyboard.key.listen([this](IKeyboard::SKeyEvent e, Event::SCallbackInfo&) {
        if (m_cursorHiddenConditions.hiddenOnKeyboard)
            return;

        m_cursorHiddenConditions.hiddenOnKeyboard = true;
        ensureCursorRenderingMode();
    });

    m_listeners.mouseMove = Event::bus()->m_events.input.mouse.move.listen([this](Vector2D pos, Event::SCallbackInfo&) {
        if (!m_cursorHiddenConditions.hiddenOnKeyboard && m_cursorHiddenConditions.hiddenOnTouch == Input::mgr()->m_lastInputTouch &&
            m_cursorHiddenConditions.hiddenOnTablet == Input::mgr()->m_lastInputTablet && !m_cursorHiddenConditions.hiddenOnTimeout)
            return;

        m_cursorHiddenConditions.hiddenOnKeyboard = false;
        m_cursorHiddenConditions.hiddenOnTimeout  = false;
        m_cursorHiddenConditions.hiddenOnTouch    = Input::mgr()->m_lastInputTouch;
        m_cursorHiddenConditions.hiddenOnTablet   = Input::mgr()->m_lastInputTablet;
        ensureCursorRenderingMode();
    });

    m_listeners.monitorFocused = Event::bus()->m_events.monitor.focused.listen([this](PHLMONITOR mon) {
        EventLoop::mgr()->doLater([this]() {
            if (!ErrorOverlay::overlay()->active())
                return;
            for (auto& m : State::monitorState()->monitors()) {
                arrangeLayersForMonitor(m->m_id);
            }
        });
    });

    m_listeners.windowUpdateRules = Event::bus()->m_events.window.updateRules.listen([this](PHLWINDOW window) {
        if (window->m_ruleApplicator->renderUnfocused().valueOrDefault())
            addWindowToRenderUnfocused(window);
    });

    m_cursorTicker = wl_event_loop_add_timer(Core::compositor()->m_wlEventLoop, cursorTicker, nullptr);
    scheduleCursorTicker(m_cursorTicker, m_cursorHiddenConditions.hiddenOnTimeout);

    m_listeners.configReloaded = Event::bus()->m_events.config.reloaded.listen([this]() { ensureCursorRenderingMode(); });

    m_renderUnfocusedTimer = makeShared<EventLoop::CEventLoopTimer>(
        std::nullopt,
        [this](SP<EventLoop::CEventLoopTimer> self, void* data) {
            static auto PFPS = CConfigValue<Config::INTEGER>("misc:render_unfocused_fps");

            if (m_renderUnfocused.empty())
                return;

            bool dirty = false;
            for (auto& w : m_renderUnfocused) {
                if (!w) {
                    dirty = true;
                    continue;
                }

                // windows can pass shouldRenderWindow and still be skipped at alpha 0 (e.g. inactive group members)
                if (!w->wlSurface() || !w->wlSurface()->resource() || (shouldRenderWindow(w.lock()) && w->presentation().renderPresentation().alphaVisible))
                    continue;

                w->wlSurface()->resource()->breadthfirst(
                    [](SP<CWLSurfaceResource> surf, const Vector2D& offset, void* data) {
                        surf->m_stateQueue.unlockFirst(LOCK_REASON_FENCE | LOCK_REASON_FIFO | LOCK_REASON_TIMER);
                        surf->presentFeedback(Time::steadyNow(), Desktop::focusState()->monitor(), true);
                    },
                    nullptr);
            }

            if (dirty)
                std::erase_if(m_renderUnfocused, [](const auto& e) { return !e || !e->m_ruleApplicator->renderUnfocused().valueOr(false); });

            if (!m_renderUnfocused.empty())
                m_renderUnfocusedTimer->updateTimeout(std::chrono::milliseconds(1000 / *PFPS));
        },
        nullptr);

    if (m_seamlessWallpaper && EventLoop::mgr()) {
        m_seamlessBgReleaseTimer = makeShared<EventLoop::CEventLoopTimer>(
            std::chrono::seconds(10),
            [this](SP<EventLoop::CEventLoopTimer>, void*) {
                m_backgroundResource.reset();
                m_seamlessWallpaperPath.clear();
                m_seamlessBgReleased = true;
                m_seamlessBgReleaseTimer.reset();
            },
            nullptr);
        EventLoop::mgr()->addTimer(m_seamlessBgReleaseTimer);
    }

    EventLoop::mgr()->addTimer(m_renderUnfocusedTimer);
}

static void cancelLoopTimer(SP<EventLoop::CEventLoopTimer>& timer) {
    if (timer && EventLoop::mgr())
        EventLoop::mgr()->removeTimer(timer);
    timer.reset();
}

IHyprRenderer::~IHyprRenderer() {
    cancelLoopTimer(m_seamlessReadyFallbackTimer);
    cancelLoopTimer(m_seamlessBgReleaseTimer);
    if (m_seamlessReadyFD >= 0) {
        ::close(m_seamlessReadyFD);
        m_seamlessReadyFD = -1;
    }
    if (m_cursorTicker)
        wl_event_source_remove(m_cursorTicker);
}

void IHyprRenderer::notifySeamlessReady(std::optional<MONITORID> monitorId) {
    if (m_seamlessReadyFD < 0) {
        cancelLoopTimer(m_seamlessReadyFallbackTimer);
        m_seamlessReadyMonitors.clear();
        return;
    }

    if (monitorId.has_value()) {
        if (!std::ranges::contains(m_seamlessReadyMonitors, *monitorId))
            m_seamlessReadyMonitors.push_back(*monitorId);

        if (const auto& monState = State::monitorState()) {
            for (const auto& m : monState->monitors()) {
                if (!m || !m->m_enabled || m->m_isUnsafeFallback || !m->m_dpmsStatus)
                    continue;
                if (!std::ranges::contains(m_seamlessReadyMonitors, m->m_id))
                    return;
            }
        }
    }

    cancelLoopTimer(m_seamlessReadyFallbackTimer);
    m_seamlessReadyMonitors.clear();

    const int  fd   = std::exchange(m_seamlessReadyFD, -1);
    const char byte = '1';
    ssize_t    ret  = 0;
    do {
        ret = ::write(fd, &byte, 1);
    } while (ret < 0 && errno == EINTR);
    ::close(fd);
    LOG(Log::DEBUG, "Seamless handover: signalled GREETD_SEAMLESS_READY_FD (fd={})", fd);
}

void IHyprRenderer::scheduleSeamlessReadyFallback() {
    if (m_seamlessReadyFD < 0 || m_seamlessReadyFallbackTimer || !EventLoop::mgr())
        return;

    m_seamlessReadyFallbackTimer =
        makeShared<EventLoop::CEventLoopTimer>(std::chrono::milliseconds(250), [this](SP<EventLoop::CEventLoopTimer>, void*) { notifySeamlessReady(); }, nullptr);
    EventLoop::mgr()->addTimer(m_seamlessReadyFallbackTimer);
}

WP<Render::GL::CHyprOpenGLImpl> IHyprRenderer::glBackend() {
    return Render::GL::gl();
}

bool IHyprRenderer::shouldRenderWindow(PHLWINDOW pWindow, PHLMONITOR pMonitor) {
    if (!pWindow->presentation().visibleOnMonitor(pMonitor))
        return false;

    const auto PWINDOWWORKSPACE = pWindow->presentation().workspace();
    const auto PWINDOWMONITOR   = pWindow->presentation().monitor();
    if (!PWINDOWWORKSPACE)
        return false;

    if (pWindow->m_state & WINDOW_STATE_PINNED)
        return true;

    // if the window is being moved to a workspace that is not invisible, and the alpha is > 0.F, render it.
    if (pWindow->presentation().movingFromMonitor() && pWindow->presentation().alpha(WINDOW_ALPHA_MOVE_TO_WORKSPACE)->isBeingAnimated() &&
        pWindow->presentation().alphaValue(WINDOW_ALPHA_MOVE_TO_WORKSPACE) > 0.F && !PWINDOWWORKSPACE->visible())
        return true;

    if (PWINDOWWORKSPACE && PWINDOWWORKSPACE->m_monitor == pMonitor) {
        if (PWINDOWWORKSPACE->m_renderOffset->isBeingAnimated() || PWINDOWWORKSPACE->m_alpha->isBeingAnimated() || PWINDOWWORKSPACE->m_forceRendering)
            return true;

        // if hidden behind fullscreen
        if (Fullscreen::controller()->getPresentedFullscreenWindow(PWINDOWWORKSPACE) && !Fullscreen::controller()->isAllowedOverPresentedFullscreen(pWindow) &&
            pWindow->presentation().alphaValue(WINDOW_ALPHA_FADE) * pWindow->presentation().alphaValue(WINDOW_ALPHA_FULLSCREEN) == 0)
            return false;

        if (!PWINDOWWORKSPACE->m_renderOffset->isBeingAnimated() && !PWINDOWWORKSPACE->m_alpha->isBeingAnimated() && !PWINDOWWORKSPACE->visible())
            return false;
    }

    if (PWINDOWMONITOR == pMonitor)
        return true;

    if (!PWINDOWWORKSPACE->visible() && PWINDOWMONITOR != pMonitor)
        return false;

    // if not, check if it maybe is active on a different monitor.
    if (PWINDOWWORKSPACE->visible() && pWindow->isFloating() /* tiled windows can't be multi-ws */)
        return !Fullscreen::controller()->isPresentedFullscreen(pWindow); // Do not draw fullscreen windows on other monitors

    if (pMonitor->m_activeSpecialWorkspace == PWINDOWWORKSPACE)
        return true;

    // if window is tiled and it's flying in, don't render on other mons (for slide)
    if (!pWindow->isFloating() && pWindow->positionAnimation()->isBeingAnimated() && pWindow->presentation().animatingIn() && PWINDOWMONITOR != pMonitor)
        return false;

    if (pWindow->positionAnimation()->isBeingAnimated()) {
        if (PWINDOWWORKSPACE && PWINDOWWORKSPACE->type() != Workspace::eWorkspaceType::SPECIAL && PWINDOWWORKSPACE->m_renderOffset->isBeingAnimated())
            return false;
        // render window if window and monitor intersect
        // (when moving out of or through a monitor)
        CBox windowBox = pWindow->getFullWindowBoundingBox();
        if (PWINDOWWORKSPACE && PWINDOWWORKSPACE->m_renderOffset->isBeingAnimated())
            windowBox.translate(PWINDOWWORKSPACE->m_renderOffset->value());
        windowBox.translate(pWindow->presentation().floatingOffset());

        const CBox monitorBox = {pMonitor->m_position, pMonitor->m_size};
        if (!windowBox.intersection(monitorBox).empty() && (PWINDOWWORKSPACE == pMonitor->m_activeWorkspace || pWindow->presentation().movingFromMonitor()))
            return true;
    }

    return false;
}

bool IHyprRenderer::shouldRenderWindow(PHLWINDOW pWindow) {

    if (!validMapped(pWindow))
        return false;

    const auto PWORKSPACE = pWindow->presentation().workspace();

    if (!PWORKSPACE)
        return false;

    if ((pWindow->m_state & WINDOW_STATE_PINNED) || PWORKSPACE->m_forceRendering)
        return true;

    if (PWORKSPACE && PWORKSPACE->visible())
        return true;

    for (auto const& m : State::monitorState()->monitors()) {
        if (PWORKSPACE && PWORKSPACE->m_monitor == m && (PWORKSPACE->m_renderOffset->isBeingAnimated() || PWORKSPACE->m_alpha->isBeingAnimated()))
            return true;

        if (m->m_activeSpecialWorkspace == PWORKSPACE)
            return true;
    }

    return false;
}

bool IHyprRenderer::shouldRenderMonitor(PHLMONITOR monitor) {
    static auto PDAMAGETRACKINGMODE = CConfigValue<Config::INTEGER>("debug:damage_tracking");
    bool        hasChanged          = monitor->m_output->needsFrame || monitor->m_damage.hasChanged();

    if (!hasChanged && *PDAMAGETRACKINGMODE != DAMAGE_TRACKING_NONE && monitor->m_forceFullFrames == 0)
        return false;

    return true;
}

bool IHyprRenderer::shouldRenderWindowInScene(PHLWINDOW window, PHLMONITOR monitor, PHLWORKSPACE workspace, eSceneMode mode) {
    if (mode == eSceneMode::MONITOR)
        return sceneSelectsWindow(mode, {.monitorVisible = shouldRenderWindow(window, monitor)});

    return sceneSelectsWindow(mode,
                              {
                                  .mapped             = window->mapped(),
                                  .hidden             = window->isHidden(),
                                  .belongsToWorkspace = workspace && window->presentation().workspace() == workspace,
                                  .floating           = window->isFloating(),
                                  .pinned             = sc<bool>(window->m_state & WINDOW_STATE_PINNED),
                                  .onOwnerMonitor     = window->presentation().monitor() == monitor,
                              });
}

void IHyprRenderer::renderWorkspaceWindowsFullscreen(CRenderContext& ctx, PHLMONITOR pMonitor, PHLWORKSPACE pWorkspace, const Time::steady_tp& time) {
    renderWorkspaceWindowsFullscreen(ctx, pMonitor, pWorkspace, time, eSceneMode::MONITOR);
}

static bool isWorkspaceFullscreenWindow(const PHLWINDOW& w) {
    return w && Fullscreen::controller()->isPresentedFullscreen(w) && !(w->isFloating() && Fullscreen::controller()->isPresentedFullscreen(w, Fullscreen::FSMODE_MAXIMIZED));
}

void IHyprRenderer::renderWorkspaceWindowsFullscreen(CRenderContext& ctx, PHLMONITOR pMonitor, PHLWORKSPACE pWorkspace, const Time::steady_tp& time, eSceneMode mode) {
    PHLWINDOW  pWorkspaceWindow = nullptr;
    const bool SPECIAL          = pWorkspace->type() == Workspace::eWorkspaceType::SPECIAL;

    Event::bus()->m_events.render.stage.emit({RENDER_PRE_WINDOWS, pMonitor, ctx});

    // pre-filter renderable windows once for the tiled + floating passes
    std::vector<PHLWINDOW> windows;
    windows.reserve(Desktop::windowState()->windows().size());
    for (auto const& w : Desktop::windowState()->windows()) {
        if (!shouldRenderWindowInScene(w, pMonitor, pWorkspace, mode))
            continue;

        // Workspace scenes draw pinned windows exactly once, above fullscreen.
        if (mode != eSceneMode::MONITOR && w->isFloating() && (w->m_state & WINDOW_STATE_PINNED))
            continue;

        if (w->presentation().alphaValue(WINDOW_ALPHA_FADE) * w->presentation().alphaValue(WINDOW_ALPHA_FULLSCREEN) == 0.f)
            continue;

        if (isWorkspaceFullscreenWindow(w))
            continue;

        windows.emplace_back(w);
    }

    // tiled windows that are fading out
    for (auto const& w : windows) {
        if (w->isFloating())
            continue;

        if (SPECIAL != w->presentation().onSpecialWorkspace())
            continue;

        renderWindow(ctx, w, pMonitor, w->presentation().renderPresentation(mode), time, true, RENDER_PASS_ALL);
    }
    renderFadeouts(ctx, pMonitor, Desktop::FADEOUT_PLANE_WINDOW_TILED, pWorkspace, mode, eFadeoutFilter::EXCLUDE_WORKSPACE_FS);

    // and floating ones too
    for (auto const& w : windows) {
        if (!w->isFloating())
            continue;

        if (w->presentation().monitor() == pWorkspace->m_monitor && SPECIAL != w->presentation().onSpecialWorkspace())
            continue;

        if (SPECIAL && w->presentation().monitor() != pWorkspace->m_monitor)
            continue; // special on another are rendered as a part of the base pass

        if (w->presentation().isFadingOutUnderFullscreen())
            continue; // render these over fullscreen so the fade-out is visible

        renderWindow(ctx, w, pMonitor, w->presentation().renderPresentation(mode), time, true, RENDER_PASS_ALL);
    }
    renderFadeouts(ctx, pMonitor, Desktop::FADEOUT_PLANE_WINDOW_FLOATING, pWorkspace, mode, eFadeoutFilter::EXCLUDE_WORKSPACE_FS);

    // TODO: this pass sucks
    for (auto const& w : Desktop::windowState()->windows()) {
        if (mode != eSceneMode::MONITOR && w->isFloating() && (w->m_state & WINDOW_STATE_PINNED))
            continue;

        const auto PWORKSPACE = w->presentation().workspace();

        if (PWORKSPACE != pWorkspace || !isWorkspaceFullscreenWindow(w)) {
            if (mode != eSceneMode::MONITOR)
                continue;

            if (!(PWORKSPACE && (PWORKSPACE->m_renderOffset->isBeingAnimated() || PWORKSPACE->m_alpha->isBeingAnimated() || PWORKSPACE->m_forceRendering)))
                continue;

            if (w->presentation().monitor() != pMonitor)
                continue;
        }

        if (!isWorkspaceFullscreenWindow(w))
            continue;

        if (w->presentation().monitor() == pWorkspace->m_monitor && SPECIAL != w->presentation().onSpecialWorkspace())
            continue;

        if (shouldRenderWindowInScene(w, pMonitor, pWorkspace, mode))
            renderWindow(ctx, w, pMonitor, w->presentation().renderPresentation(mode), time,
                         Fullscreen::controller()->getPresentedFullscreenModes(pWorkspace).internal != Fullscreen::FSMODE_FULLSCREEN, RENDER_PASS_ALL);

        if (PWORKSPACE != pWorkspace)
            continue;

        pWorkspaceWindow = w;
    }

    renderFadeouts(ctx, pMonitor, Desktop::FADEOUT_PLANE_WINDOW_TILED, pWorkspace, mode, eFadeoutFilter::ONLY_WORKSPACE_FS);
    renderFadeouts(ctx, pMonitor, Desktop::FADEOUT_PLANE_WINDOW_FLOATING, pWorkspace, mode, eFadeoutFilter::ONLY_WORKSPACE_FS);

    if (!pWorkspaceWindow)
        return; // this will produce one blank frame. Oh well.

    // then render windows over fullscreen.
    for (auto const& w : Desktop::windowState()->windows()) {
        if (mode != eSceneMode::MONITOR && w->isFloating() && (w->m_state & WINDOW_STATE_PINNED))
            continue;

        const bool shouldSkipWindow = w->presentation().workspace() != pWorkspaceWindow->presentation().workspace() || !w->isFloating() ||
            !w->presentation().shouldRenderOverFullscreen() || !w->mapped() || isWorkspaceFullscreenWindow(w);

        if (shouldSkipWindow)
            continue;

        if (mode != eSceneMode::MONITOR && !shouldRenderWindowInScene(w, pMonitor, pWorkspace, mode))
            continue;

        const bool mismatchedSpecialWorkspace = w->presentation().monitor() == pWorkspace->m_monitor && SPECIAL != w->presentation().onSpecialWorkspace();

        if (mismatchedSpecialWorkspace)
            continue;

        const bool specialWorkspaceOnDifferentMonitor = SPECIAL && w->presentation().monitor() != pWorkspace->m_monitor;

        if (specialWorkspaceOnDifferentMonitor)
            continue; // special on another are rendered as a part of the base pass
        renderWindow(ctx, w, pMonitor, w->presentation().renderPresentation(mode), time, true, RENDER_PASS_ALL);
    }
    renderFadeouts(ctx, pMonitor, Desktop::FADEOUT_PLANE_WINDOW_OVER_FULLSCREEN, pWorkspace, mode);
}

void IHyprRenderer::renderWorkspaceWindows(CRenderContext& ctx, PHLMONITOR pMonitor, PHLWORKSPACE pWorkspace, const Time::steady_tp& time) {
    renderWorkspaceWindows(ctx, pMonitor, pWorkspace, time, eSceneMode::MONITOR);
}

void IHyprRenderer::renderWorkspaceWindows(CRenderContext& ctx, PHLMONITOR pMonitor, PHLWORKSPACE pWorkspace, const Time::steady_tp& time, eSceneMode mode) {
    PHLWINDOW  lastWindow;
    const bool SPECIAL = pWorkspace->type() == Workspace::eWorkspaceType::SPECIAL;

    Event::bus()->m_events.render.stage.emit({RENDER_PRE_WINDOWS, pMonitor, ctx});

    std::vector<PHLWINDOWREF> windows;
    windows.reserve(Desktop::windowState()->windows().size());

    for (auto const& w : Desktop::windowState()->windows()) {
        const bool isNotRenderable = w->isHidden() || !w->mapped();

        if (isNotRenderable)
            continue;

        if (!shouldRenderWindowInScene(w, pMonitor, pWorkspace, mode))
            continue;

        windows.emplace_back(w);
    }

    if (Desktop::CWindowState::tiledAboveFloating(Desktop::windowState()->windows(), pWorkspace)) {
        std::erase_if(windows, [SPECIAL, &pWorkspace](const PHLWINDOWREF& w) {
            const bool IGNORE_SPECIAL_CHECK = w->presentation().movingFromMonitor() && (w->m_workspace && !w->m_workspace->visible());
            if (!IGNORE_SPECIAL_CHECK && SPECIAL != w->onSpecialWorkspace())
                return true;

            return w->isFloating() && ((w->m_state & WINDOW_STATE_PINNED) || (SPECIAL && w->m_monitor != pWorkspace->m_monitor));
        });

        const auto FOCUSED    = Desktop::focusState()->window();
        bool       fadedTiled = false;

        for (auto run = windows.begin(); run != windows.end();) {
            const bool TILED = !(*run)->isFloating();
            const auto END   = std::find_if(run, windows.end(), [TILED](const PHLWINDOWREF& w) { return (!w->isFloating()) != TILED; });

            if (!TILED) {
                for (auto it = run; it != END; ++it)
                    renderWindow(ctx, it->lock(), pMonitor, (*it)->presentation().renderPresentation(mode), time, true, RENDER_PASS_ALL);
            } else {
                const auto LAST = std::find(run, END, FOCUSED);

                for (auto it = run; it != END; ++it) {
                    if (it == LAST)
                        continue;
                    renderWindow(ctx, it->lock(), pMonitor, (*it)->presentation().renderPresentation(mode), time, true, RENDER_PASS_MAIN);
                }

                if (LAST != END)
                    renderWindow(ctx, LAST->lock(), pMonitor, (*LAST)->presentation().renderPresentation(mode), time, true, RENDER_PASS_MAIN);

                if (std::none_of(END, windows.end(), [](const PHLWINDOWREF& w) { return !w->isFloating(); })) {
                    renderFadeouts(ctx, pMonitor, Desktop::FADEOUT_PLANE_WINDOW_TILED, pWorkspace, mode);
                    fadedTiled = true;
                }

                if (mode == eSceneMode::MONITOR) {
                    if (LAST != END)
                        renderWindow(ctx, LAST->lock(), pMonitor, (*LAST)->presentation().renderPresentation(mode), time, true, RENDER_PASS_POPUP);
                } else {
                    for (auto it = run; it != END; ++it) {
                        if (it == LAST)
                            continue;
                        renderWindow(ctx, it->lock(), pMonitor, (*it)->presentation().renderPresentation(mode), time, true, RENDER_PASS_POPUP);
                    }

                    if (LAST != END)
                        renderWindow(ctx, LAST->lock(), pMonitor, (*LAST)->presentation().renderPresentation(mode), time, true, RENDER_PASS_POPUP);
                }
            }

            run = END;
        }

        if (!fadedTiled)
            renderFadeouts(ctx, pMonitor, Desktop::FADEOUT_PLANE_WINDOW_TILED, pWorkspace, mode);

        renderFadeouts(ctx, pMonitor, Desktop::FADEOUT_PLANE_WINDOW_FLOATING, pWorkspace, mode);
        return;
    }

    // Non-floating main
    for (auto& w : windows) {
        if (w->isFloating())
            continue; // floating are in the second pass

        // some things may force us to ignore the special/not special disparity
        const auto PWORKSPACE           = w->presentation().workspace();
        const bool IGNORE_SPECIAL_CHECK = w->presentation().movingFromMonitor() && (PWORKSPACE && !PWORKSPACE->visible());

        if (!IGNORE_SPECIAL_CHECK && SPECIAL != w->presentation().onSpecialWorkspace())
            continue;

        // render active window after all others of this pass
        if (w == Desktop::focusState()->window()) {
            lastWindow = w.lock();
            continue;
        }

        // render the bad boy
        renderWindow(ctx, w.lock(), pMonitor, w->presentation().renderPresentation(mode), time, true, RENDER_PASS_MAIN);
        if (mode == eSceneMode::MONITOR)
            w.reset();
    }

    if (lastWindow)
        renderWindow(ctx, lastWindow, pMonitor, lastWindow->presentation().renderPresentation(mode), time, true, RENDER_PASS_MAIN);

    lastWindow.reset();

    renderFadeouts(ctx, pMonitor, Desktop::FADEOUT_PLANE_WINDOW_TILED, pWorkspace, mode);

    // Non-floating popup
    for (auto& w : windows) {
        if (!w)
            continue;

        if (w->isFloating())
            continue; // floating are in the second pass

        // some things may force us to ignore the special/not special disparity
        const auto PWORKSPACE           = w->presentation().workspace();
        const bool IGNORE_SPECIAL_CHECK = w->presentation().movingFromMonitor() && (PWORKSPACE && !PWORKSPACE->visible());

        if (!IGNORE_SPECIAL_CHECK && SPECIAL != w->presentation().onSpecialWorkspace())
            continue;

        // render the bad boy
        renderWindow(ctx, w.lock(), pMonitor, w->presentation().renderPresentation(mode), time, true, RENDER_PASS_POPUP);
        w.reset();
    }

    // floating on top
    for (auto& w : windows) {
        if (!w)
            continue;

        if (!w->isFloating() || (w->m_state & WINDOW_STATE_PINNED))
            continue;

        // some things may force us to ignore the special/not special disparity
        const auto PWORKSPACE           = w->presentation().workspace();
        const bool IGNORE_SPECIAL_CHECK = (w->presentation().movingFromMonitor() && (PWORKSPACE && !PWORKSPACE->visible()))
            // If the window is currently on a special workspace but is visible on this normal workspace, we should render it in this workspace as well
            || (!SPECIAL && PWORKSPACE && PWORKSPACE->m_monitor != pMonitor && w->presentation().onSpecialWorkspace() && shouldRenderWindow(w.lock(), pMonitor));

        if (!IGNORE_SPECIAL_CHECK && SPECIAL != w->presentation().onSpecialWorkspace())
            continue;

        if (SPECIAL && w->presentation().monitor() != pWorkspace->m_monitor)
            continue; // special on another are rendered as a part of the base pass
        // render the bad boy
        renderWindow(ctx, w.lock(), pMonitor, w->presentation().renderPresentation(mode), time, true, RENDER_PASS_ALL);
    }
    renderFadeouts(ctx, pMonitor, Desktop::FADEOUT_PLANE_WINDOW_FLOATING, pWorkspace, mode);
}

bool IHyprRenderer::bindOffMain(CRenderContext& ctx) {
    const auto framebuffer = getWorkBuffer(ctx);
    if (!framebuffer)
        return false;
    bindFB(ctx, framebuffer);
    draw(ctx, CClearPassElement::SClearData{{0, 0, 0, 0}});
    return true;
}

void IHyprRenderer::bindBackOnMain(CRenderContext& ctx) {
    bindFB(ctx, ctx.m_data.mainFB);
}

void IHyprRenderer::addPassElement(CRenderContext& ctx, UP<IPassElement>&& element) {
    currentPass(ctx).add(std::move(element));
}

CRenderPass& IHyprRenderer::currentPass(CRenderContext& ctx) {
    return ctx.m_currentPass ? *ctx.m_currentPass : ctx.m_pass;
}

UP<CScopeGuard> IHyprRenderer::redirectPass(CRenderContext& ctx, CRenderPass* pass) {
    const auto oldPass = ctx.m_currentPass;
    ctx.m_currentPass  = pass;
    return makeUnique<CScopeGuard>([&ctx, oldPass] { ctx.m_currentPass = oldPass; });
}

static bool popupInputAllowsRendering(WP<Desktop::View::CPopup> popup) {
    if (!popup || !popup->resource())
        return false;

    const auto WINDOW = popup->windowOwner();
    if (!WINDOW)
        return popup->acceptsInput();

    if (popup->isInputBlocked() || !WINDOW->mapped() || !WINDOW->focusAvailable() || WINDOW->hasInputBlockedReasonsBesides(Desktop::View::FOCUS_BLOCK_BELOW_FULLSCREEN))
        return false;

    if (Fullscreen::controller()->getPresentedFullscreenWindow(WINDOW->presentation().workspace()) && !Fullscreen::controller()->isAllowedOverPresentedFullscreen(WINDOW))
        return false;

    return Render::renderer()->shouldRenderWindow(WINDOW);
}

static bool shouldRenderPopup(WP<Desktop::View::CPopup> popup, bool workspaceScene) {
    if (!popup || !popup->mapped() || !popup->resource())
        return false;

    return sceneSelectsPopup(workspaceScene,
                             {
                                 .mapped       = true,
                                 .hasResource  = true,
                                 .alphaVisible = popup->alphaNonZero(),
                                 .inert        = popup->inert(),
                                 .acceptsInput = !workspaceScene && popupInputAllowsRendering(popup),
                             });
}

static void applyDeclaredSurfaceRounding(CSurfacePassElement::SRenderData& elemData, SP<CWLSurfaceResource> surface) {
    if (!surface || (elemData.pWindow && elemData.mainSurface))
        return;

    auto hlSurface = Desktop::View::CWLSurface::fromResource(surface);
    if (!hlSurface)
        return;

    const auto declared = hlSurface->declaredCornerRadii();
    if (!declared.has_value())
        return;

    if (declared->isRounded()) {
        const Vector2D surfaceSize = elemData.mainSurface ? Vector2D{elemData.w, elemData.h} : surface->m_current.size;
        elemData.dontRound         = false;
        elemData.rounding          = declared->clamped(surfaceSize) * (elemData.pMonitor ? elemData.pMonitor->m_scale : 1.F);
        elemData.roundingPower     = 2.0F;
        elemData.roundingBox.reset();
    } else {
        elemData.dontRound = true;
        elemData.rounding  = {};
        elemData.roundingBox.reset();
    }
}

static void applySurfaceBackdrop(CSurfacePassElement::SRenderData& elemData, SP<CWLSurfaceResource> surface, bool liquidEnabled, bool ruleOverrides) {
    if (!surface)
        return;

    auto hlSurface = Desktop::View::CWLSurface::fromResource(surface);
    if (!hlSurface || !hlSurface->m_backdrop.active)
        return;

    const auto& bd = hlSurface->m_backdrop;
    if (bd.disabled) {
        if (!ruleOverrides) {
            elemData.blur     = false;
            elemData.liquid   = false;
            elemData.blurMask = 0.F;
            elemData.blurVariant.reset();
            elemData.liquidMaskCache.reset();
        }
        return;
    }

    elemData.blur = true;
    if (!elemData.mainSurface)
        elemData.subsurfaceBlur = true;

    if (bd.mode == Render::eBlurMode::BLUR_MODE_SHAPES) {
        elemData.useBlurShapes = true;
        elemData.blurShapes.clear();
        elemData.blurShapes.reserve(bd.shapes.size());
        for (const auto& sh : bd.shapes)
            elemData.blurShapes.push_back(Render::SBlurShape{.box = sh.box, .radius = sh.radius, .alpha = sh.alpha});
        elemData.blurMask = 0.F;
        elemData.liquidMaskCache.reset();
        elemData.liquidCommitRev = 0;
        elemData.blurStrength    = bd.strength;

        if (bd.variant.has_value()) {
            if (*bd.variant == Render::eBlurType::BLUR_LIQUID) {
                elemData.liquid      = liquidEnabled;
                elemData.blurVariant = liquidEnabled ? std::optional<Render::eBlurType>(Render::eBlurType::BLUR_LIQUID) : std::nullopt;
            } else {
                elemData.liquid      = false;
                elemData.blurVariant = bd.variant;
            }
        }

        if (elemData.blurShapes.empty()) {
            elemData.blur   = false;
            elemData.liquid = false;
        }
        return;
    }

    if (ruleOverrides)
        return;

    if (bd.variant.has_value() && (*bd.variant != Render::eBlurType::BLUR_LIQUID || liquidEnabled))
        elemData.blurVariant = bd.variant;
    elemData.blurStrength = bd.strength;

    if (bd.mode == Render::eBlurMode::BLUR_MODE_MASK) {
        elemData.blurMask = std::max(bd.strength, 0.001F);
        elemData.liquid   = false;
        elemData.liquidMaskCache.reset();
    } else if (bd.mode == Render::eBlurMode::BLUR_MODE_LIQUID_KEY && liquidEnabled) {
        elemData.liquid          = true;
        elemData.blurVariant     = Render::eBlurType::BLUR_LIQUID;
        elemData.blurMask        = 0.F;
        elemData.liquidMaskCache = bd.liquidMaskCache;
        elemData.liquidCommitRev = bd.commitRev;
    }
}

void IHyprRenderer::renderWindow(CRenderContext& ctx, PHLWINDOW pWindow, PHLMONITOR pMonitor, const SWindowRenderPresentation& presentation, const Time::steady_tp& time,
                                 bool decorate, eRenderPassMode mode, bool ignorePosition, bool standalone) {
    if (TitleBarDecor::g_pWindowMotion && TitleBarDecor::g_pWindowMotion->isHiddenByMotion(ctx, pWindow))
        return;

    if (!ctx.shouldRenderContent(pWindow->m_ruleApplicator->noScreenShare().valueOrDefault()))
        return;

    if (pWindow->isHidden() && !standalone)
        return;

    if (!standalone && !presentation.alphaVisible)
        return;

    if (!pWindow->mapped())
        return;

    TRACY_GPU_ZONE("RenderWindow");

    const auto                       WORKSPACEOFFSET = presentation.workspaceOffset;
    const auto                       FLOATINGOFFSET  = presentation.floatingOffset;
    const auto                       REALPOS         = pWindow->position(Desktop::View::IGeometric::GEOMETRIC_CURRENT) + WORKSPACEOFFSET;
    static auto                      PDIMAROUND      = CConfigValue<Config::FLOAT>("decoration:dim_around");

    CSurfacePassElement::SRenderData renderdata = {pMonitor, time};
    renderdata.workspacePresentation            = presentation;
    const auto REALSIZE                         = pWindow->size(Desktop::View::IGeometric::GEOMETRIC_CURRENT);
    CBox       textureBox                       = {REALPOS.x, REALPOS.y, std::max(REALSIZE.x, 5.0), std::max(REALSIZE.y, 5.0)};

    renderdata.pos.x = textureBox.x;
    renderdata.pos.y = textureBox.y;
    renderdata.w     = textureBox.w;
    renderdata.h     = textureBox.h;

    if (ignorePosition) {
        renderdata.pos.x = pMonitor->m_position.x;
        renderdata.pos.y = pMonitor->m_position.y;
    } else if (!ctx.readOnlyEffects()) {
        pWindow->presentation().setNotResponding(pWindow->isNotResponding());
    }

    if (standalone)
        decorate = false;

    const bool ALLOW_SNAPSHOT_BLUR = !ctx.m_renderingSnapshot || (!ctx.m_backdropCaptures.empty() && ctx.m_backdropCaptures.back().framebuffer);

    renderdata.surface   = pWindow->wlSurface()->resource();
    renderdata.dontRound = Fullscreen::controller()->isPresentedFullscreen(pWindow, Fullscreen::FSMODE_FULLSCREEN);
    renderdata.fadeAlpha = presentation.fadeAlpha;
    renderdata.alpha     = presentation.alpha;
    renderdata.decorate  = decorate && !pWindow->backend().traits().suggestsNoBorder && !Fullscreen::controller()->isPresentedFullscreen(pWindow, Fullscreen::FSMODE_FULLSCREEN);
    renderdata.rounding  = standalone || renderdata.dontRound ? Math::SCornerRadii{} : pWindow->presentation().surfaceRounding() * pMonitor->m_scale;
    renderdata.roundingPower = standalone || renderdata.dontRound ? 2.0f : pWindow->presentation().roundingPower();
    renderdata.blur          = !standalone && ALLOW_SNAPSHOT_BLUR && pWindow->shouldBlur(presentation);
    renderdata.pWindow       = pWindow;

    if (standalone) {
        renderdata.alpha     = 1.f;
        renderdata.fadeAlpha = 1.f;
    }

    // apply opaque
    if (pWindow->m_ruleApplicator->opaque().valueOrDefault())
        renderdata.alpha = 1.f;

    renderdata.pWindow = pWindow;

    // for plugins
    ctx.m_data.currentWindow = pWindow;

    Event::bus()->m_events.render.stage.emit({RENDER_PRE_WINDOW, pMonitor, ctx});

    const auto fullAlpha = renderdata.alpha * renderdata.fadeAlpha;

    if (*PDIMAROUND && pWindow->m_ruleApplicator->dimAround().valueOrDefault() && !ctx.m_renderingSnapshot && mode != RENDER_PASS_POPUP) {
        CBox                        monbox = {0, 0, ctx.m_data.pMonitor->m_transformedSize.x, ctx.m_data.pMonitor->m_transformedSize.y};
        CRectPassElement::SRectData data;
        data.color = CHyprColor(0, 0, 0, *PDIMAROUND * fullAlpha);
        data.box   = monbox;
        addPassElement(ctx, makeUnique<CRectPassElement>(data));
    }

    renderdata.pos += FLOATINGOFFSET;

    // if window is floating and we have a slide animation, clip it to its full bb
    if (!ignorePosition && pWindow->isFloating() && !Fullscreen::controller()->isPresentedFullscreen(pWindow) && presentation.workspaceOffsetAnimating &&
        !(pWindow->m_state & WINDOW_STATE_PINNED)) {
        CRegion rg         = pWindow->getFullWindowBoundingBox().translate(-pMonitor->m_position + WORKSPACEOFFSET + FLOATINGOFFSET).scale(pMonitor->m_scale).round();
        renderdata.clipBox = rg.getExtents();
    }

    // render window decorations first, if not fullscreen full
    if (mode == RENDER_PASS_ALL || mode == RENDER_PASS_MAIN) {

        const bool         TRANSFORMEDWINDOW = pWindow->effects().hasActiveTransformers();
        UP<CRenderPass>    transformedPass;
        UP<CScopeGuard>    passRedirect;
        static auto        PBLUR              = CConfigValue<Config::BOOL>("decoration:blur:enabled");
        const bool         WIN_NO_BLUR        = presentation.noBlur || pWindow->m_ruleApplicator->noBlur().valueOrDefault() || pWindow->m_ruleApplicator->RGBX().valueOrDefault();
        const bool         WIN_CAN_BLUR       = !standalone && ALLOW_SNAPSHOT_BLUR && !TRANSFORMEDWINDOW && *PBLUR && !WIN_NO_BLUR;
        const bool         windowBlur         = renderdata.blur;
        const bool         windowBlurUsesLive = windowBlur && !shouldUseNewBlurOptimizations(ctx, nullptr, pWindow);
        const bool         needBackdropScope  = !presentation.noBlur && (windowBlur || WIN_CAN_BLUR || (renderdata.decorate && *PBLUR));
        SP<SBackdropScope> backdropScope;
        if (needBackdropScope) {
            backdropScope = makeShared<SBackdropScope>();
            addPassElement(ctx, makeUnique<CBackdropScopePassElement>(CBackdropScopePassElement::eAction::BEGIN, backdropScope));
        }

        if (TRANSFORMEDWINDOW) {
            transformedPass = makeUnique<CRenderPass>();
            passRedirect    = redirectPass(ctx, transformedPass.get());
            renderdata.blur = false;

            pWindow->effects().preWindowRender(ctx, &renderdata);
        }

        if (renderdata.decorate) {
            for (auto const& wd : pWindow->presentation().decorations()) {
                if (wd->getDecorationLayer() != DECORATION_LAYER_BOTTOM)
                    continue;

                wd->draw(ctx, pMonitor, fullAlpha, presentation);
            }

            for (auto const& wd : pWindow->presentation().decorations()) {
                if (wd->getDecorationLayer() != DECORATION_LAYER_UNDER)
                    continue;

                wd->draw(ctx, pMonitor, fullAlpha, presentation);
            }
        }

        static auto PXWLUSENN = CConfigValue<Config::BOOL>("xwayland:use_nearest_neighbor");
        if ((pWindow->backend().isX11() && *PXWLUSENN) || pWindow->m_ruleApplicator->nearestNeighbor().valueOrDefault())
            renderdata.useNearestNeighbor = true;

        const auto  CROP            = pWindow->clientGeometryCrop();
        const auto  GEOM            = pWindow->effectiveClientGeometry();
        const bool  OFFSET_FALLBACK = !pWindow->backend().isX11() && !CROP.has_value() && GEOM.pos() != Vector2D{};

        static auto PLIQUIDENABLED = CConfigValue<Config::INTEGER>("decoration:lerp_liquid:enabled");
        const auto  WIN_BLUR_VAR   = WIN_CAN_BLUR ? Render::parseBlurVariant(Desktop::Rule::BlurEffects::windowBlurVariant(pWindow->m_ruleApplicator.get())) : std::nullopt;
        const float WIN_BLUR_MASK  = WIN_CAN_BLUR ? Desktop::Rule::BlurEffects::windowBlurMask(pWindow->m_ruleApplicator.get()) : 0.F;

        renderdata.surfaceCounter = 0;
        pWindow->wlSurface()->resource()->breadthfirst(
            [this, &ctx, &renderdata, &pWindow, &CROP, &GEOM, OFFSET_FALLBACK, WIN_BLUR_VAR, WIN_BLUR_MASK, WIN_CAN_BLUR](SP<CWLSurfaceResource> s, const Vector2D& offset,
                                                                                                                          void* data) {
                if (!s->m_current.texture)
                    return;

                if (s->m_current.size.x < 1 || s->m_current.size.y < 1)
                    return;

                auto elemData        = renderdata;
                elemData.texture     = s->m_current.texture;
                elemData.surface     = s;
                elemData.mainSurface = s == pWindow->wlSurface()->resource();

                if (WIN_CAN_BLUR) {
                    const bool ruleOverrides = elemData.mainSurface && (WIN_BLUR_VAR.has_value() || WIN_BLUR_MASK > 0.F);
                    if (elemData.mainSurface) {
                        if (WIN_BLUR_VAR.has_value() && (*WIN_BLUR_VAR != Render::eBlurType::BLUR_LIQUID || *PLIQUIDENABLED))
                            elemData.blurVariant = WIN_BLUR_VAR;
                        if (WIN_BLUR_MASK > 0.F)
                            elemData.blurMask = WIN_BLUR_MASK;
                    }
                    applySurfaceBackdrop(elemData, s, *PLIQUIDENABLED, ruleOverrides);
                }

                if (CROP.has_value()) {
                    if (elemData.mainSurface)
                        elemData.localPos = CROP->pos() - GEOM.pos();
                    else {
                        elemData.localPos        = offset - GEOM.pos();
                        elemData.squishOversized = false;
                        CBox subClip             = {elemData.pos.x - elemData.pMonitor->m_position.x, elemData.pos.y - elemData.pMonitor->m_position.y, elemData.w, elemData.h};
                        subClip.scale(elemData.pMonitor->m_scale).round();
                        if (!elemData.clipBox.empty())
                            subClip = subClip.intersection(elemData.clipBox);
                        if (subClip.empty())
                            return;
                        elemData.clipBox = subClip;
                    }
                } else if (OFFSET_FALLBACK) {
                    elemData.localPos        = offset - GEOM.pos();
                    elemData.w               = s->m_current.size.x;
                    elemData.h               = s->m_current.size.y;
                    elemData.squishOversized = false;
                } else
                    elemData.localPos = offset;

                if (!elemData.mainSurface && !elemData.dontRound && elemData.rounding.isRounded()) {
                    CBox parentBox = {renderdata.pos.x - elemData.pMonitor->m_position.x, renderdata.pos.y - elemData.pMonitor->m_position.y, renderdata.w, renderdata.h};
                    parentBox.scale(elemData.pMonitor->m_scale).round();

                    // Skip rounding shader on interior subsurfaces that don't touch any rounded corner.
                    CBox subBox = {elemData.pos.x + elemData.localPos.x - elemData.pMonitor->m_position.x, elemData.pos.y + elemData.localPos.y - elemData.pMonitor->m_position.y,
                                   s->m_current.size.x, s->m_current.size.y};
                    subBox.scale(elemData.pMonitor->m_scale).round();
                    const auto r    = elemData.rounding.clamped(parentBox.size());
                    const auto hits = [&](float rad, double cx, double cy) {
                        return rad > 0.F && !subBox.intersection(CBox{cx, cy, std::ceil(rad + 1.0), std::ceil(rad + 1.0)}).empty();
                    };
                    const double px1 = parentBox.x + parentBox.w;
                    const double py1 = parentBox.y + parentBox.h;
                    if (hits(r.topLeft, parentBox.x, parentBox.y) || hits(r.topRight, px1 - std::ceil(r.topRight + 1.0), parentBox.y) ||
                        hits(r.bottomRight, px1 - std::ceil(r.bottomRight + 1.0), py1 - std::ceil(r.bottomRight + 1.0)) ||
                        hits(r.bottomLeft, parentBox.x, py1 - std::ceil(r.bottomLeft + 1.0))) {
                        elemData.roundingBox = parentBox;
                    } else {
                        elemData.dontRound = true;
                    }
                }

                if (!elemData.mainSurface)
                    applyDeclaredSurfaceRounding(elemData, s);

                addPassElement(ctx, makeUnique<CSurfacePassElement>(elemData));
                renderdata.surfaceCounter++;
            },
            nullptr);

        renderdata.useNearestNeighbor = false;

        if (renderdata.decorate) {
            for (auto const& wd : pWindow->presentation().decorations()) {
                if (wd->getDecorationLayer() != DECORATION_LAYER_OVER)
                    continue;

                wd->draw(ctx, pMonitor, fullAlpha, presentation);
            }
        }

        if (TRANSFORMEDWINDOW) {
            passRedirect.reset();

            CBox currentBox = pWindow->getFullWindowBoundingBox();
            currentBox.translate(WORKSPACEOFFSET + FLOATINGOFFSET - pMonitor->m_position);
            CBox            transformedBox = pWindow->effects().transformedExtents(currentBox);

            SMotionBlurData windowMotionBlur;
            if (!standalone && !ctx.m_renderingSnapshot) {
                pWindow->effects().amendTransformedRenderData(ctx, transformedBox, &windowMotionBlur, presentation);
            }

            CBox blurBox = {renderdata.pos.x - pMonitor->m_position.x, renderdata.pos.y - pMonitor->m_position.y, renderdata.w, renderdata.h};
            blurBox.scale(pMonitor->m_scale).round();

            addPassElement(ctx,
                           makeUnique<CTransformedWindowPassElement>(CTransformedWindowPassElement::SData{
                               .pass                  = std::move(transformedPass),
                               .window                = pWindow,
                               .currentBox            = currentBox,
                               .blurBox               = blurBox,
                               .blur                  = windowBlur,
                               .blurUsesLive          = windowBlurUsesLive,
                               .blurA                 = renderdata.fadeAlpha,
                               .blurRound = renderdata.dontRound
                                   ? Math::SCornerRadii{}
                                   : (pWindow->presentation().borderSize() > 0 ? renderdata.rounding.inset(1.F) : renderdata.rounding),
                               .blurRoundingPower     = renderdata.roundingPower,
                               .transformedBox        = transformedBox,
                               .motionBlur            = windowMotionBlur,
                               .standalone            = standalone,
                               .renderingSnapshot     = ctx.m_renderingSnapshot,
                               .workspacePresentation = presentation,
                           }));

            renderdata.blur = windowBlur;
        }

        if (backdropScope)
            addPassElement(ctx, makeUnique<CBackdropScopePassElement>(CBackdropScopePassElement::eAction::END, backdropScope));
    }

    ctx.m_data.clipBox = CBox();

    if (mode == RENDER_PASS_ALL || mode == RENDER_PASS_POPUP) {
        if (!pWindow->backend().isX11()) {
            renderdata.dontRound       = true; // don't round popups
            renderdata.pMonitor        = pMonitor;
            renderdata.squishOversized = false; // don't squish popups
            renderdata.popup           = true;

            static CConfigValue PBLURIGNOREA = CConfigValue<Config::FLOAT>("decoration:blur:popups_ignorealpha");

            renderdata.blur = ALLOW_SNAPSHOT_BLUR && pWindow->popupHead()->shouldBlur();

            if (renderdata.blur) {
                renderdata.discardMode |= DISCARD_ALPHA;
                renderdata.discardOpacity = *PBLURIGNOREA;
            }

            if (pWindow->m_ruleApplicator->nearestNeighbor().valueOrDefault())
                renderdata.useNearestNeighbor = true;

            renderdata.surfaceCounter  = 0;
            const auto PARENTFADEALPHA = renderdata.fadeAlpha;

            pWindow->popupHead()->breadthfirst(
                [this, &ctx, &renderdata, PARENTFADEALPHA](WP<Desktop::View::CPopup> popup, void* data) {
                    if (!shouldRenderPopup(popup, renderdata.workspacePresentation.workspaceScene))
                        return;

                    const auto     pos    = popup->coordsRelativeToParent();
                    const Vector2D oldPos = renderdata.pos;
                    renderdata.pos += pos;
                    renderdata.fadeAlpha = PARENTFADEALPHA * popup->alpha()[POPUP_ALPHA_FADE]->value();

                    popup->wlSurface()->resource()->breadthfirst(
                        [this, &ctx, &renderdata](SP<CWLSurfaceResource> s, const Vector2D& offset, void* data) {
                            if (!s->m_current.texture)
                                return;

                            if (s->m_current.size.x < 1 || s->m_current.size.y < 1)
                                return;

                            auto popupData        = renderdata;
                            popupData.localPos    = offset;
                            popupData.texture     = s->m_current.texture;
                            popupData.surface     = s;
                            popupData.mainSurface = false;
                            applyDeclaredSurfaceRounding(popupData, s);
                            addPassElement(ctx, makeUnique<CSurfacePassElement>(popupData));
                            renderdata.surfaceCounter++;
                        },
                        data);

                    renderdata.pos = oldPos;
                },
                &renderdata);

            renderdata.fadeAlpha = PARENTFADEALPHA;
            renderdata.alpha     = 1.F;
        }

        if (decorate) {
            for (auto const& wd : pWindow->presentation().decorations()) {
                if (wd->getDecorationLayer() != DECORATION_LAYER_OVERLAY)
                    continue;

                wd->draw(ctx, pMonitor, fullAlpha, presentation);
            }
        }
    }

    Event::bus()->m_events.render.stage.emit({RENDER_POST_WINDOW, pMonitor, ctx});

    ctx.m_data.currentWindow.reset();
}

void IHyprRenderer::draw(CRenderContext& ctx, WP<IPassElement> element, const CRegion& damage) {
    ASSERT(element);
    if (!element)
        return;

    elementRenderer()->drawElement(ctx, element, damage);
}

void IHyprRenderer::draw(CRenderContext& ctx, const CBorderPassElement::SBorderData& data, const CRegion& damage) {
    elementRenderer()->drawElement(ctx, makeUnique<CBorderPassElement>(data), damage);
}

void IHyprRenderer::draw(CRenderContext& ctx, const CClearPassElement::SClearData& data, const CRegion& damage) {
    elementRenderer()->drawElement(ctx, makeUnique<CClearPassElement>(data), damage);
}

void IHyprRenderer::draw(CRenderContext& ctx, const CFramebufferElement::SFramebufferElementData& data, const CRegion& damage) {
    elementRenderer()->drawElement(ctx, makeUnique<CFramebufferElement>(data), damage);
}

void IHyprRenderer::draw(CRenderContext& ctx, const CRectPassElement::SRectData& data, const CRegion& damage) {
    elementRenderer()->drawElement(ctx, makeUnique<CRectPassElement>(data), damage);
}

void IHyprRenderer::draw(CRenderContext& ctx, const CRendererHintsPassElement::SData& data, const CRegion& damage) {
    elementRenderer()->drawElement(ctx, makeUnique<CRendererHintsPassElement>(data), damage);
}

void IHyprRenderer::draw(CRenderContext& ctx, const CShadowPassElement::SShadowData& data, const CRegion& damage) {
    elementRenderer()->drawElement(ctx, makeUnique<CShadowPassElement>(data), damage);
}

void IHyprRenderer::draw(CRenderContext& ctx, const CSurfacePassElement::SRenderData& data, const CRegion& damage) {
    elementRenderer()->drawElement(ctx, makeUnique<CSurfacePassElement>(data), damage);
}

void IHyprRenderer::draw(CRenderContext& ctx, const CTexPassElement::SRenderData& data, const CRegion& damage) {
    elementRenderer()->drawElement(ctx, makeUnique<CTexPassElement>(data), damage);
}

void IHyprRenderer::draw(CRenderContext& ctx, const CTextureMatteElement::STextureMatteData& data, const CRegion& damage) {
    elementRenderer()->drawElement(ctx, makeUnique<CTextureMatteElement>(data), damage);
}

void IHyprRenderer::bindFB(CRenderContext& ctx, SP<IFramebuffer> fb) {
    fb->bind();
    ctx.m_data.currentFB = fb;
}

CTempFramebufferScope IHyprRenderer::bindTempFB(CRenderContext& ctx, SP<IFramebuffer> fb) {
    return CTempFramebufferScope{*this, ctx, std::move(fb)};
}

CTempFramebufferScope::CTempFramebufferScope(IHyprRenderer& renderer, CRenderContext& ctx, SP<IFramebuffer> fb) :
    m_renderer(renderer), m_ctx(ctx), m_oldFB(ctx.m_data.currentFB), m_hasBackend(!!renderer.glBackend()), m_bindings(renderer.glBackend()) {
    m_renderer.bindFB(m_ctx, std::move(fb));
}

CTempFramebufferScope::~CTempFramebufferScope() {
    m_ctx.m_data.currentFB = std::move(m_oldFB);
    if (!m_hasBackend && m_ctx.m_data.currentFB)
        m_renderer.bindFB(m_ctx, m_ctx.m_data.currentFB);
}

bool IHyprRenderer::preBlurQueued(PHLMONITORREF pMonitor) {
    static auto PBLURNEWOPTIMIZE = CConfigValue<Config::BOOL>("decoration:blur:new_optimizations");
    static auto PBLUR            = CConfigValue<Config::BOOL>("decoration:blur:enabled");

    if (!pMonitor)
        return false;
    return pMonitor->m_blurFBDirty && *PBLURNEWOPTIMIZE && *PBLUR && pMonitor->m_blurFBShouldRender;
}

bool IHyprRenderer::preBlurQueued(CRenderContext& ctx) {
    if (!ctx.readOnlyEffects())
        return preBlurQueued(ctx.m_data.pMonitor);

    static auto PBLUR     = CConfigValue<Config::BOOL>("decoration:blur:enabled");
    const auto& resources = ctx.sceneResources();
    // Insert a conditional marker before windows. Pass analysis determines demand.
    return *PBLUR && resources->blurDirty() && resources->canPrecomputeBlur();
}

SP<ITexture> IHyprRenderer::createTexture(const SP<Aquamarine::IBuffer> buffer, bool keepDataCopy) {
    if (!buffer)
        return createTexture();

    auto attrs = buffer->dmabuf();

    if (!attrs.success) {
        // attempt shm
        auto shm = buffer->shm();

        if (!shm.success) {
            LOG(Log::ERR, "Cannot create a texture: buffer has no dmabuf or shm");
            return createTexture(buffer->opaque);
        }

        auto [pixelData, fmt, bufLen] = buffer->beginDataPtr(0);

        return createTexture(fmt, pixelData, bufLen, shm.size, keepDataCopy, buffer->opaque);
    }

    auto tex = createTexture(attrs, buffer->opaque);

    if (!tex) {
        LOG(Log::ERR, "Cannot create a texture: failed to create an Image");
        return createTexture(buffer->opaque);
    }

    return tex;
}

void IHyprRenderer::renderLayer(CRenderContext& ctx, PHLLS pLayer, PHLMONITOR pMonitor, const Time::steady_tp& time, bool popups, bool lockscreen, bool workspaceScene) {
    if (!pLayer)
        return;

    if (!ctx.shouldRenderContent(pLayer->m_ruleApplicator->noScreenShare().valueOrDefault()))
        return;

    if (!pLayer->mapped() || (!workspaceScene && !pLayer->acceptsInput()) || !pLayer->alphaNonZero())
        return;

    // skip rendering based on abovelock rule and make sure to not render abovelock layers twice
    if ((pLayer->m_ruleApplicator->aboveLock().valueOrDefault() && !lockscreen && SessionLock::mgr()->isSessionLocked()) ||
        (lockscreen && !pLayer->m_ruleApplicator->aboveLock().valueOrDefault()))
        return;

    static auto PDIMAROUND = CConfigValue<Config::FLOAT>("decoration:dim_around");

    if (*PDIMAROUND && pLayer->m_ruleApplicator->dimAround().valueOrDefault() && !ctx.m_renderingSnapshot && !popups) {
        CRectPassElement::SRectData data;
        data.box   = {0, 0, pMonitor->m_transformedSize.x, pMonitor->m_transformedSize.y};
        data.color = CHyprColor(0, 0, 0, *PDIMAROUND * pLayer->alpha()[LS_ALPHA_FADE]->value());
        addPassElement(ctx, makeUnique<CRectPassElement>(data));
    }

    TRACY_GPU_ZONE("RenderLayer");

    const auto                       REALPOS = pLayer->position(Desktop::View::IGeometric::GEOMETRIC_CURRENT);
    const auto                       REALSIZ = pLayer->size(Desktop::View::IGeometric::GEOMETRIC_CURRENT);

    CSurfacePassElement::SRenderData renderdata = {pMonitor, time, REALPOS};
    renderdata.fadeAlpha                        = pLayer->alpha()[LS_ALPHA_FADE]->value();
    renderdata.blur                             = !ctx.m_renderingSnapshot && pLayer->shouldBlur();
    renderdata.surface                          = pLayer->wlSurface()->resource();
    renderdata.decorate                         = false;
    renderdata.w                                = REALSIZ.x;
    renderdata.h                                = REALSIZ.y;
    renderdata.pLS                              = pLayer;
    renderdata.blockBlurOptimization            = pLayer->m_layer == ZWLR_LAYER_SHELL_V1_LAYER_BOTTOM || pLayer->m_layer == ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND;

    renderdata.clipBox = CBox{0, 0, pMonitor->m_size.x, pMonitor->m_size.y}.scale(pMonitor->m_scale).round();
    if (renderdata.blur && pLayer->m_ruleApplicator->ignoreAlpha().hasValue()) {
        renderdata.discardMode |= DISCARD_ALPHA;
        renderdata.discardOpacity = pLayer->m_ruleApplicator->ignoreAlpha().valueOrDefault();
    }

    if (!popups) {
        static auto PBLUR           = CConfigValue<Config::BOOL>("decoration:blur:enabled");
        static auto PLIQUIDENABLED  = CConfigValue<Config::INTEGER>("decoration:lerp_liquid:enabled");
        const auto  LAYER_BLUR_VAR  = Render::parseBlurVariant(Desktop::Rule::BlurEffects::layerBlurVariant(pLayer->m_ruleApplicator.get()));
        const float LAYER_BLUR_MASK = Desktop::Rule::BlurEffects::layerBlurMask(pLayer->m_ruleApplicator.get());
        const bool  LIQUID_RULE     = !ctx.m_renderingSnapshot && Desktop::Rule::BlurEffects::layerLiquid(pLayer->m_ruleApplicator.get()) && *PLIQUIDENABLED;
        const bool  RULE_OVERRIDES  = LIQUID_RULE || LAYER_BLUR_MASK > 0.F || LAYER_BLUR_VAR.has_value();

        if (!LIQUID_RULE && !ctx.m_renderingSnapshot && pLayer->m_liquidMaskCache->finalFB) {
            pLayer->m_liquidMaskCache->valid = false;
            pLayer->m_liquidMaskCache->finalFB.reset();
        }

        pLayer->wlSurface()->resource()->breadthfirst(
            [this, &ctx, &renderdata, &pLayer, LIQUID_RULE, LAYER_BLUR_VAR, LAYER_BLUR_MASK, RULE_OVERRIDES](SP<CWLSurfaceResource> s, const Vector2D& offset, void* data) {
                if (!s->m_current.texture)
                    return;

                if (s->m_current.size.x < 1 || s->m_current.size.y < 1)
                    return;

                auto       elemData        = renderdata;
                const bool IS_MAIN_SURFACE = s == pLayer->wlSurface()->resource();
                elemData.localPos          = offset;
                elemData.texture           = s->m_current.texture;
                elemData.surface           = s;
                elemData.mainSurface       = IS_MAIN_SURFACE;
                elemData.liquid            = elemData.blur && LIQUID_RULE && IS_MAIN_SURFACE;
                elemData.blurMask          = (elemData.blur && !elemData.liquid && IS_MAIN_SURFACE) ? LAYER_BLUR_MASK : 0.F;
                if (elemData.blur && !elemData.liquid && IS_MAIN_SURFACE && LAYER_BLUR_VAR.has_value() && (*LAYER_BLUR_VAR != Render::eBlurType::BLUR_LIQUID || *PLIQUIDENABLED))
                    elemData.blurVariant = LAYER_BLUR_VAR;

                if (elemData.liquid) {
                    elemData.blurVariant       = Render::eBlurType::BLUR_LIQUID;
                    elemData.liquidMaskCache   = pLayer->m_liquidMaskCache;
                    elemData.liquidIgnoreAlpha = pLayer->m_ruleApplicator->ignoreAlpha().hasValue() ? pLayer->m_ruleApplicator->ignoreAlpha().valueOrDefault() : 0.06F;
                    elemData.liquidCommitRev   = pLayer->m_commitRevision;
                } else {
                    elemData.liquidMaskCache.reset();
                    elemData.liquidIgnoreAlpha = 0.06F;
                    elemData.liquidCommitRev   = 0;
                }

                if (!ctx.m_renderingSnapshot && *PBLUR)
                    applySurfaceBackdrop(elemData, s, *PLIQUIDENABLED, IS_MAIN_SURFACE && RULE_OVERRIDES);

                applyDeclaredSurfaceRounding(elemData, s);

                addPassElement(ctx, makeUnique<CSurfacePassElement>(elemData));
                renderdata.surfaceCounter++;
            },
            &renderdata);
    }

    renderdata.liquid   = false;
    renderdata.blurMask = 0.F;
    renderdata.blurVariant.reset();
    renderdata.blurStrength   = 1.F;
    renderdata.subsurfaceBlur = false;
    renderdata.liquidMaskCache.reset();
    renderdata.liquidIgnoreAlpha = 0.06F;
    renderdata.liquidCommitRev   = 0;
    renderdata.useBlurShapes     = false;
    renderdata.blurShapes.clear();

    renderdata.squishOversized = false; // don't squish popups
    renderdata.dontRound       = true;
    renderdata.popup           = true;
    renderdata.blur            = pLayer->m_ruleApplicator->blurPopups().valueOrDefault();
    renderdata.discardMode &= ~DISCARD_ALPHA;
    renderdata.discardOpacity = 0.F;
    if (renderdata.blur && pLayer->m_ruleApplicator->ignoreAlpha().hasValue()) {
        renderdata.discardMode |= DISCARD_ALPHA;
        renderdata.discardOpacity = pLayer->m_ruleApplicator->ignoreAlpha().valueOrDefault();
    }
    renderdata.surfaceCounter = 0;
    if (popups) {
        pLayer->popupHead()->breadthfirst(
            [this, &ctx, &renderdata, workspaceScene](WP<Desktop::View::CPopup> popup, void* data) {
                if (!shouldRenderPopup(popup, workspaceScene))
                    return;

                const auto SURF = popup->wlSurface()->resource();

                if (!SURF->m_current.texture)
                    return;

                if (SURF->m_current.size.x < 1 || SURF->m_current.size.y < 1)
                    return;

                Vector2D pos          = popup->coordsRelativeToParent();
                auto     popupData    = renderdata;
                popupData.localPos    = pos;
                popupData.texture     = SURF->m_current.texture;
                popupData.surface     = SURF;
                popupData.mainSurface = false;
                applyDeclaredSurfaceRounding(popupData, SURF);
                addPassElement(ctx, makeUnique<CSurfacePassElement>(popupData));
                renderdata.surfaceCounter++;
            },
            &renderdata);
    }
}

void IHyprRenderer::renderIMEPopup(CRenderContext& ctx, CInputPopup* pPopup, PHLMONITOR pMonitor, const Time::steady_tp& time) {
    const auto                       POS = pPopup->globalBox().pos();

    CSurfacePassElement::SRenderData renderdata = {pMonitor, time, POS};

    const auto                       SURF = pPopup->getSurface();

    renderdata.surface  = SURF;
    renderdata.decorate = false;
    renderdata.w        = SURF->m_current.size.x;
    renderdata.h        = SURF->m_current.size.y;

    static auto PBLUR        = CConfigValue<Config::BOOL>("decoration:blur:enabled");
    static auto PBLURIMES    = CConfigValue<Config::BOOL>("decoration:blur:input_methods");
    static auto PBLURIGNOREA = CConfigValue<Config::FLOAT>("decoration:blur:input_methods_ignorealpha");

    renderdata.blur = *PBLURIMES && *PBLUR;
    if (renderdata.blur) {
        renderdata.discardMode |= DISCARD_ALPHA;
        renderdata.discardOpacity = *PBLURIGNOREA;
    }

    SURF->breadthfirst(
        [this, &ctx, &renderdata, &SURF](SP<CWLSurfaceResource> s, const Vector2D& offset, void* data) {
            if (!s->m_current.texture)
                return;

            if (s->m_current.size.x < 1 || s->m_current.size.y < 1)
                return;

            renderdata.localPos    = offset;
            renderdata.texture     = s->m_current.texture;
            renderdata.surface     = s;
            renderdata.mainSurface = s == SURF;
            addPassElement(ctx, makeUnique<CSurfacePassElement>(renderdata));
            renderdata.surfaceCounter++;
        },
        &renderdata);
}

void IHyprRenderer::renderSessionLockSurface(CRenderContext& ctx, WP<SessionLock::SSessionLockSurface> pSurface, PHLMONITOR pMonitor, const Time::steady_tp& time) {
    static auto                      PSESSIONLOCKXRAY = CConfigValue<Config::BOOL>("misc:session_lock_xray");
    static auto                      PSESSIONLOCKBLUR = CConfigValue<Config::BOOL>("misc:session_lock_blur");

    CSurfacePassElement::SRenderData renderdata = {pMonitor, time, pMonitor->m_position, pMonitor->m_position};

    renderdata.blur     = *PSESSIONLOCKBLUR && *PSESSIONLOCKXRAY;
    renderdata.surface  = pSurface->surface->surface();
    renderdata.decorate = false;
    renderdata.w        = pMonitor->m_size.x;
    renderdata.h        = pMonitor->m_size.y;

    renderdata.surface->breadthfirst(
        [this, &ctx, &renderdata, &pSurface](SP<CWLSurfaceResource> s, const Vector2D& offset, void* data) {
            if (!s->m_current.texture)
                return;

            if (s->m_current.size.x < 1 || s->m_current.size.y < 1)
                return;

            renderdata.localPos    = offset;
            renderdata.texture     = s->m_current.texture;
            renderdata.surface     = s;
            renderdata.mainSurface = s == pSurface->surface->surface();
            addPassElement(ctx, makeUnique<CSurfacePassElement>(renderdata));
            renderdata.surfaceCounter++;
        },
        &renderdata);
}

void IHyprRenderer::renderMonitorBackground(CRenderContext& ctx, PHLMONITOR pMonitor, const Time::steady_tp& time, PHLWORKSPACE workspace, eSceneMode mode) {
    renderBackground(ctx, pMonitor);

    for (auto const& ls : pMonitor->m_layerSurfaceLayers[ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND]) {
        renderLayer(ctx, ls.lock(), pMonitor, time, false, false, mode != eSceneMode::MONITOR);
    }
    renderFadeouts(ctx, pMonitor, Desktop::FADEOUT_PLANE_LAYER_BACKGROUND, workspace, mode);
}

void IHyprRenderer::renderAllClientsForWorkspace(CRenderContext& ctx, PHLMONITOR pMonitor, PHLWORKSPACE pWorkspace, const Time::steady_tp& time, const Vector2D& translate,
                                                 const float& scale) {
    renderAllClientsForWorkspace(ctx, pMonitor, pWorkspace, time, eSceneMode::MONITOR, translate, scale);
}

void IHyprRenderer::renderAllClientsForWorkspace(CRenderContext& ctx, PHLMONITOR pMonitor, PHLWORKSPACE pWorkspace, const Time::steady_tp& time, eSceneMode mode,
                                                 const Vector2D& translate, const float& scale) {
    static auto PXPMODE          = CConfigValue<Config::BOOL>("render:xp_mode");
    static auto PSESSIONLOCKXRAY = CConfigValue<Config::BOOL>("misc:session_lock_xray");

    if UNLIKELY (!pMonitor)
        return;

    if (mode != eSceneMode::MONITOR && !pWorkspace)
        return;

    if UNLIKELY (SessionLock::mgr()->isSessionLocked() && !*PSESSIONLOCKXRAY)
        return;

    SRenderModifData RENDERMODIFDATA;
    if (translate != Vector2D{0, 0})
        RENDERMODIFDATA.modifs.emplace_back(SRenderModifData::eRenderModifType::RMOD_TYPE_TRANSLATE, translate);
    if UNLIKELY (scale != 1.f)
        RENDERMODIFDATA.modifs.emplace_back(SRenderModifData::eRenderModifType::RMOD_TYPE_SCALE, scale);

    auto& pass = currentPass(ctx);
    if UNLIKELY (!RENDERMODIFDATA.modifs.empty())
        pass.add(makeUnique<CRendererHintsPassElement>(CRendererHintsPassElement::SData{RENDERMODIFDATA}));

    CScopeGuard x([&pass, &RENDERMODIFDATA] {
        if (!RENDERMODIFDATA.modifs.empty())
            pass.add(makeUnique<CRendererHintsPassElement>(CRendererHintsPassElement::SData{SRenderModifData{}}));
    });

    if UNLIKELY (!pWorkspace) {
        // allow rendering without a workspace. In this case, just render layers.

        renderMonitorBackground(ctx, pMonitor, time, nullptr, mode);

        Event::bus()->m_events.render.stage.emit({RENDER_POST_WALLPAPER, pMonitor, ctx});

        for (auto const& ls : pMonitor->m_layerSurfaceLayers[ZWLR_LAYER_SHELL_V1_LAYER_BOTTOM]) {
            renderLayer(ctx, ls.lock(), pMonitor, time);
        }
        renderFadeouts(ctx, pMonitor, Desktop::FADEOUT_PLANE_LAYER_BOTTOM);

        for (auto const& ls : pMonitor->m_layerSurfaceLayers[ZWLR_LAYER_SHELL_V1_LAYER_TOP]) {
            renderLayer(ctx, ls.lock(), pMonitor, time);
        }
        renderFadeouts(ctx, pMonitor, Desktop::FADEOUT_PLANE_LAYER_TOP);

        for (auto const& ls : pMonitor->m_layerSurfaceLayers[ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY]) {
            renderLayer(ctx, ls.lock(), pMonitor, time);
        }
        renderFadeouts(ctx, pMonitor, Desktop::FADEOUT_PLANE_LAYER_OVERLAY);

        return;
    }

    const auto SHELL_WORKSPACE = mode == eSceneMode::MONITOR ? nullptr : pWorkspace;
    if LIKELY (sceneIncludesShell(mode) && !*PXPMODE) {
        renderMonitorBackground(ctx, pMonitor, time, SHELL_WORKSPACE, mode);

        Event::bus()->m_events.render.stage.emit({RENDER_POST_WALLPAPER, pMonitor, ctx});

        for (auto const& ls : pMonitor->m_layerSurfaceLayers[ZWLR_LAYER_SHELL_V1_LAYER_BOTTOM]) {
            renderLayer(ctx, ls.lock(), pMonitor, time, false, false, mode != eSceneMode::MONITOR);
        }
        renderFadeouts(ctx, pMonitor, Desktop::FADEOUT_PLANE_LAYER_BOTTOM, SHELL_WORKSPACE, mode);
    }

    // pre window pass
    if (preBlurQueued(ctx))
        addPassElement(ctx, makeUnique<CPreBlurElement>());

    if UNLIKELY /* subjective? */ (Fullscreen::controller()->getPresentedFullscreenWindow(pWorkspace))
        renderWorkspaceWindowsFullscreen(ctx, pMonitor, pWorkspace, time, mode);
    else
        renderWorkspaceWindows(ctx, pMonitor, pWorkspace, time, mode);

    // and then special
    if UNLIKELY (mode == eSceneMode::MONITOR && pMonitor->m_specialDim->value() != 0.F) {
        CRectPassElement::SRectData data;
        data.box   = {translate.x, translate.y, pMonitor->m_transformedSize.x * scale, pMonitor->m_transformedSize.y * scale};
        data.color = CHyprColor(0, 0, 0, pMonitor->m_specialDim->value());

        addPassElement(ctx, makeUnique<CRectPassElement>(data));
    }

    if UNLIKELY (mode == eSceneMode::MONITOR && pMonitor->m_specialBlur->value() != 0.F) {
        CRectPassElement::SRectData data;
        data.box   = {translate.x, translate.y, pMonitor->m_transformedSize.x * scale, pMonitor->m_transformedSize.y * scale};
        data.color = CHyprColor(0, 0, 0, 0);
        data.blur  = true;
        data.blurA = pMonitor->m_specialBlur->value();

        addPassElement(ctx, makeUnique<CRectPassElement>(data));
    }

    // special
    if (mode == eSceneMode::MONITOR) {
        for (auto const& ws : State::Workspace::state()->workspaces()) {
            if (!ws || ws->m_alpha->value() <= 0.F || ws->type() != Workspace::eWorkspaceType::SPECIAL || ws->m_monitor != pMonitor)
                continue;

            if (Fullscreen::controller()->getPresentedFullscreenWindow(ws.lock()))
                renderWorkspaceWindowsFullscreen(ctx, pMonitor, ws.lock(), time, mode);
            else
                renderWorkspaceWindows(ctx, pMonitor, ws.lock(), time, mode);
        }
    }

    // pinned always above
    for (auto const& w : Desktop::windowState()->windows()) {
        if (w->isHidden() && !w->mapped())
            continue;

        if (!(w->m_state & WINDOW_STATE_PINNED) || !w->isFloating())
            continue;

        if (!shouldRenderWindowInScene(w, pMonitor, pWorkspace, mode))
            continue;

        // render the bad boy
        renderWindow(ctx, w, pMonitor, w->presentation().renderPresentation(mode), time, true, RENDER_PASS_ALL);
    }

    if (mode != eSceneMode::MONITOR)
        renderFadeouts(ctx, pMonitor, Desktop::FADEOUT_PLANE_WINDOW_PINNED, pWorkspace, mode);

    if (mode == eSceneMode::MONITOR) {
        const auto renderEdgeTilePreview = [&](const PHLWORKSPACE& ws) {
            if (!ws || !ws->space() || !ws->space()->algorithm() || !ws->space()->algorithm()->floatingAlgo())
                return;

            const auto PREVIEW = ws->space()->algorithm()->floatingAlgo()->dragPreviewState();
            if (!PREVIEW || PREVIEW->alpha <= 0.F)
                return;

            CRectPassElement::SRectData data;
            data.box   = CBox{PREVIEW->box.pos() - pMonitor->m_position, PREVIEW->box.size()}.scale(pMonitor->m_scale);
            data.color = CHyprColor(0.45F, 0.6F, 1.F, 0.28F * std::clamp(PREVIEW->alpha, 0.F, 1.F));
            data.round = sc<int>(std::lround(12.0 * pMonitor->m_scale));

            addPassElement(ctx, makeUnique<CRectPassElement>(data));
        };

        renderEdgeTilePreview(pWorkspace);
        if (pMonitor->m_activeSpecialWorkspace && pMonitor->m_activeSpecialWorkspace != pWorkspace)
            renderEdgeTilePreview(pMonitor->m_activeSpecialWorkspace);
    }

    Event::bus()->m_events.render.stage.emit({RENDER_POST_WINDOWS, pMonitor, ctx});

    if (!sceneIncludesShell(mode)) {
        renderFadeouts(ctx, pMonitor, Desktop::FADEOUT_PLANE_POPUP, pWorkspace, mode);
        return;
    }

    // Render surfaces above windows for monitor
    for (auto const& ls : pMonitor->m_layerSurfaceLayers[ZWLR_LAYER_SHELL_V1_LAYER_TOP]) {
        renderLayer(ctx, ls.lock(), pMonitor, time, false, false, mode != eSceneMode::MONITOR);
    }
    renderFadeouts(ctx, pMonitor, Desktop::FADEOUT_PLANE_LAYER_TOP, SHELL_WORKSPACE, mode);

    for (auto const& ls : pMonitor->m_layerSurfaceLayers[ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY]) {
        renderLayer(ctx, ls.lock(), pMonitor, time, false, false, mode != eSceneMode::MONITOR);
    }
    renderFadeouts(ctx, pMonitor, Desktop::FADEOUT_PLANE_LAYER_OVERLAY, SHELL_WORKSPACE, mode);

    for (auto const& lsl : pMonitor->m_layerSurfaceLayers) {
        for (auto const& ls : lsl) {
            renderLayer(ctx, ls.lock(), pMonitor, time, true, false, mode != eSceneMode::MONITOR);
        }
    }
    renderFadeouts(ctx, pMonitor, Desktop::FADEOUT_PLANE_POPUP, SHELL_WORKSPACE, mode);

    if (mode == eSceneMode::MONITOR)
        renderDragIcon(ctx, pMonitor, time);
}

void IHyprRenderer::renderIME(CRenderContext& ctx, PHLMONITOR pMonitor, const Time::steady_tp& now, const CBox& geometry) {
    Vector2D translate = {geometry.x, geometry.y};
    float    scale     = sc<float>(geometry.width) / pMonitor->m_transformedSize.x;

    TRACY_GPU_ZONE("RenderIME");

    if (!DELTALESSTHAN(sc<double>(geometry.width) / sc<double>(geometry.height), pMonitor->m_transformedSize.x / pMonitor->m_transformedSize.y, 0.01)) {
        LOG(Log::ERR, "Ignoring geometry in renderIME: aspect ratio mismatch");
        scale     = 1.f;
        translate = Vector2D{};
    }

    SRenderModifData RENDERMODIFDATA;
    if (translate != Vector2D{0, 0})
        RENDERMODIFDATA.modifs.emplace_back(SRenderModifData::eRenderModifType::RMOD_TYPE_TRANSLATE, translate);
    if UNLIKELY (scale != 1.f)
        RENDERMODIFDATA.modifs.emplace_back(SRenderModifData::eRenderModifType::RMOD_TYPE_SCALE, scale);

    auto& pass = currentPass(ctx);
    if UNLIKELY (!RENDERMODIFDATA.modifs.empty())
        pass.add(makeUnique<CRendererHintsPassElement>(CRendererHintsPassElement::SData{RENDERMODIFDATA}));

    CScopeGuard x([&pass, &RENDERMODIFDATA] {
        if (!RENDERMODIFDATA.modifs.empty())
            pass.add(makeUnique<CRendererHintsPassElement>(CRendererHintsPassElement::SData{SRenderModifData{}}));
    });

    // Render IME popups above everything
    for (auto const& imep : Input::mgr()->m_relay.m_inputMethodPopups) {
        if (imep->shouldBeRendered())
            renderIMEPopup(ctx, imep.get(), pMonitor, now);
    }
}

static bool hasOpaqueBackgroundLayer(PHLMONITOR pMonitor) {
    if (!pMonitor || pMonitor->m_size.x <= 0 || pMonitor->m_size.y <= 0)
        return false;
    const CBox monLocal = {{}, pMonitor->m_size};
    for (auto const& lsRef : pMonitor->m_layerSurfaceLayers[ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND]) {
        auto ls = lsRef.lock();
        if (!ls || !ls->mapped() || ls->alpha().value() < 0.99F)
            continue;
        const auto hlSurf = ls->wlSurface();
        const auto surf   = hlSurf ? hlSurf->resource() : nullptr;
        if (!surf || !surf->m_current.texture)
            continue;
        if (hlSurf->m_alphaModifier < 0.99F || hlSurf->m_overallOpacity < 0.99F)
            continue;

        const CBox geom = ls->m_geometry;
        if (geom.x > 1.0 || geom.y > 1.0 || geom.x + geom.w < monLocal.w - 1.0 || geom.y + geom.h < monLocal.h - 1.0)
            continue;

        if (surf->m_current.texture->m_opaque)
            return true;

        if (!surf->m_current.opaque.empty() && surf->m_current.size.x > 0 && surf->m_current.size.y > 0) {
            const CBox monInSurf = monLocal.copy().translate(-geom.pos());
            if (CRegion{monInSurf}.subtract(surf->m_current.opaque).empty())
                return true;
        }
    }
    return false;
}

SP<ITexture> IHyprRenderer::getBackground(CRenderContext& ctx, PHLMONITOR pMonitor) {

    if (m_backgroundResourceFailed)
        return nullptr;

    if (m_seamlessWallpaper && m_seamlessBgReleased)
        return nullptr;

    if (!m_backgroundResource) {
        // queue the asset to be created
        requestBackgroundResource();
        if (!m_seamlessWallpaper || !m_backgroundResource)
            return nullptr;
    }

    if (m_seamlessWallpaper && !m_backgroundResource->m_ready) {
        if (!m_seamlessBgTimedOut) {
            constexpr auto SEAMLESS_BG_TIMEOUT = std::chrono::milliseconds(500);
            if (auto waitState = m_backgroundWaitState) {
                std::unique_lock lk(waitState->mutex);
                waitState->cv.wait_for(lk, SEAMLESS_BG_TIMEOUT, [&] { return waitState->done || m_backgroundResource->m_ready.load(); });
            }
            if (!m_backgroundResource->m_ready) {
                m_seamlessBgTimedOut = true;
                LOG(Log::WARN, "Seamless wallpaper decode timed out after {}ms; continuing Frame 1 without blocking", SEAMLESS_BG_TIMEOUT.count());
                return nullptr;
            }
        } else {
            return nullptr;
        }
    }

    if (!m_backgroundResource->m_ready || !m_backgroundResource->m_asset.cairoSurface) {
        if (m_seamlessWallpaper)
            m_backgroundResourceFailed = true;
        return nullptr;
    }

    LOG(Log::DEBUG, "Creating a texture for BGTex");
    SP<ITexture> backgroundTexture = createTexture(m_backgroundResource->m_asset.cairoSurface->cairo());

    if (!backgroundTexture || !backgroundTexture->ok())
        return nullptr;

    LOG(Log::DEBUG, "BGTex created for monitor {}", pMonitor->m_name);

    const int monW  = (int)std::round(pMonitor->m_transformedSize.x);
    const int monH  = (int)std::round(pMonitor->m_transformedSize.y);
    const int origW = backgroundTexture->m_size.x;
    const int origH = backgroundTexture->m_size.y;

    if (monW > 0 && monH > 0) {
        const double scaleX = (double)monW / origW;
        const double scaleY = (double)monH / origH;
        const double scale  = std::max(scaleX, scaleY);

        // scale the background if it's larger than the monitor
        if (scale < 1.0) {
            auto fb = createFB("BGTex scale");
            fb->alloc(monW, monH);

            GL::CFramebufferBindingGuard bindings{glBackend()};
            auto                         state = ctx.saveDrawState();
            bindFB(ctx, fb);

            ctx.m_data.fbSize = Vector2D{monW, monH};
            setProjectionType(ctx, RPT_EXPORT);
            ctx.m_data.transformDamage = false;
            setViewport(0, 0, monW, monH);

            draw(ctx, CClearPassElement::SClearData{{0.F, 0.F, 0.F, 0.F}});

            const double texW = origW * scale;
            const double texH = origH * scale;
            const double offX = (monW - texW) / 2.0;
            const double offY = (monH - texH) / 2.0;

            CRegion      fullDamage = {0, 0, monW, monH};
            draw(ctx, CTexPassElement::SRenderData{.tex = backgroundTexture, .box = CBox{offX, offY, texW, texH}, .damage = fullDamage}, fullDamage);

            backgroundTexture = fb->getTexture();

            LOG(Log::INFO, "BGTex scaled from {}x{} to {}x{} for monitor {}", origW, origH, monW, monH, pMonitor->m_name);
        }
    }

    // clear the resource after we're done using it (keep alive during seamless startup so secondary monitors share the decode)
    if (!m_seamlessWallpaper)
        EventLoop::mgr()->doLater([this] { m_backgroundResource.reset(); });

    if (m_seamlessWallpaper) {
        // Present the handed-over greeter wallpaper immediately at full opacity on frame 1.
        pMonitor->m_backgroundOpacity->setValueAndWarp(1.F);
    } else {
        // set the animation to start for fading this background in nicely
        pMonitor->m_backgroundOpacity->setValueAndWarp(0.F);
        *pMonitor->m_backgroundOpacity = 1.F;
    }

    return backgroundTexture;
}

void IHyprRenderer::renderBackground(CRenderContext& ctx, PHLMONITOR pMonitor) {
    static auto PRENDERTEX       = CConfigValue<Config::BOOL>("misc:disable_hyprland_logo");
    static auto PBACKGROUNDCOLOR = CConfigValue<Config::INTEGER>("misc:background_color");
    static auto PNOSPLASH        = CConfigValue<Config::BOOL>("misc:disable_splash_rendering");

    if (m_seamlessWallpaper && hasOpaqueBackgroundLayer(pMonitor)) {
        if (pMonitor->m_background)
            pMonitor->m_background.reset();
        bool allCovered = true;
        for (auto const& m : State::monitorState()->monitors()) {
            if (!m || !m->m_enabled)
                continue;
            if (!hasOpaqueBackgroundLayer(m)) {
                allCovered = false;
                break;
            }
        }
        if (allCovered) {
            cancelLoopTimer(m_seamlessBgReleaseTimer);
            m_seamlessWallpaper = false;
            m_seamlessWallpaperPath.clear();
            m_backgroundResource.reset();
        }
    }

    const bool USE_BG_TEX = !*PRENDERTEX || (m_seamlessWallpaper && !hasOpaqueBackgroundLayer(pMonitor));

    if (!USE_BG_TEX || pMonitor->m_backgroundOpacity->isBeingAnimated())
        addPassElement(ctx, makeUnique<CClearPassElement>(CClearPassElement::SClearData{CHyprColor(*PBACKGROUNDCOLOR)}));

    if (USE_BG_TEX) {
        static auto PBACKGROUNDCOLOR = CConfigValue<Config::INTEGER>("misc:background_color");

        if (!pMonitor->m_background)
            pMonitor->m_background = getBackground(ctx, pMonitor);

        if (!pMonitor->m_background)
            addPassElement(ctx, makeUnique<CClearPassElement>(CClearPassElement::SClearData{CHyprColor(*PBACKGROUNDCOLOR)}));
        else {
            CTexPassElement::SRenderData data;
            const double                 MONRATIO = pMonitor->m_transformedSize.x / pMonitor->m_transformedSize.y;
            const double                 WPRATIO  = pMonitor->m_background->m_size.x / pMonitor->m_background->m_size.y;
            Vector2D                     origin;
            double                       scale = 1.0;

            if (MONRATIO > WPRATIO) {
                scale    = pMonitor->m_transformedSize.x / pMonitor->m_background->m_size.x;
                origin.y = (pMonitor->m_transformedSize.y - pMonitor->m_background->m_size.y * scale) / 2.0;
            } else {
                scale    = pMonitor->m_transformedSize.y / pMonitor->m_background->m_size.y;
                origin.x = (pMonitor->m_transformedSize.x - pMonitor->m_background->m_size.x * scale) / 2.0;
            }

            if (MONRATIO != WPRATIO)
                addPassElement(ctx, makeUnique<CClearPassElement>(CClearPassElement::SClearData{CHyprColor(*PBACKGROUNDCOLOR)}));

            data.box = {origin, pMonitor->m_background->m_size * scale};
            data.a   = pMonitor->m_backgroundOpacity->value();
            data.tex = pMonitor->m_background;
            addPassElement(ctx, makeUnique<CTexPassElement>(std::move(data)));
        }
    }

    if (!*PNOSPLASH) {
        auto monitorSize = pMonitor->m_transformedSize;
        if (!pMonitor->m_splash)
            pMonitor->m_splash = renderSplash([this, pMonitor](auto width, auto height, const auto DATA) { return createTexture(width, height, DATA); }, monitorSize.y / 76,
                                              monitorSize.x, monitorSize.y);

        if (pMonitor->m_splash) {
            CTexPassElement::SRenderData data;
            data.box = {{(monitorSize.x - pMonitor->m_splash->m_size.x) / 2.0, monitorSize.y * 0.98 - pMonitor->m_splash->m_size.y}, pMonitor->m_splash->m_size};
            data.tex = pMonitor->m_splash;
            addPassElement(ctx, makeUnique<CTexPassElement>(std::move(data)));
        }
    }
}

void IHyprRenderer::requestBackgroundResource() {
    if (m_backgroundResource)
        return;

    std::string texPath;

    if (m_seamlessWallpaper && !m_seamlessWallpaperPath.empty()) {
        texPath = m_seamlessWallpaperPath;
    } else {
        static auto PNOWALLPAPER    = CConfigValue<Config::BOOL>("misc:disable_hyprland_logo");
        static auto PFORCEWALLPAPER = CConfigValue<Config::INTEGER>("misc:force_default_wallpaper");

        const auto  FORCEWALLPAPER = std::clamp(*PFORCEWALLPAPER, sc<int64_t>(-1), sc<int64_t>(2));

        if (*PNOWALLPAPER)
            return;

        static bool        once        = true;
        static std::string defaultPath = "wall";

        if (once) {
            // get the adequate tex
            if (FORCEWALLPAPER == -1) {
                std::mt19937_64                 engine(time(nullptr));
                std::uniform_int_distribution<> distribution(0, 2);

                defaultPath += std::to_string(distribution(engine));
            } else
                defaultPath += std::to_string(std::clamp(*PFORCEWALLPAPER, sc<int64_t>(0), sc<int64_t>(2)));

            defaultPath += ".png";

            defaultPath = resolveAssetPath(defaultPath);

            once = false;
        }

        texPath = defaultPath;
    }

    if (texPath.empty()) {
        m_backgroundResourceFailed = true;
        return;
    }

    m_backgroundResource  = makeAtomicShared<Hyprgraphics::CImageResource>(texPath);
    m_backgroundWaitState = makeShared<SBackgroundWaitState>();
    auto waitState        = m_backgroundWaitState;

    // doesn't have to be ASP as it's passed
    SP<CMainLoopExecutor> executor = makeShared<CMainLoopExecutor>([this] {
        for (const auto& m : State::monitorState()->monitors()) {
            damageMonitor(m);
        }
    });

    m_backgroundResource->m_events.finished.listenStatic([executor, waitState] {
        // this is in the worker thread.
        {
            std::scoped_lock lk(waitState->mutex);
            waitState->done = true;
        }
        waitState->cv.notify_all();
        executor->signal();
    });

    Render::asyncResourceGatherer()->enqueue(m_backgroundResource);
}

std::string IHyprRenderer::resolveAssetPath(const std::string& filename) {
    std::string fullPath;
    for (auto& e : ASSET_PATHS) {
        std::string     p = std::format("{}/hypr/{}", e, filename);
        std::error_code ec;
        if (std::filesystem::exists(p, ec)) {
            fullPath = p;
            break;
        } else
            LOG(Log::DEBUG, "resolveAssetPath: looking at {} unsuccessful: ec {}", filename, ec.message());
    }

    if (fullPath.empty()) {
        m_failedAssetsNo++;
        LOG(Log::ERR, "resolveAssetPath: looking for {} failed (no provider found)", filename);
        return "";
    }

    return fullPath;
}

SP<ITexture> IHyprRenderer::loadAsset(const std::string& filename) {

    const std::string fullPath = resolveAssetPath(filename);

    if (fullPath.empty())
        return m_missingAssetTexture;

    const auto CAIROSURFACE = cairo_image_surface_create_from_png(fullPath.c_str());

    if (!CAIROSURFACE) {
        m_failedAssetsNo++;
        LOG(Log::ERR, "loadAsset: failed to load {} (corrupt / inaccessible / not png)", fullPath);
        return m_missingAssetTexture;
    }

    auto tex = createTexture(CAIROSURFACE);

    cairo_surface_destroy(CAIROSURFACE);

    return tex;
}

SP<ITexture> IHyprRenderer::getBlurTexture(PHLMONITORREF pMonitor) {
    return pMonitor->resources()->m_blurFB->getTexture();
}

SP<ITexture> IHyprRenderer::getBlurTexture(CRenderContext& ctx) {
    if (ctx.sceneResources())
        return ctx.sceneResources()->blurTexture();
    return ctx.m_data.pMonitor ? getBlurTexture(ctx.m_data.pMonitor) : nullptr;
}

SP<IFramebuffer> IHyprRenderer::getWorkBuffer(CRenderContext& ctx, std::optional<Vector2D> size) {
    const auto resources = ctx.m_data.pMonitor->resources();
    if (ctx.sceneResources() && ctx.sceneResources()->bufferDescription()) {
        const auto& description = *ctx.sceneResources()->bufferDescription();
        return ctx.sceneResources()->prepareWorkBuffer(resources->getUnusedWorkBuffer(description.format, description.imageDescription, size));
    }

    auto framebuffer = size ? resources->getUnusedWorkBuffer(*size) : resources->getUnusedWorkBuffer();
    return ctx.sceneResources() ? ctx.sceneResources()->prepareWorkBuffer(std::move(framebuffer)) : framebuffer;
}

bool IHyprRenderer::floatingWindowHasBackdropOnly(const PHLMONITOR& pMonitor, const PHLWINDOW& pWindow) {
    if (!pMonitor || !pWindow || !pWindow->isFloating())
        return false;

    const auto PWORKSPACE = pWindow->presentation().workspace();
    if (!PWORKSPACE || PWORKSPACE != pMonitor->m_activeWorkspace || pWindow->presentation().onSpecialWorkspace())
        return false;

    if ((pWindow->m_state & WINDOW_STATE_PINNED) || pWindow->presentation().movingFromMonitor() || Fullscreen::controller()->getPresentedFullscreenWindow(PWORKSPACE))
        return false;

    if (pWindow->m_ruleApplicator->dimAround().valueOrDefault())
        return false;

    if (PWORKSPACE->m_renderOffset->isBeingAnimated() || PWORKSPACE->m_renderOffset->value() != Vector2D{} || PWORKSPACE->m_alpha->isBeingAnimated() ||
        PWORKSPACE->m_alpha->value() < 1.F)
        return false;

    if (!Desktop::fadingOutState()->fadeouts().empty())
        return false;

    static auto  PBLURSIZE   = CConfigValue<Config::INTEGER>("decoration:blur:size");
    static auto  PBLURPASSES = CConfigValue<Config::INTEGER>("decoration:blur:passes");
    const int    passes      = std::clamp(sc<int>(*PBLURPASSES), 1, 8);
    const double blurRadius  = sc<double>(std::max<int64_t>(1, *PBLURSIZE)) * sc<double>(1 << passes);
    const double margin      = std::ceil(blurRadius / std::max(0.5, sc<double>(pMonitor->m_scale))) + 24.0;

    const bool   selfTransformed = pWindow->effects().hasActiveTransformers();
    CBox         queryBox        = pWindow->getWindowMainSurfaceBox();
    queryBox.translate(pWindow->presentation().floatingOffset());
    queryBox.expand(margin);

    bool seenSelf = false;
    for (const auto& w : Desktop::windowState()->windows()) {
        if (!w)
            continue;

        if (w == pWindow) {
            seenSelf = true;
            continue;
        }

        if (!w->mapped() || w->isHidden() || !w->presentation().renderPresentation().alphaVisible || !shouldRenderWindow(w, pMonitor))
            continue;

        if (w->presentation().onSpecialWorkspace() || (w->m_state & WINDOW_STATE_PINNED))
            continue;

        // Floating windows are rendered in window-list order after all tiled windows.
        if (w->isFloating() && seenSelf)
            continue;

        if (selfTransformed || w->effects().hasActiveTransformers() || w->m_ruleApplicator->dimAround().valueOrDefault())
            return false;

        CBox otherBox = w->getFullWindowBoundingBox();
        otherBox.translate(w->presentation().floatingOffset());
        if (!otherBox.intersection(queryBox).empty())
            return false;
    }

    return true;
}

bool IHyprRenderer::shouldUseNewBlurOptimizations(CRenderContext& ctx, PHLLS pLayer, PHLWINDOW pWindow) {
    if (ctx.m_renderingSnapshot)
        return false;

    static auto PBLURNEWOPTIMIZE = CConfigValue<Config::BOOL>("decoration:blur:new_optimizations");
    static auto PBLURXRAY        = CConfigValue<Config::BOOL>("decoration:blur:xray");

    if (ctx.readOnlyEffects() ? !ctx.sceneResources()->canPrecomputeBlur() : (!getBlurTexture(ctx) && !preBlurQueued(ctx)))
        return false;

    if (blurProviderRequiresLiveBlur())
        return false;

    if (pWindow && pWindow->m_ruleApplicator->xray().hasValue() && !pWindow->m_ruleApplicator->xray().valueOrDefault())
        return false;

    if (pLayer && pLayer->m_ruleApplicator->xray().valueOrDefault() == 0)
        return false;

    if (*PBLURXRAY)
        return true;

    if (*PBLURNEWOPTIMIZE && pWindow && !pWindow->presentation().onSpecialWorkspace()) {
        if (!pWindow->isFloating())
            return true;

        const auto PMONITOR  = ctx.m_data.pMonitor.lock();
        const bool BLURREADY = ctx.readOnlyEffects() ? (ctx.sceneResources() && (!ctx.sceneResources()->blurDirty() || preBlurQueued(ctx))) :
                                                       (PMONITOR && (!PMONITOR->m_blurFBDirty || preBlurQueued(ctx)));
        if (BLURREADY && floatingWindowHasBackdropOnly(PMONITOR, pWindow))
            return true;
    }

    if ((pLayer && pLayer->m_ruleApplicator->xray().valueOrDefault() == 1) || (pWindow && pWindow->m_ruleApplicator->xray().valueOrDefault()))
        return true;

    return false;
}

void IHyprRenderer::initMissingAssetTexture() {

    const auto CAIROSURFACE = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 512, 512);
    const auto CAIRO        = cairo_create(CAIROSURFACE);

    cairo_set_antialias(CAIRO, CAIRO_ANTIALIAS_NONE);
    cairo_save(CAIRO);
    cairo_set_source_rgba(CAIRO, 0, 0, 0, 1);
    cairo_set_operator(CAIRO, CAIRO_OPERATOR_SOURCE);
    cairo_paint(CAIRO);
    cairo_set_source_rgba(CAIRO, 1, 0, 1, 1);
    cairo_rectangle(CAIRO, 256, 0, 256, 256);
    cairo_fill(CAIRO);
    cairo_rectangle(CAIRO, 0, 256, 256, 256);
    cairo_fill(CAIRO);
    cairo_restore(CAIRO);

    cairo_surface_flush(CAIROSURFACE);

    auto tex = createTexture(CAIROSURFACE);

    cairo_surface_destroy(CAIROSURFACE);
    cairo_destroy(CAIRO);

    m_missingAssetTexture = tex;
}

void IHyprRenderer::initAssets() {
    initMissingAssetTexture();

    m_screencopyDeniedTexture = renderText("Permission denied to share screen", Colors::WHITE, 20);
}

SP<ITexture> IHyprRenderer::renderText(const std::string& text, CHyprColor col, int pt, bool italic, const std::string& fontFamily, int maxWidth, int weight) {
    static auto           FONT = CConfigValue<std::string>("misc:font_family");

    const auto            FONTFAMILY = fontFamily.empty() ? *FONT : fontFamily;
    const auto            FONTSIZE   = pt;
    const auto            COLOR      = col;

    PangoFontMap*         fontMap    = pango_cairo_font_map_get_default();
    PangoContext*         context    = pango_font_map_create_context(fontMap);
    PangoLayout*          layoutText = pango_layout_new(context);
    PangoFontDescription* pangoFD    = pango_font_description_new();
    g_object_unref(context);

    pango_font_description_set_family_static(pangoFD, FONTFAMILY.c_str());
    pango_font_description_set_absolute_size(pangoFD, FONTSIZE * PANGO_SCALE);
    pango_font_description_set_style(pangoFD, italic ? PANGO_STYLE_ITALIC : PANGO_STYLE_NORMAL);
    pango_font_description_set_weight(pangoFD, sc<PangoWeight>(weight));
    pango_layout_set_font_description(layoutText, pangoFD);
    pango_layout_set_text(layoutText, text.c_str(), -1);

    if (maxWidth > 0) {
        pango_layout_set_width(layoutText, maxWidth * PANGO_SCALE);
        pango_layout_set_ellipsize(layoutText, PANGO_ELLIPSIZE_END);
    }

    PangoRectangle rectInk = {}, rectLog = {};
    pango_layout_get_pixel_extents(layoutText, &rectInk, &rectLog);
    int  textW = std::max(rectLog.width, rectInk.x + rectInk.width);
    int  textH = std::max(rectLog.height, rectInk.y + rectInk.height);

    auto CAIROSURFACE = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, textW, textH);
    auto CAIRO        = cairo_create(CAIROSURFACE);

    cairo_set_source_rgba(CAIRO, COLOR.r, COLOR.g, COLOR.b, COLOR.a);
    cairo_move_to(CAIRO, 0, 0);
    pango_cairo_show_layout(CAIRO, layoutText);

    pango_font_description_free(pangoFD);
    g_object_unref(layoutText);

    cairo_surface_flush(CAIROSURFACE);
    auto tex = createTexture(CAIROSURFACE);

    cairo_destroy(CAIRO);
    cairo_surface_destroy(CAIROSURFACE);

    return tex;
}

SP<ITexture> IHyprRenderer::renderText(Hyprgraphics::CTextResource::STextResourceData&& data) {
    auto res = makeAtomicShared<Hyprgraphics::CTextResource>(std::move(data));
    Render::asyncResourceGatherer()->enqueue(res);
    Render::asyncResourceGatherer()->await(res);

    if (!res->m_asset.cairoSurface)
        return nullptr;

    return createTexture(res->m_asset.pixelSize.x, res->m_asset.pixelSize.y, res->m_asset.cairoSurface->data());
}

void IHyprRenderer::ensureLockTexturesRendered(bool load) {
    static bool loaded = false;

    if (loaded == load)
        return;

    loaded = load;

    if (load) {
        // this will cause a small hitch. I don't think we can do much, other than wasting VRAM and having this loaded all the time.
        m_lockDeadTexture  = loadAsset("lockdead.png");
        m_lockDead2Texture = loadAsset("lockdead2.png");
        m_lockDead3Texture = loadAsset("lockdead.png");

        const auto VT = Core::compositor()->getVTNr();

        m_lockTtyTextTexture = renderText(std::format("Running on tty {}", VT.has_value() ? std::to_string(*VT) : "unknown"), CHyprColor{0.9F, 0.9F, 0.9F, 0.7F}, 20, true);
    } else {
        m_lockDeadTexture.reset();
        m_lockDead2Texture.reset();
        m_lockDead3Texture.reset();
        m_lockTtyTextTexture.reset();
    }
}

void IHyprRenderer::renderLockscreen(CRenderContext& ctx, PHLMONITOR pMonitor, const Time::steady_tp& now, const CBox& geometry) {
    TRACY_GPU_ZONE("RenderLockscreen");

    const bool LOCKED = SessionLock::mgr()->isSessionLocked();
    if (!LOCKED) {
        ensureLockTexturesRendered(false);
        return;
    }

    static auto PSESSIONLOCKXRAY = CConfigValue<Config::BOOL>("misc:session_lock_xray");

    renderSessionLockPrimer(ctx, pMonitor);
    if (!*PSESSIONLOCKXRAY)
        SessionLock::mgr()->onLockShieldRenderedOnMonitor(pMonitor->m_id);

    const auto PSLS              = SessionLock::mgr()->getSessionLockSurfaceForMonitor(pMonitor->m_id);
    const bool RENDERLOCKMISSING = PSLS.expired() && SessionLock::mgr()->shallConsiderLockMissing();

    ensureLockTexturesRendered(RENDERLOCKMISSING);

    if (RENDERLOCKMISSING)
        renderSessionLockMissing(ctx, pMonitor);
    else if (PSLS) {
        renderSessionLockSurface(ctx, PSLS, pMonitor, now);
        SessionLock::mgr()->onLockscreenRenderedOnMonitor(pMonitor->m_id);

        // render layers and then their popups for abovelock rule
        for (auto const& lsl : pMonitor->m_layerSurfaceLayers) {
            for (auto const& ls : lsl) {
                renderLayer(ctx, ls.lock(), pMonitor, now, false, true);
            }
        }
        for (auto const& lsl : pMonitor->m_layerSurfaceLayers) {
            for (auto const& ls : lsl) {
                renderLayer(ctx, ls.lock(), pMonitor, now, true, true);
            }
        }
    }
}

void IHyprRenderer::renderSessionLockPrimer(CRenderContext& ctx, PHLMONITOR pMonitor) {
    static auto PSESSIONLOCKXRAY = CConfigValue<Config::BOOL>("misc:session_lock_xray");
    if (*PSESSIONLOCKXRAY)
        return;

    CRectPassElement::SRectData data;
    data.color = CHyprColor(0, 0, 0, 1.f);
    data.box   = CBox{{}, pMonitor->m_transformedSize};

    addPassElement(ctx, makeUnique<CRectPassElement>(data));
}

void IHyprRenderer::renderSessionLockMissing(CRenderContext& ctx, PHLMONITOR pMonitor) {
    if (Core::compositor()->m_startLocked && !Core::compositor()->m_startLockedCommand.empty())
        return;

    const bool ANY_PRESENT = SessionLock::mgr()->anySessionLockSurfacesPresent();

    // ANY_PRESENT: render image2, without instructions. Lock still "alive", unless texture dead
    // else: render image, with instructions. Lock is gone.
    CBox                         monbox = {{}, pMonitor->m_transformedSize};
    CTexPassElement::SRenderData data;
    if (Core::compositor()->m_startLocked && Core::compositor()->m_startLockedCommand.empty())
        data.tex = m_lockDead3Texture;
    else
        data.tex = (ANY_PRESENT) ? m_lockDead2Texture : m_lockDeadTexture;
    data.box = monbox;
    data.a   = 1;

    addPassElement(ctx, makeUnique<CTexPassElement>(data));

    if (!ANY_PRESENT && m_lockTtyTextTexture) {
        // also render text for the tty number
        CBox texbox = {{}, m_lockTtyTextTexture->m_size};
        data.tex    = m_lockTtyTextTexture;
        data.box    = texbox;

        addPassElement(ctx, makeUnique<CTexPassElement>(std::move(data)));
    }
}

bool IHyprRenderer::beginRender(PHLMONITOR pMonitor, CRegion& damage, eRenderMode mode, SP<IHLBuffer> buffer, SP<IFramebuffer> fb, bool simple, const SRenderOptions& options,
                                std::optional<Monitor::CDamageRing::CTransaction>* damageTransaction) {
    if (m_context.active()) {
        LOG(Log::ERR, "Cannot begin rendering while a render context is active");
        return false;
    }

    const auto RESOURCES = pMonitor->resources();
    if (!m_context.begin(options.sceneResources ? options.sceneResources : RESOURCES->sceneResources()))
        return false;

    bool              started = false;
    const CScopeGuard cleanup([&] {
        if (!started)
            abortRender();
    });

    if (m_context.readOnlyEffects()) {
        if (mode == RENDER_MODE_NORMAL || (mode == RENDER_MODE_FULL_FAKE ? !fb : !buffer)) {
            LOG(Log::ERR, "Isolated scene resources require an offscreen destination");
            return false;
        }
        initRender();
        if (!RESOURCES->prepareSceneResources(*m_context.sceneResources()))
            return false;
    }

    m_context.m_mode                    = mode;
    m_context.m_data.pMonitor           = pMonitor;
    m_context.m_data.mouseZoomFactor    = options.mouseZoomFactor;
    m_context.m_data.mouseZoomUseMouse  = options.mouseZoomUseMouse;
    m_context.m_data.useNearestNeighbor = options.useNearestNeighbor;

    if (simple) {
        m_context.m_data.fbSize = fb ? fb->m_size : buffer->m_texture->m_size;
        setProjectionType(m_context, RPT_EXPORT);
    } else
        setProjectionType(m_context, RPT_MONITOR);

    if (m_context.readOnlyEffects())
        damage = CRegion{CBox{{}, simple ? m_context.m_data.fbSize : pMonitor->m_transformedSize}};

    const bool HAS_MIRROR_FB = RESOURCES->hasMirrorFB();

    if (!m_context.readOnlyEffects() && HAS_MIRROR_FB && !RESOURCES->shouldKeepMirrorFB())
        RESOURCES->releaseMirrorFB();

    if (m_context.m_mode == RENDER_MODE_FULL_FAKE) {
        started = beginFullFakeRenderInternal(m_context, pMonitor, damage, fb, simple);
        return started;
    }

    int bufferAge = 0;

    if (!buffer) {
        m_context.m_currentBuffer = pMonitor->m_output->swapchain->next(&bufferAge);
        if (!m_context.m_currentBuffer) {
            LOG(Log::ERR, "Failed to acquire swapchain buffer for {}", pMonitor->m_name);
            return false;
        }
        m_context.m_swapchainAcquired = true;
    } else
        m_context.m_currentBuffer = buffer;

    initRender();

    if (!initRenderBuffer(m_context, m_context.m_currentBuffer, pMonitor->m_output->state->state().drmFormat)) {
        LOG(Log::ERR, "failed to start a render pass for output {}, no RBO could be obtained", pMonitor->m_name);
        return false;
    }

    std::optional<Monitor::CDamageRing::CTransaction> transaction;
    if (m_context.m_mode == RENDER_MODE_NORMAL) {
        transaction.emplace(pMonitor->m_damage.beginTransaction());
        damage = transaction->getBufferDamage(bufferAge);

        if (pMonitor->needsACopyFB())
            damage.add(pMonitor->resources()->pendingMirrorFBDamage());
    }

    const auto res = beginRenderInternal(m_context, pMonitor, damage, simple);
    if (!res)
        return false;

    static bool initial = true;
    if (initial) {
        initAssets();
        initial = false;
    }

    if (transaction) {
        if (damageTransaction)
            *damageTransaction = std::move(transaction);
        else
            transaction->commit();
    }

    started = true;
    return true;
}

void IHyprRenderer::abortRender() {
    if (!m_context.active())
        return;

    if (m_context.m_swapchainAcquired)
        m_context.m_data.pMonitor->m_output->swapchain->rollback();

    finishRender();
}

void IHyprRenderer::syncPendingBufferUses() {
    ;
}

void IHyprRenderer::finishRender() {
    if (m_context.m_currentRenderbuffer)
        m_context.m_currentRenderbuffer->unbind();
    m_context.reset();
}

CRenderContext& IHyprRenderer::context() {
    return m_context;
}

void IHyprRenderer::setDamage(CRenderContext& ctx, const CRegion& damage_, std::optional<CRegion> finalDamage) {
    ctx.m_data.damage.set(damage_);
    ctx.m_data.finalDamage.set(finalDamage.value_or(damage_));
}

static Mat3x3 getFBProjection(PHLMONITORREF pMonitor, const Vector2D& size) {
    if (pMonitor->m_transform == WL_OUTPUT_TRANSFORM_NORMAL)
        return Mat3x3::identity();

    const Vector2D tfmd = pMonitor->m_transform % 2 == 1 ? Vector2D{size.y, size.x} : size;
    return Mat3x3::identity().translate(size / 2.0).transform(Math::wlTransformToHyprutils(pMonitor->m_transform)).translate(-tfmd / 2.0);
}

void IHyprRenderer::setProjectionType(CRenderContext& ctx, const Vector2D& fbSize) {
    ctx.m_data.fbSize = fbSize;
    setProjectionType(ctx, RPT_FB);
}

void IHyprRenderer::setProjectionType(CRenderContext& ctx, eRenderProjectionType projectionType) {
    ctx.m_data.projectionType = projectionType;
    switch (projectionType) {
        case RPT_MONITOR:
        case RPT_EXPORT: ctx.m_data.targetProjection = Mat3x3::identity(); break;
        case RPT_OUTPUT: ctx.m_data.targetProjection = ctx.m_data.pMonitor->getTransformMatrix(); break;
        case RPT_FB: ctx.m_data.targetProjection = getFBProjection(ctx.m_data.pMonitor, ctx.m_data.fbSize); break;
        default: UNREACHABLE();
    }
}

void IHyprRenderer::prepareOffscreenRenderContext(CRenderContext& ctx, const Vector2D& size, bool setExportProjection) {
    ctx.m_data.fbSize = size;
    if (setExportProjection)
        setProjectionType(ctx, RPT_EXPORT);
    ctx.m_data.transformDamage = false;
    setViewport(0, 0, sc<int>(size.x), sc<int>(size.y));
}

Mat3x3 IHyprRenderer::getBoxProjection(CRenderContext& ctx, const CBox& box, std::optional<eTransform> transform) {
    return ctx.m_data.targetProjection.projectBox(box, transform.value_or(HYPRUTILS_TRANSFORM_NORMAL), box.rot);
}

Mat3x3 IHyprRenderer::projectBoxToTarget(CRenderContext& ctx, const CBox& box, std::optional<eTransform> transform) {
    const auto TARGET_SIZE = ctx.m_data.projectionType == RPT_MONITOR ? ctx.m_data.pMonitor->m_transformedSize : ctx.m_data.fbSize;
    const auto OUTPUT_PROJECTION =
        ctx.m_data.projectionType == RPT_OUTPUT ? ctx.m_data.pMonitor->getScaleMatrix() : Mat3x3::outputProjection(TARGET_SIZE, HYPRUTILS_TRANSFORM_NORMAL);

    return OUTPUT_PROJECTION.copy().multiply(getBoxProjection(ctx, box, transform));
}

SP<IFramebuffer> IHyprRenderer::blurMainFramebuffer(CRenderContext& ctx, float strength, const CRegion& originalDamage, const SBlurContext& context) {
    const auto renderTarget = ctx.m_data.currentFB;
    const auto blurSource   = !ctx.m_backdropCaptures.empty() && ctx.m_backdropCaptures.back().framebuffer ? ctx.m_backdropCaptures.back().framebuffer : renderTarget;

    if (!blurSource || !blurSource->getTexture()) {
        LOG(Log::ERR, "BUG THIS: null fb texture while attempting to blur main fb?! (introspection off?!)");
        if (ctx.sceneResources())
            return ctx.sceneResources()->blurTexture() ? ctx.sceneResources()->blurFramebuffer() : nullptr;
        const auto blurFB = ctx.m_data.pMonitor->resources()->m_blurFB;
        return (blurFB && blurFB->isAllocated()) ? blurFB : nullptr;
    }

    auto guard = bindTempFB(ctx, renderTarget); // blurFramebuffer messes with FB bindings
    return blurFramebuffer(ctx, blurSource, strength, originalDamage, context);
}

void IHyprRenderer::copyFramebufferRegion(CRenderContext& ctx, const SP<IFramebuffer>& src, const SP<IFramebuffer>& dst, const CRegion& region) {
    if (!src || !dst || !src->getTexture() || region.empty())
        return;

    const auto                   backend    = glBackend();
    const auto                   savedBlend = backend && backend->blendEnabled();
    GL::CFramebufferBindingGuard bindings{backend};
    auto                         state = ctx.saveDrawState();
    CScopeGuard                  restoreBlend{[this, savedBlend] { blend(savedBlend); }};

    const auto                   srcGL = dynamicPointerCast<GL::CGLFramebuffer>(src);
    const auto                   dstGL = dynamicPointerCast<GL::CGLFramebuffer>(dst);
    if (backend && srcGL && dstGL && srcGL->getFBID() != 0 && dstGL->getFBID() != 0 && srcGL->m_size == dstGL->m_size && srcGL->m_drmFormat == dstGL->m_drmFormat) {
        backend->disableScissor();
        backend->bindFramebuffer(GL_READ_FRAMEBUFFER, srcGL->getFBID());
        backend->bindFramebuffer(GL_DRAW_FRAMEBUFFER, dstGL->getFBID());
        region.forEachRect(
            [](const auto& RECT) { glBlitFramebuffer(RECT.x1, RECT.y1, RECT.x2, RECT.y2, RECT.x1, RECT.y1, RECT.x2, RECT.y2, GL_COLOR_BUFFER_BIT, GL_NEAREST); });
    } else {
        bindFB(ctx, dst);
        ctx.m_data.damage             = region;
        ctx.m_data.renderModif        = {};
        ctx.m_data.useNearestNeighbor = true;
        blend(false);
        renderOffToMain(ctx, src);
    }
}

void IHyprRenderer::beginBackdropScope(CRenderContext& ctx, SP<SBackdropScope> scope) {
    RASSERT(scope, "Cannot begin a null backdrop scope");

    if (ctx.m_renderingSnapshot && !ctx.m_backdropCaptures.empty() && ctx.m_backdropCaptures.back().framebuffer) {
        ctx.m_backdropCaptures.emplace_back(CRenderContext::SBackdropCapture{.scope = std::move(scope), .framebuffer = ctx.m_backdropCaptures.back().framebuffer});
        return;
    }

    SP<IFramebuffer> backdrop;
    if (scope->required && !scope->damage.empty() && ctx.m_data.currentFB && ctx.m_data.currentFB->getTexture()) {
        CRegion copyDamage;
        if (scope->usesDefaultBlurVariant || scope->blurVariantMask != 0) {
            if (scope->usesDefaultBlurVariant) {
                CRegion exp = scope->damage.copy();
                expandBlurDamage(ctx, std::nullopt, exp);
                copyDamage.add(exp);
            }
            for (uint32_t i = 0; i < sc<uint32_t>(eBlurType::BLUR_TYPE_COUNT); ++i) {
                if (scope->blurVariantMask & (1U << i)) {
                    CRegion exp = scope->damage.copy();
                    expandBlurDamage(ctx, sc<eBlurType>(i), exp);
                    copyDamage.add(exp);
                }
            }
        } else {
            copyDamage = scope->damage.copy();
            expandBlurDamage(ctx, copyDamage);
        }
        copyDamage.expand(8.F);
        copyDamage.intersect(CBox{{}, ctx.m_data.pMonitor->m_transformedSize});

        if (!copyDamage.empty()) {
            backdrop = getWorkBuffer(ctx);
            if (backdrop) {
                copyFramebufferRegion(ctx, ctx.m_data.currentFB, backdrop, copyDamage);
            } else {
                static bool warned = false;
                if (!warned) {
                    warned = true;
                    LOG(Log::WARN, "Failed to allocate a clean backdrop buffer; live blur will include the current window's rendered content");
                }
            }
        }
    }

    ctx.m_backdropCaptures.emplace_back(CRenderContext::SBackdropCapture{.scope = std::move(scope), .framebuffer = std::move(backdrop)});
}

void IHyprRenderer::endBackdropScope(CRenderContext& ctx, SP<SBackdropScope> scope) {
    RASSERT(!ctx.m_backdropCaptures.empty() && ctx.m_backdropCaptures.back().scope == scope, "Unbalanced runtime backdrop scope");
    ctx.m_backdropCaptures.pop_back();
}

void IHyprRenderer::scheduleFrameForAnimatedBlur(CRenderContext& ctx, const CRegion& damage, bool usesPrecomputedBlur) {
    const auto monitor = ctx.m_data.pMonitor;
    if (ctx.readOnlyEffects() || ctx.m_mode != RENDER_MODE_NORMAL || !monitor || monitor->isMirror() || damage.empty())
        return;

    if (usesPrecomputedBlur)
        monitor->m_blurFBDirty = true;

    monitor->addDamage(damage);
}

void IHyprRenderer::preBlurForCurrentMonitor(CRenderContext& ctx, const CRegion& fakeDamage) {
    const auto blurredFB   = blurMainFramebuffer(ctx, 1, fakeDamage);
    const auto blurredTex  = blurredFB ? blurredFB->getTexture() : nullptr;
    const auto resources   = ctx.sceneResources();
    const auto destination = (resources && resources->isolated()) ? resources->blurFramebuffer() :
        (ctx.m_data.pMonitor ? ctx.m_data.pMonitor->resources()->ensureBlurFB() : nullptr);
    if (!blurredTex || !destination || !destination->isAllocated())
        return;

    const Vector2D monSize = ctx.m_data.pMonitor->m_transformedSize;
    const Vector2D dstSize = destination->m_size;
    CRegion        dstDamage{fakeDamage};
    if (monSize.x > 0.0 && monSize.y > 0.0 && dstSize != monSize) {
        dstDamage.scale({dstSize.x / monSize.x, dstSize.y / monSize.y});
        dstDamage.expand(1.0);
        dstDamage.intersect(CBox{0.0, 0.0, dstSize.x, dstSize.y});
    }

    // render onto blurFB at destination resolution (half-res for monitor m_blurFB)
    if (!dstDamage.empty()) {
        const auto backend = glBackend();
        const auto srcGL   = dynamicPointerCast<GL::CGLFramebuffer>(blurredFB);
        const auto dstGL   = dynamicPointerCast<GL::CGLFramebuffer>(destination);

        if (backend && srcGL && dstGL && srcGL->getFBID() != 0 && dstGL->getFBID() != 0 && srcGL->m_size == dstGL->m_size && srcGL->m_drmFormat == dstGL->m_drmFormat) {
            GL::CFramebufferBindingGuard bindings{backend};
            backend->disableScissor();
            backend->bindFramebuffer(GL_READ_FRAMEBUFFER, srcGL->getFBID());
            backend->bindFramebuffer(GL_DRAW_FRAMEBUFFER, dstGL->getFBID());
            dstGL->clearAfterInvalidation();
            dstDamage.forEachRect(
                [](const auto& rect) { glBlitFramebuffer(rect.x1, rect.y1, rect.x2, rect.y2, rect.x1, rect.y1, rect.x2, rect.y2, GL_COLOR_BUFFER_BIT, GL_NEAREST); });
        } else {
            auto              guard      = bindTempFB(ctx, destination);
            auto              state      = ctx.saveDrawState();
            const bool        savedBlend = backend && backend->blendEnabled();
            const CScopeGuard restoreBlend([this, savedBlend] { blend(savedBlend); });
            blend(false);

            ctx.m_data.fbSize          = dstSize;
            setProjectionType(ctx, RPT_EXPORT);
            ctx.m_data.transformDamage = false;

            draw(ctx,
                 CTexPassElement::SRenderData{
                     .tex    = blurredTex,
                     .box    = CBox{0, 0, dstSize.x, dstSize.y},
                     .damage = dstDamage,
                 },
                 dstDamage);
        }
    }

    if (resources)
        resources->completePreBlur();
    else {
        ctx.m_data.pMonitor->m_blurFBDirty        = false;
        ctx.m_data.pMonitor->m_blurFBShouldRender = false;
    }
}

static bool isSDR2HDR(CRenderContext& ctx, const NColorManagement::SImageDescription& imageDescription, const NColorManagement::SImageDescription& targetImageDescription) {
    // might be too strict
    return (imageDescription.transferFunction == NColorManagement::CM_TRANSFER_FUNCTION_SRGB ||
            imageDescription.transferFunction == NColorManagement::CM_TRANSFER_FUNCTION_GAMMA22) &&
        (targetImageDescription.transferFunction == NColorManagement::CM_TRANSFER_FUNCTION_ST2084_PQ ||
         targetImageDescription.transferFunction == NColorManagement::CM_TRANSFER_FUNCTION_HLG ||
         (targetImageDescription.transferFunction == NColorManagement::CM_TRANSFER_FUNCTION_EXT_LINEAR &&
          ctx.m_data.pMonitor->m_imageDescription->value().transferFunction == NColorManagement::CM_TRANSFER_FUNCTION_ST2084_PQ));
}

void IHyprRenderer::clearCMSettingsCache(CRenderContext& ctx) {
    ctx.m_cmSettingsCache.clear();
}

SCMSettings IHyprRenderer::getCMSettings(CRenderContext& ctx, const NColorManagement::PImageDescription imageDescription,
                                         const NColorManagement::PImageDescription targetImageDescription, SP<CWLSurfaceResource> surface, bool modifySDR, float sdrMinLuminance,
                                         int sdrMaxLuminance, bool shouldUseSurface) {
    const auto srcId = imageDescription->id();
    const auto dstId = targetImageDescription->id();
    void*      sPtr  = shouldUseSurface ? ctx.m_data.surface.get() : nullptr;

    for (auto const& entry : ctx.m_cmSettingsCache) {
        if (entry.srcDescId == srcId && entry.dstDescId == dstId && entry.surfacePtr == sPtr && entry.modifySDR == modifySDR && entry.sdrMinLuminance == sdrMinLuminance &&
            entry.sdrMaxLuminance == sdrMaxLuminance)
            return entry.settings;
    }

    const auto                          sdrEOTF = NTransferFunction::fromConfig();
    NColorManagement::eTransferFunction srcTF;

    int                                 tonemapMode = shouldUseSurface && ctx.m_data.currentWindow ? ctx.m_data.currentWindow->m_ruleApplicator->tonemap().valueOr(1) : 1;
    if (ctx.m_captureTonemap)
        tonemapMode = 1;

    if (shouldUseSurface && ctx.m_data.surface.valid() &&
        (imageDescription->value().transferFunction == CM_TRANSFER_FUNCTION_GAMMA22 || imageDescription->value().transferFunction == CM_TRANSFER_FUNCTION_SRGB)) {
        if (ctx.m_data.surface->m_colorManagement.valid()) {
            if (sdrEOTF == NTransferFunction::TF_FORCED_GAMMA22 && imageDescription->value().transferFunction == NColorManagement::eTransferFunction::CM_TRANSFER_FUNCTION_SRGB)
                srcTF = NColorManagement::eTransferFunction::CM_TRANSFER_FUNCTION_GAMMA22;
            else
                srcTF = imageDescription->value().transferFunction;
        } else if (sdrEOTF == NTransferFunction::TF_SRGB)
            srcTF = NColorManagement::eTransferFunction::CM_TRANSFER_FUNCTION_SRGB;
        else if (sdrEOTF == NTransferFunction::TF_GAMMA22 || sdrEOTF == NTransferFunction::TF_FORCED_GAMMA22)
            srcTF = NColorManagement::eTransferFunction::CM_TRANSFER_FUNCTION_GAMMA22;
        else
            srcTF = imageDescription->value().transferFunction;
    } else
        srcTF = imageDescription->value().transferFunction;

    const bool  needsSDRmod     = modifySDR && isSDR2HDR(ctx, imageDescription->value(), targetImageDescription->value());
    const float maxLuminance    = imageDescription->value().getContentMaxLuminance(imageDescription->value().luminances.max > 0 ? imageDescription->value().luminances.max :
                                                                                                                                  imageDescription->value().luminances.reference);
    const auto  dstMaxLuminance = targetImageDescription->value().luminances.max > 0 ? targetImageDescription->value().luminances.max : 10000;

    auto        matrix = imageDescription->getPrimaries()->convertMatrix(targetImageDescription->getPrimaries());
    auto        toXYZ  = targetImageDescription->getPrimaries()->value().toXYZ();

    const bool  needsMod = needsSDRmod &&
        ((ctx.m_data.pMonitor->m_sdrSaturation > 0 && ctx.m_data.pMonitor->m_sdrSaturation != 1.0f) ||
         (ctx.m_data.pMonitor->m_sdrBrightness > 0 && ctx.m_data.pMonitor->m_sdrBrightness != 1.0f));

    const float srcTFMin = imageDescription->value().getTFMinLuminance(needsSDRmod ? sdrMinLuminance : -1);
    const float srcTFMax = imageDescription->value().getTFMaxLuminance(needsSDRmod ? sdrMaxLuminance : -1);

    // in HDR, we need to map the sources reference white onto the target by scaling srcTFRange
    const bool SRC_IS_HDR = srcTF == NColorManagement::CM_TRANSFER_FUNCTION_ST2084_PQ || srcTF == NColorManagement::CM_TRANSFER_FUNCTION_HLG ||
        srcTF == NColorManagement::CM_TRANSFER_FUNCTION_EXT_LINEAR;
    const float SRC_REF = SRC_IS_HDR ? sc<float>(std::max(1U, imageDescription->value().luminances.reference)) : imageDescription->value().getTFRefLuminance();

    // HDR -> SDR captures of an HDR output: map the output's SDR black and white to the capture's, like the mirror copy
    const auto& MON_DESC   = ctx.m_data.pMonitor->m_imageDescription->value();
    const auto  DST_TF     = targetImageDescription->value().transferFunction;
    const bool  ANCHOR_SDR = ctx.m_captureTonemap && SRC_IS_HDR && MON_DESC.transferFunction == NColorManagement::CM_TRANSFER_FUNCTION_ST2084_PQ &&
        (DST_TF == NColorManagement::CM_TRANSFER_FUNCTION_SRGB || DST_TF == NColorManagement::CM_TRANSFER_FUNCTION_GAMMA22);
    const float SDR_WHITE          = sc<float>(std::max(1, sdrMaxLuminance));
    const float DST_REF            = sc<float>(targetImageDescription->value().luminances.reference);
    const float REF_SCALE          = needsSDRmod ? 1.F : ANCHOR_SDR ? sc<float>(std::max(1U, MON_DESC.luminances.reference)) / SRC_REF * DST_REF / SDR_WHITE : DST_REF / SRC_REF;
    const float SRC_MAX            = SRC_IS_HDR ? maxLuminance : srcTFMax;
    const float scaledMaxLuminance = SRC_MAX * REF_SCALE;

    const bool  needsTonemap = scaledMaxLuminance >= dstMaxLuminance * 1.01;

    // map black and reference white to the output. Linear work buffers start at 0, use the black level of the final output there
    const bool  IS_BT1886  = srcTF == NColorManagement::CM_TRANSFER_FUNCTION_BT1886;
    const bool  MAP_BLACK  = !needsSDRmod && (IS_BT1886 || srcTF == NColorManagement::CM_TRANSFER_FUNCTION_SRGB || srcTF == NColorManagement::CM_TRANSFER_FUNCTION_GAMMA22);
    const auto  BLACK_DESC = MAP_BLACK && targetImageDescription->value().transferFunction == NColorManagement::CM_TRANSFER_FUNCTION_EXT_LINEAR ?
        ctx.m_data.pMonitor->m_imageDescription :
        targetImageDescription;
    const float SRC_MIN    = MAP_BLACK ? BLACK_DESC->value().getTFMinLuminance() : srcTFMin * REF_SCALE;
    const float SRC_MAX_NITS =
        MAP_BLACK ? NColorManagement::mapBlackAndRefWhite(srcTFMin, srcTFMax, SRC_REF, SRC_MIN, targetImageDescription->value().luminances.reference) : srcTFMax * REF_SCALE;
    const auto MIRROR_TEX = ctx.m_data.mainFB ? ctx.m_data.mainFB->getMirrorTexture() : nullptr;

    auto       result = SCMSettings{
        .sourceTF        = srcTF,
        .targetTF        = targetImageDescription->value().transferFunction,
        .mirrorTF        = MIRROR_TEX && MIRROR_TEX->m_imageDescription ? MIRROR_TEX->m_imageDescription->value().transferFunction : NColorManagement::CM_TRANSFER_FUNCTION_SRGB,
        .srcTFRange      = {.min = SRC_MIN, .max = SRC_MAX_NITS},
        .dstTFRange      = {.min = ANCHOR_SDR ? std::max(0.F, sdrMinLuminance) * DST_REF / SDR_WHITE :
                                                targetImageDescription->value().getTFMinLuminance(needsSDRmod ? sdrMinLuminance : -1),
                            .max = targetImageDescription->value().getTFMaxLuminance(needsSDRmod ? sdrMaxLuminance : -1)},
        .bt1886Black     = IS_BT1886 ? std::pow(srcTFMin / srcTFMax, 1.F / 2.4F) : 0.F,
        .dstRefLuminance = targetImageDescription->value().luminances.reference,
        .convertMatrix   = matrix.mat(),

        .needsTonemap            = tonemapMode != 0 && needsTonemap,
        .tonemapMode             = tonemapMode,
        .maxLuminance            = needsTonemap && tonemapMode == 2 ? dstMaxLuminance : scaledMaxLuminance,
        .dstMaxLuminance         = dstMaxLuminance,
        .dstPrimaries2XYZ        = toXYZ.mat(),
        .needsSDRmod             = needsMod,
        .sdrSaturation           = needsSDRmod && ctx.m_data.pMonitor->m_sdrSaturation > 0 ? ctx.m_data.pMonitor->m_sdrSaturation : 1.0f,
        .sdrBrightnessMultiplier = needsSDRmod && ctx.m_data.pMonitor->m_sdrBrightness > 0 ? ctx.m_data.pMonitor->m_sdrBrightness : 1.0f,
    };

    ctx.m_cmSettingsCache.push_back({
        .srcDescId       = srcId,
        .dstDescId       = dstId,
        .surfacePtr      = sPtr,
        .modifySDR       = modifySDR,
        .sdrMinLuminance = sdrMinLuminance,
        .sdrMaxLuminance = sdrMaxLuminance,
        .settings        = result,
    });

    return result;
}

void IHyprRenderer::renderMirrored(CRenderContext& ctx) {
    auto monitor  = ctx.m_data.pMonitor;
    auto mirrored = monitor->m_mirrorOf;

    // saveBufferForMirror should create it
    if (!mirrored->resources()->hasMirrorFB())
        return;

    const double scale  = std::min(monitor->m_transformedSize.x / mirrored->m_transformedSize.x, monitor->m_transformedSize.y / mirrored->m_transformedSize.y);
    CBox         monbox = {0, 0, mirrored->m_transformedSize.x * scale, mirrored->m_transformedSize.y * scale};

    monbox.x = (monitor->m_transformedSize.x - monbox.w) / 2;
    monbox.y = (monitor->m_transformedSize.y - monbox.h) / 2;

    const auto MIRROR_TEX = mirrored->resources()->getMirrorTexture();

    addPassElement(ctx, makeUnique<CClearPassElement>(CClearPassElement::SClearData{CHyprColor(0, 0, 0, 0)}));

    CTexPassElement::SRenderData data;
    data.tex = MIRROR_TEX;
    data.box = monbox;

    addPassElement(ctx, makeUnique<CTexPassElement>(std::move(data)));
}

bool Render::canUseCursorOnlyFastPath(const SCursorOnlyCommitInput& in) {
    if (!in.commit || !in.drmBackend || !in.hasOutputBuffer || in.pendingPageFlip)
        return false;

    if (in.hasDamage || in.forceFullFrames > 0 || in.deferInitialCommit || in.softwareCursorLocked || in.shouldTear || in.directScanoutActive || in.pendingFrame ||
        in.hasActiveAnimation || in.outputCaptured || in.isMirror || in.hasMirrors || in.needsReconfig || in.stateUpdatesPending)
        return false;

    if ((in.committedProperties & CURSOR_ONLY_OUTPUT_PROPS) == 0)
        return false;

    if ((in.committedProperties & ~CURSOR_ONLY_OUTPUT_PROPS) != 0)
        return false;

    return true;
}

bool Render::canUseDamageLessFastPath(const SCursorOnlyCommitInput& in) {
    if (in.committedProperties != 0)
        return false;

    if (in.hasDamage || in.forceFullFrames > 0 || in.deferInitialCommit || in.shouldTear || in.directScanoutActive || in.pendingFrame || in.hasActiveAnimation ||
        in.outputCaptured || in.isMirror || in.hasMirrors || in.needsReconfig || in.stateUpdatesPending)
        return false;

    return true;
}

void IHyprRenderer::renderMonitor(PHLMONITOR pMonitor, bool commit) {
    if (m_renderingMonitor || m_context.active() || !pMonitor)
        return;

    // Hooks outside a render session must not re-enter monitor orchestration.
    m_renderingMonitor = true;
    const CScopeGuard                            monitorRenderGuard([this] { m_renderingMonitor = false; });

    static std::chrono::steady_clock::time_point renderStart        = std::chrono::steady_clock::now();
    static std::chrono::steady_clock::time_point renderStartOverlay = std::chrono::steady_clock::now();
    static std::chrono::steady_clock::time_point endRenderOverlay   = std::chrono::steady_clock::now();

    static auto                                  PDEBUGOVERLAY       = CConfigValue<Config::BOOL>("debug:overlay");
    static auto                                  PDAMAGETRACKINGMODE = CConfigValue<Config::INTEGER>("debug:damage_tracking");
    static auto                                  PDAMAGEBLINK        = CConfigValue<Config::BOOL>("debug:damage_blink");
    static auto                                  PSOLDAMAGE          = CConfigValue<Config::BOOL>("debug:render_solitary_wo_damage");
    static auto                                  PVFR                = CConfigValue<Config::BOOL>("debug:vfr");

    static int                                   damageBlinkCleanup = 0; // because double-buffered

    if (pMonitor->m_pixelSize.x < 1 || pMonitor->m_pixelSize.y < 1) {
        LOG(Log::ERR, "Refusing to render a monitor because of an invalid pixel size: {}", pMonitor->m_pixelSize);
        return;
    }

    if (!*PDAMAGEBLINK)
        damageBlinkCleanup = 0;

    if (*PDEBUGOVERLAY == 1)
        renderStart = std::chrono::steady_clock::now();

    if (!Core::compositor()->m_sessionActive)
        return;

    Event::bus()->m_events.render.preChecks.emit(pMonitor);

    if (Animation::mgr())
        Animation::mgr()->frameTick(pMonitor);

    {
        static bool once = true;
        if (once) {
            Event::bus()->m_events.start.emit();
            once = false;
        }
    }

    pMonitor->flushDirty();

    const auto TRANSACTION = WP<Monitor::CMonitorWindowTransaction>(pMonitor->m_windowTransaction);
    if (TRANSACTION)
        TRANSACTION->onPreRender();
    const CScopeGuard transactionGuard([TRANSACTION] {
        if (TRANSACTION)
            TRANSACTION->onPostRender();
    });

    // needsFrame can be cleared by commits that didnt consume our damage like a
    // commit while a pageflip was in flight, so pending damage must keep the frame alive.
    if (!pMonitor->m_output->needsFrame && pMonitor->m_forceFullFrames == 0 && !pMonitor->m_damage.hasChanged())
        return;

    if (!pMonitor->m_commitCoordinator->canBeginFrame()) {
        pMonitor->m_pendingFrame = true;
        return;
    }

    if (*PDEBUGOVERLAY == 1)
        Debug::overlay()->frameData(pMonitor);

    // tearing and DS first
    const bool MISSION_ACTIVE          = g_pMissionControl && g_pMissionControl->shouldRender(pMonitor);
    bool       shouldTear              = !MISSION_ACTIVE && pMonitor->updateTearing();
    const bool canAttemptDirectScanout = !MISSION_ACTIVE && !pMonitor->m_deferInitialCommit && pMonitor->canAttemptDirectScanoutFast();
    const auto presentationMode =
        shouldTear ? Aquamarine::eOutputPresentationMode::AQ_OUTPUT_PRESENTATION_IMMEDIATE : Aquamarine::eOutputPresentationMode::AQ_OUTPUT_PRESENTATION_VSYNC;
    if (pMonitor->m_output->state->state().presentationMode != presentationMode)
        pMonitor->m_output->state->setPresentationMode(presentationMode);

    if (canAttemptDirectScanout) {
        handleFullscreenSettings(pMonitor);
        if (pMonitor->attemptDirectScanout()) {
            return;
        } else if (!pMonitor->m_lastScanout.expired() || pMonitor->m_directScanoutIsActive)
            pMonitor->handleDSleave();
    }

#ifdef AQUAMARINE_HAS_PLANE_BOXES
    if (pMonitor->m_output && pMonitor->m_output->state && !pMonitor->m_directScanoutIsActive)
        pMonitor->m_output->state->clearPrimaryBox();
#endif

    const auto NOW = Time::steadyNow();

    if (!shouldRenderMonitor(pMonitor) && damageBlinkCleanup == 0)
        return;

    const auto& OUTPUT_STATE     = pMonitor->m_output->state->state();
    const bool  OUTPUT_CAPTURED  = Screenshare::mgr() && Screenshare::mgr()->isOutputBeingCaptured(pMonitor);
    const bool  HAS_ACTIVE_ANIM  = Animation::mgr() && Animation::mgr()->hasActiveAnimationFor(pMonitor, MISSION_ACTIVE);
    const bool  ZOOM_ACTIVE      = pMonitor->m_cursorZoom->value() != 1.F || pMonitor->m_zoomAnimProgress->value() != 1.F || pMonitor->m_zoomController.m_softwareCursorLocked ||
        pMonitor->m_zoomAnimFrameCounter < 5;
    const bool  DPMS_ANIM_ACTIVE = pMonitor->m_dpmsBlackOpacity->value() != 0.F || pMonitor->m_pendingDpmsAnimation;
    const bool  DEBUG_OR_FULL    = *PDEBUGOVERLAY == 1 || *PDAMAGEBLINK || damageBlinkCleanup > 0 || *PVFR == 0 || *PDAMAGETRACKINGMODE == DAMAGE_TRACKING_NONE ||
        *PDAMAGETRACKINGMODE == DAMAGE_TRACKING_MONITOR || (pMonitor->m_solitaryClient && *PSOLDAMAGE);
    const bool  STATE_PENDING    = pMonitor->m_ctmUpdated || pMonitor->m_needsHDRupdate || preBlurQueued(pMonitor) ||
        (ErrorOverlay::overlay() && ErrorOverlay::overlay()->active()) || ZOOM_ACTIVE || DPMS_ANIM_ACTIVE || DEBUG_OR_FULL || MISSION_ACTIVE
#ifdef AQUAMARINE_HAS_OVERLAY_PLANES
        || pMonitor->hasActiveOverlay()
#endif
        ;

    const SCursorOnlyCommitInput fastPathInput{
        .committedProperties  = OUTPUT_STATE.committed,
        .hasDamage            = pMonitor->m_damage.hasChanged(),
        .forceFullFrames      = pMonitor->m_forceFullFrames,
        .deferInitialCommit   = pMonitor->m_deferInitialCommit,
        .softwareCursorLocked = Pointer::mgr() && (Pointer::mgr()->softwareLockedFor(pMonitor) || Pointer::mgr()->needsSoftwareCursorOn(pMonitor)),
        .shouldTear           = shouldTear,
        .directScanoutActive  = pMonitor->m_directScanoutIsActive || !pMonitor->m_lastScanout.expired(),
        .pendingFrame         = pMonitor->m_pendingFrame,
        .hasActiveAnimation   = HAS_ACTIVE_ANIM,
        .outputCaptured       = OUTPUT_CAPTURED,
        .isMirror             = pMonitor->isMirror(),
        .hasMirrors           = !pMonitor->m_mirrors.empty(),
        .commit               = commit,
        .hasOutputBuffer      = OUTPUT_STATE.buffer != nullptr,
        .pendingPageFlip      = pMonitor->m_output->pendingPageFlip(),
        .drmBackend           = pMonitor->m_output->getBackend() && pMonitor->m_output->getBackend()->type() == Aquamarine::AQ_BACKEND_DRM,
        .needsReconfig        = pMonitor->m_output->state->needsReconfig(),
        .stateUpdatesPending  = STATE_PENDING,
    };

    if (canUseCursorOnlyFastPath(fastPathInput)) {
        if (pMonitor->m_output->commit()) {
            answerNoDamageFrameCallbacks(pMonitor, NOW);
            return;
        }
        LOG(Log::TRACE, "renderMonitor: cursor-only commit failed on {}, falling back to normal render", pMonitor->m_name);
    } else if (canUseDamageLessFastPath(fastPathInput)) {
        pMonitor->m_output->needsFrame = false;
        answerNoDamageFrameCallbacks(pMonitor, NOW);
        return;
    }

    if (!canAttemptDirectScanout)
        pMonitor->noteScanoutFeedbackMiss();

    pMonitor->clearNoDamageFrameTimer();

    Event::bus()->m_events.render.pre.emit(pMonitor);

    if (*PDAMAGETRACKINGMODE == -1) {
        LOG(Log::CRIT, "Damage tracking mode -1 ????");
        return;
    }

    Event::bus()->m_events.render.stage.emit({RENDER_PRE, pMonitor, std::nullopt});

    pMonitor->m_renderingActive = true;
    CScopeGuard renderingGuard([pMonitor] { pMonitor->m_renderingActive = false; });

    // Most frames have no fading-out windows or layers for this monitor.
    if (!Desktop::fadingOutState()->fadeouts().empty())
        Desktop::fadingOutState()->cleanupForMonitor(pMonitor);

    // TODO: this is getting called with extents being 0,0,0,0 should it be?
    // potentially can save on resources.

    TRACY_GPU_ZONE("Render");

    // read after frameTick(), which can change the zoom
    const float ZOOMFACTOR = pMonitor->m_cursorZoom->value();

    auto&       zoomLocked = pMonitor->m_zoomController.m_softwareCursorLocked;
    if (zoomLocked && ZOOMFACTOR == 1.f) {
        Pointer::mgr()->unlockSoftwareForMonitor(pMonitor);
        zoomLocked = false;
    } else if (!zoomLocked && ZOOMFACTOR != 1.f) {
        Pointer::mgr()->lockSoftwareForMonitor(pMonitor);
        zoomLocked = true;
    }

    SRenderOptions renderOptions;
    renderOptions.mouseZoomFactor = Monitor::CMonitorZoomController::zoomFactor(ZOOMFACTOR, pMonitor->m_zoomAnimProgress->value(),
                                                                                pMonitor == State::monitorState()->query().vec(Pointer::mgr()->untransformedPosition()).run());

    if (pMonitor->m_zoomAnimProgress->value() != 1) {
        renderOptions.mouseZoomUseMouse  = false;
        renderOptions.useNearestNeighbor = false;
    }

    // has to go through the damage ring, otherwise older buffers will keep the previous zoom
    if (pMonitor->m_zoomController.shouldDamageEntire(renderOptions.mouseZoomFactor))
        pMonitor->m_damage.damageEntire();

#ifdef AQUAMARINE_HAS_OVERLAY_PLANES
    Monitor::selectOverlayCandidate(*pMonitor);
#endif

    CRegion                                           damage, finalDamage;
    std::optional<Monitor::CDamageRing::CTransaction> damageTransaction;
    if (!beginRender(pMonitor, damage, RENDER_MODE_NORMAL, {}, nullptr, false, renderOptions, &damageTransaction)) {
        LOG(Log::ERR, "renderer: couldn't beginRender()!");
#ifdef AQUAMARINE_HAS_OVERLAY_PLANES
        pMonitor->clearActiveOverlay(false);
#endif
        if (pMonitor->m_deferInitialCommit) {
            pMonitor->m_deferInitialCommit = false;
            pMonitor->m_state.commit();
        }
        return;
    }
    bool              finishing = false;
    const CScopeGuard cleanup([&] {
        if (!finishing) {
#ifdef AQUAMARINE_HAS_OVERLAY_PLANES
            pMonitor->clearActiveOverlay(false);
#endif
            abortRender();
        }
    });

    // if we have no tracking or full tracking, invalidate the entire monitor
    if (*PDAMAGETRACKINGMODE == DAMAGE_TRACKING_NONE || *PDAMAGETRACKINGMODE == DAMAGE_TRACKING_MONITOR || pMonitor->m_forceFullFrames > 0 || damageBlinkCleanup > 0)
        damage = {0, 0, sc<int>(pMonitor->m_transformedSize.x) * 10, sc<int>(pMonitor->m_transformedSize.y) * 10};

    finalDamage = damage;

    auto& ctx = m_context;
    // update damage in renderdata as we modified it
    setDamage(ctx, damage, finalDamage);

    if (pMonitor->m_forceFullFrames > 0) {
        pMonitor->m_forceFullFrames -= 1;
        if (pMonitor->m_forceFullFrames > 10)
            pMonitor->m_forceFullFrames = 0;
    }

    Event::bus()->m_events.render.stage.emit({RENDER_BEGIN, pMonitor, ctx});

    bool renderCursor = true;

    if (!MISSION_ACTIVE && pMonitor->m_solitaryClient && (!finalDamage.empty() || *PSOLDAMAGE)) {
        if (g_pMissionControl)
            g_pMissionControl->clearRenderedFrame(pMonitor);
        renderWindow(ctx, pMonitor->m_solitaryClient.lock(), pMonitor, pMonitor->m_solitaryClient->presentation().renderPresentation(), NOW, false,
                     RENDER_PASS_MAIN /* solitary = no popups */);
    } else if (!finalDamage.empty()) {
        const bool    IS_MIRROR = pMonitor->isMirror();
        CMonitorScene scene(pMonitor);
        scene.draw(ctx, NOW);

        if (IS_MIRROR)
            renderCursor = false;
        else {
            if (pMonitor == Desktop::focusState()->monitor()) {
                Notification::overlay()->draw(ctx, pMonitor);
                ErrorOverlay::overlay()->draw(ctx);
            }

            // for drawing the debug overlay
            if (!State::monitorState()->monitors().empty() && pMonitor == State::monitorState()->monitors().front() && *PDEBUGOVERLAY == 1) {
                renderStartOverlay = std::chrono::steady_clock::now();
                Debug::overlay()->draw(ctx);
                endRenderOverlay = std::chrono::steady_clock::now();
            }

            if (*PDAMAGEBLINK && damageBlinkCleanup == 0) {
                CRectPassElement::SRectData data;
                data.box   = {0, 0, pMonitor->m_transformedSize.x, pMonitor->m_transformedSize.y};
                data.color = CHyprColor(1.0, 0.0, 1.0, 100.0 / 255.0);
                ctx.m_pass.add(makeUnique<CRectPassElement>(data));
                damageBlinkCleanup = 1;
            } else if (*PDAMAGEBLINK) {
                damageBlinkCleanup++;
                if (damageBlinkCleanup > 3)
                    damageBlinkCleanup = 0;
            }
        }
    } else if (!pMonitor->isMirror()) {
        sendFrameEventsToMonitor(pMonitor, NOW);
    }

    renderCursor = renderCursor && shouldRenderCursor();

    if (renderCursor) {
        TRACY_GPU_ZONE("RenderCursor");
        Pointer::mgr()->renderSoftwareCursorsFor(ctx, pMonitor->m_self.lock(), NOW, ctx.m_data.damage);
    }

    if (pMonitor->m_dpmsBlackOpacity->value() != 0.F) {
        // render the DPMS black if we are animating
        CRectPassElement::SRectData data;
        data.box   = {0, 0, pMonitor->m_transformedSize.x, pMonitor->m_transformedSize.y};
        data.color = Colors::BLACK.modifyA(pMonitor->m_dpmsBlackOpacity->value());
        ctx.m_pass.add(makeUnique<CRectPassElement>(data));
    }

    Event::bus()->m_events.render.stage.emit({RENDER_LAST_MOMENT, pMonitor, ctx});

    finishing               = true;
    const auto renderResult = endRender();

    TRACY_GPU_COLLECT;

    CRegion    frameDamage{renderResult.finalDamage};

    const auto TRANSFORM = Math::invertTransform(pMonitor->m_transform);
    frameDamage.transform(Math::wlTransformToHyprutils(TRANSFORM), pMonitor->m_transformedSize.x, pMonitor->m_transformedSize.y);

    if (*PDAMAGETRACKINGMODE == DAMAGE_TRACKING_NONE || *PDAMAGETRACKINGMODE == DAMAGE_TRACKING_MONITOR)
        frameDamage.add(0, 0, sc<int>(pMonitor->m_transformedSize.x), sc<int>(pMonitor->m_transformedSize.y));

    if (*PDAMAGEBLINK)
        frameDamage.add(damage);

    Event::bus()->m_events.render.stage.emit({RENDER_POST, pMonitor, std::nullopt});

    pMonitor->m_output->state->addDamage(frameDamage);
    if (damageTransaction) {
        // Record only newly expanded damage (e.g. uncached blur expansion) beyond the
        // buffer-age input damage; never feed previous-frame age damage back into m_current.
        CRegion extraDamage = renderResult.finalDamage.copy().subtract(damage);
        if (!extraDamage.empty())
            damageTransaction->addDamage(extraDamage);
    }
    bool submitted = true;
    if (commit)
        submitted = commitPendingAndDoExplicitSync(pMonitor, std::move(damageTransaction), renderResult.finalDamage);
    else {
        if (damageTransaction)
            damageTransaction->commit();
        pMonitor->m_commitCoordinator->stageRenderedDamage(renderResult.finalDamage, pMonitor->needsACopyFB());
    }

    if (shouldTear && submitted)
        pMonitor->m_tearingState.busy = true;

    if (*PDAMAGEBLINK || *PVFR == 0 || pMonitor->m_pendingFrame || (Animation::mgr() && Animation::mgr()->hasActiveAnimationFor(pMonitor, MISSION_ACTIVE)))
        pMonitor->scheduleFrame(Aquamarine::IOutput::AQ_SCHEDULE_RENDER_MONITOR);

    pMonitor->m_pendingFrame = false;

    if (*PDEBUGOVERLAY == 1) {
        const float durationUs = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - renderStart).count() / 1000.f;
        Debug::overlay()->renderData(pMonitor, durationUs);

        if (pMonitor == State::monitorState()->monitors().front()) {
            const float noOverlayUs = durationUs - std::chrono::duration_cast<std::chrono::nanoseconds>(endRenderOverlay - renderStartOverlay).count() / 1000.f;
            Debug::overlay()->renderDataNoOverlay(pMonitor, noOverlayUs);
        } else
            Debug::overlay()->renderDataNoOverlay(pMonitor, durationUs);
    }
}

static const hdr_output_metadata NO_HDR_METADATA = {.hdmi_metadata_type1 = hdr_metadata_infoframe{.eotf = 0}};

static hdr_output_metadata       createHDRMetadata(SImageDescription settings, PHLMONITOR monitor) {
    uint8_t eotf = 0;
    switch (settings.transferFunction) {
        case CM_TRANSFER_FUNCTION_GAMMA22:
        case CM_TRANSFER_FUNCTION_SRGB: eotf = 0; break; // used to send primaries and luminances to AQ. ignored for now
        case CM_TRANSFER_FUNCTION_ST2084_PQ: eotf = 2; break;
        case CM_TRANSFER_FUNCTION_EXT_LINEAR:
            eotf = 2;
            break; // should be Windows scRGB
        // case CM_TRANSFER_FUNCTION_HLG: eotf = 3; break; TODO check display capabilities first
        default: return NO_HDR_METADATA; // empty metadata for SDR
    }

    const auto toNits  = [](uint32_t value) { return sc<uint16_t>(std::min<uint32_t>(value, UINT16_MAX)); };
    const auto to16Bit = [](float value) { return sc<uint16_t>(std::round(std::clamp(value, 0.F, 1.F) * 50000)); };

    auto       colorimetry = settings.masteringPrimaries != SPCPRimaries{} ? settings.masteringPrimaries : settings.getPrimaries();
    auto       luminances  = settings.masteringLuminances.max > 0 ? settings.masteringLuminances :
                                                                    (settings.luminances != SImageDescription::SPCLuminances{} ?
                                                                         SImageDescription::SPCMasteringLuminances{.min = settings.luminances.min, .max = settings.luminances.max} :
                                                                         SImageDescription::SPCMasteringLuminances{.min = monitor->minLuminance(), .max = monitor->maxLuminance(10000)});

    LOG(Log::TRACE, "ColorManagement primaries {},{} {},{} {},{} {},{}", colorimetry.red.x, colorimetry.red.y, colorimetry.green.x, colorimetry.green.y, colorimetry.blue.x,
        colorimetry.blue.y, colorimetry.white.x, colorimetry.white.y);
    LOG(Log::TRACE, "ColorManagement min {}, max {}, cll {}, fall {}", luminances.min, luminances.max, settings.maxCLL, settings.maxFALL);
    return hdr_output_metadata{
        .metadata_type = 0,
        .hdmi_metadata_type1 =
            hdr_metadata_infoframe{
                .eotf          = eotf,
                .metadata_type = 0,
                .display_primaries =
                    {
                        {.x = to16Bit(colorimetry.red.x), .y = to16Bit(colorimetry.red.y)},
                        {.x = to16Bit(colorimetry.green.x), .y = to16Bit(colorimetry.green.y)},
                        {.x = to16Bit(colorimetry.blue.x), .y = to16Bit(colorimetry.blue.y)},
                    },
                .white_point                     = {.x = to16Bit(colorimetry.white.x), .y = to16Bit(colorimetry.white.y)},
                .max_display_mastering_luminance = toNits(luminances.max),
                .min_display_mastering_luminance = toNits(luminances.min * 10000),
                .max_cll                         = toNits(settings.maxCLL > 0 ? settings.maxCLL : monitor->maxCLL()),
                .max_fall                        = toNits(settings.maxFALL > 0 ? settings.maxFALL : monitor->maxFALL()),
            },
    };
}

static bool hdrMetadataEqual(const hdr_output_metadata& a, const hdr_output_metadata& b) {
    if (a.metadata_type != b.metadata_type)
        return false;

    static_assert(std::has_unique_object_representations_v<hdr_metadata_infoframe>);
    return std::memcmp(&a.hdmi_metadata_type1, &b.hdmi_metadata_type1, sizeof(a.hdmi_metadata_type1)) == 0;
}

static bool connectorHasActiveHDRMetadata(const SP<Aquamarine::IOutput>& output) {
    if (!output)
        return false;

    const auto BACKEND = output->getBackend();
    if (!BACKEND || BACKEND->type() != Aquamarine::eBackendType::AQ_BACKEND_DRM)
        return false;

    const auto DRM_OUT = dynamicPointerCast<Aquamarine::CDRMOutput>(output);
    const auto DRM_BE  = dynamicPointerCast<Aquamarine::CDRMBackend>(BACKEND);
    if (!DRM_OUT || !DRM_BE)
        return false;

    const int FD      = DRM_BE->drmFD();
    const int CONN_ID = DRM_OUT->getConnectorID();
    if (FD < 0 || CONN_ID <= 0)
        return false;

    auto* props = drmModeObjectGetProperties(FD, sc<uint32_t>(CONN_ID), DRM_MODE_OBJECT_CONNECTOR);
    if (!props)
        return false;

    bool hasActiveHDR = false;
    for (uint32_t i = 0; i < props->count_props; ++i) {
        auto* prop = drmModeGetProperty(FD, props->props[i]);
        if (!prop)
            continue;
        const bool IS_HDR_META = std::strcmp(prop->name, "HDR_OUTPUT_METADATA") == 0;
        drmModeFreeProperty(prop);
        if (IS_HDR_META) {
            hasActiveHDR = props->prop_values[i] != 0;
            break;
        }
    }

    drmModeFreeObjectProperties(props);
    return hasActiveHDR;
}

static void applySurfaceHDRMetadata(SP<CWLSurfaceResource> surf, PHLMONITOR pMonitor, bool force) {
    const auto& CM = surf->m_colorManagement;

    if (CM->needsHdrMetadataUpdate()) {
        LOG(Log::INFO, "[CM] Recreating HDR metadata for surface");
        CM->setHDRMetadata(createHDRMetadata(CM->imageDescription(), pMonitor));
        force = true;
    }

    // changing blob causes a modeset, so try and skip it in cases where surface metadata is already applied
    if (force && !hdrMetadataEqual(CM->hdrMetadata(), pMonitor->m_output->state->state().hdrMetadata)) {
        LOG(Log::INFO, "[CM] Updating HDR metadata from surface");
        pMonitor->m_output->state->setHDRMetadata(CM->hdrMetadata());
    }
}

static void applyAutoHDR(PHLMONITOR pMonitor, bool wantHDR, bool configuredHDR) {
    static auto PAUTOHDR = CConfigValue<Config::INTEGER>("render:cm_auto_hdr");

    const auto  DESC_TF     = pMonitor->m_imageDescription->value().transferFunction;
    const bool  DESC_IS_HDR = DESC_TF == CM_TRANSFER_FUNCTION_ST2084_PQ || DESC_TF == CM_TRANSFER_FUNCTION_EXT_LINEAR;
    if (!*PAUTOHDR || DESC_IS_HDR == wantHDR || (DESC_IS_HDR && configuredHDR))
        return;

    const auto targetCM = wantHDR ? pMonitor->getAutoHDRType() : pMonitor->m_cmType;
    LOG(Log::INFO, "[CM] Auto HDR: changing monitor cm to {}", sc<uint8_t>(targetCM));
    pMonitor->applyCMType(targetCM, pMonitor->m_sdrEotf);
    pMonitor->m_previousFSWindow.reset(); // trigger CTM update
}

void IHyprRenderer::handleFullscreenSettings(PHLMONITOR pMonitor) {
    static auto PCT        = CConfigValue<Config::BOOL>("render:send_content_type");
    static auto PAUTOHDR   = CConfigValue<Config::INTEGER>("render:cm_auto_hdr");
    static auto PNONSHADER = CConfigValue<Config::INTEGER>("render:non_shader_cm");
    static auto PNSINTEROP = CConfigValue<Config::INTEGER>("render:non_shader_cm_interop");

    const bool  configuredHDR = (pMonitor->m_cmType == NCMType::CM_HDR_EDID || pMonitor->m_cmType == NCMType::CM_HDR);
    const bool  canAutoHDR    = *PAUTOHDR && pMonitor->m_activeMonitorRule.m_iccFile.empty();
    bool        wantHDR       = configuredHDR;

    const auto  FULLSCREEN_WORKSPACE = pMonitor->getCurrentWorkspace();
    const auto  FULLSCREEN_WINDOW    = Fullscreen::controller()->getPresentedFullscreenModes(FULLSCREEN_WORKSPACE).internal == Fullscreen::FSMODE_FULLSCREEN ?
        Fullscreen::controller()->getPresentedFullscreenWindow(FULLSCREEN_WORKSPACE) :
        nullptr;

    if (pMonitor->supportsHDR()) {
        // HDR metadata determined by
        // HDR scRGB - monitor settings
        // HDR PQ surface & DS is active - surface settings

        bool       hdrIsHandled         = false;
        const auto ROOT_SURF            = FULLSCREEN_WINDOW ? FULLSCREEN_WINDOW->wlSurface()->resource() : nullptr;
        const auto SURF                 = ROOT_SURF ? ROOT_SURF->findWithCM() : nullptr;
        const bool SURF_HAS_CM          = SURF && SURF->m_colorManagement.valid() && SURF->m_colorManagement->hasImageDescription();
        const bool SURF_HDR_PASSTHROUGH = SURF_HAS_CM && SURF->m_colorManagement->isHDR() && SURF->m_colorManagement->isScanoutable();

        if (FULLSCREEN_WINDOW) {
            // we have a surface with image description
            if (SURF_HAS_CM) {
                const bool surfaceIsHDR = SURF->m_colorManagement->isHDR();
                wantHDR                 = configuredHDR || (canAutoHDR && surfaceIsHDR);
                if (FULLSCREEN_WINDOW && FULLSCREEN_WINDOW->m_ruleApplicator->noAutoHDR().valueOrDefault())
                    wantHDR = configuredHDR;
                if (SURF_HDR_PASSTHROUGH && !pMonitor->m_lastScanout.expired()) {
                    // DS HDR
                    // switch the monitor description now, otherwise the first composited frame after DS is rendered as sdr
                    applyAutoHDR(pMonitor, wantHDR, configuredHDR);
                    applySurfaceHDRMetadata(SURF, pMonitor, pMonitor->m_previousFSWindow != FULLSCREEN_WINDOW || pMonitor->m_needsHDRupdate);
                    pMonitor->m_hdrMetadataFromSurface = true;
                    pMonitor->m_hdrMetadataWindow      = FULLSCREEN_WINDOW;
                    hdrIsHandled                       = true;
                    pMonitor->m_needsHDRupdate         = false;
                }
            }
        }

        if (!hdrIsHandled) {
            const bool HDR_CHANGED = pMonitor->inHDR() != wantHDR;

            applyAutoHDR(pMonitor, wantHDR, configuredHDR);

            const bool KEEP_SURFACE_METADATA = pMonitor->m_hdrMetadataFromSurface && wantHDR && pMonitor->inHDR() && FULLSCREEN_WINDOW &&
                pMonitor->m_hdrMetadataWindow == FULLSCREEN_WINDOW && SURF_HDR_PASSTHROUGH;

            // keep surface metadata across DS drop-outs, but follow the surface if its image description changes meanwhile
            if (KEEP_SURFACE_METADATA)
                applySurfaceHDRMetadata(SURF, pMonitor, false);
            else {
                const auto WANTED  = wantHDR ? createHDRMetadata(pMonitor->m_imageDescription->value(), pMonitor) : NO_HDR_METADATA;
                const auto CURRENT = pMonitor->m_output->state->state().hdrMetadata;

                // Only clear stale HDR metadata if the connector actually has an active blob.
                const bool INITIAL_SDR          = !pMonitor->m_needsHDRupdate && !wantHDR && connectorHasActiveHDRMetadata(pMonitor->m_output);
                const bool HDR_METADATA_CHANGED = wantHDR && !hdrMetadataEqual(WANTED, CURRENT);

                if (HDR_CHANGED || INITIAL_SDR || pMonitor->m_hdrMetadataFromSurface || HDR_METADATA_CHANGED) {
                    LOG(Log::INFO, wantHDR ? "[CM] Updating HDR metadata from monitor" : "[CM] Restoring SDR mode");
                    pMonitor->m_output->state->setHDRMetadata(WANTED);
                    pMonitor->m_hdrMetadataFromSurface = false;
                    pMonitor->m_hdrMetadataWindow.reset();
                }
            }

            pMonitor->m_needsHDRupdate = true;
        }
    } else if (pMonitor->inHDR()) {
        LOG(Log::INFO, "[CM] HDR isn't supported anymore, restoring SDR mode");
        pMonitor->m_output->state->setHDRMetadata(NO_HDR_METADATA);
        pMonitor->m_hdrMetadataFromSurface = false;
        pMonitor->m_hdrMetadataWindow.reset();
    }

    const bool needsWCG = pMonitor->wantsWideColor();
    if (pMonitor->m_output->state->state().wideColorGamut != needsWCG) {
        LOG(Log::TRACE, "Setting wide color gamut {}", needsWCG ? "on" : "off");
        pMonitor->m_output->state->setWideColorGamut(needsWCG);

        // FIXME do not trust enabled10bit, auto switch to 10bit and back if needed
        if (needsWCG && !pMonitor->m_enabled10bit) {
            LOG(Log::WARN, "Wide color gamut is enabled but the display is not in 10bit mode");
            static bool shown = false;
            if (!shown) {
                Notification::overlay()->addNotification(I18n::i18nEngine()->localize(I18n::TXT_KEY_NOTIF_WIDE_COLOR_NOT_10B, {{"name", pMonitor->m_name}}), CHyprColor{}, 15000,
                                                         ICON_WARNING);
                shown = true;
            }
        }
    }

    if (*PCT)
        pMonitor->m_output->state->setContentType(NContentType::toDRM(FULLSCREEN_WINDOW ? FULLSCREEN_WINDOW->getContentType() : CONTENT_TYPE_NONE));

    const auto FS_DESC    = FULLSCREEN_WINDOW ? pMonitor->getFSImageDescription() : std::nullopt;
    const auto FS_DESC_ID = FS_DESC.has_value() ? FS_DESC.value()->id() : 0;

    if (FULLSCREEN_WINDOW != pMonitor->m_previousFSWindow || FS_DESC_ID != pMonitor->m_previousFSDescId || (!FULLSCREEN_WINDOW && pMonitor->m_noShaderCTM) ||
        pMonitor->m_ctmUpdated) {
        const bool INTEROP  = (*PNSINTEROP == 1 || (*PNSINTEROP == 2 && FULLSCREEN_WINDOW && FULLSCREEN_WINDOW->getContentType() == CONTENT_TYPE_NONE));
        bool       resetCTM = !FULLSCREEN_WINDOW;
        if (FULLSCREEN_WINDOW) {
            if (*PNONSHADER == CM_NS_IGNORE)
                resetCTM = true;
            else if (pMonitor->needsCM() && pMonitor->canNoShaderCM(!pMonitor->m_lastScanout.expired()) && FS_DESC.has_value() &&
                     (*PNONSHADER != CM_NS_ONDEMAND || !pMonitor->m_lastScanout.expired())) {
                LOG(Log::INFO, "[CM] Updating fullscreen CTM");
                pMonitor->m_noShaderCTM = true;
                pMonitor->m_ctmUpdated  = false;
                auto conversion         = FS_DESC.value()->getPrimaries()->convertMatrix(pMonitor->m_imageDescription->getPrimaries());
                if (pMonitor->m_ctm != Mat3x3::identity() && INTEROP) {
                    const auto&                          ctm    = pMonitor->m_ctm.getMatrix();
                    std::array<std::array<double, 3>, 3> values = {
                        {
                            {ctm[0], ctm[1], ctm[2]},
                            {ctm[3], ctm[4], ctm[5]},
                            {ctm[6], ctm[7], ctm[8]},
                        },
                    };
                    conversion = conversion * Hyprgraphics::CMatrix3(values);
                }
                const auto mat = conversion.mat();
                // clang-format off
                const std::array<float, 9> CTM = {
                    mat[0][0], mat[0][1], mat[0][2], //
                    mat[1][0], mat[1][1], mat[1][2], //
                    mat[2][0], mat[2][1], mat[2][2], //
                };
                // clang-format on
                pMonitor->m_output->state->setCTM(CTM);
            } else if (!INTEROP && pMonitor->m_ctm != Mat3x3::identity()) {
                LOG(Log::INFO, "[CM] Setting identity CTM");
                pMonitor->m_noShaderCTM = true;
                pMonitor->m_ctmUpdated  = false;

                pMonitor->m_output->state->setCTM(Mat3x3::identity());
            } else
                resetCTM = true;
        }

        if (resetCTM && pMonitor->m_noShaderCTM) {
            LOG(Log::INFO, "[CM] No fullscreen CTM, restoring previous one");
            pMonitor->m_noShaderCTM = false;
            pMonitor->m_ctmUpdated  = true;
        }
    }

    if (!FULLSCREEN_WINDOW && !pMonitor->m_noShaderCTM) {
        const bool wantDesktopCTM = pMonitor->canDesktopNoShaderCTM();
        if (wantDesktopCTM && (!pMonitor->m_desktopNoShaderCTM || pMonitor->m_ctmUpdated)) {
            auto conversion = pMonitor->workBufferImageDescription()->getPrimaries()->convertMatrix(pMonitor->m_imageDescription->getPrimaries());
            if (pMonitor->m_ctm != Mat3x3::identity()) {
                const auto&                          ctm    = pMonitor->m_ctm.getMatrix();
                std::array<std::array<double, 3>, 3> values = {{{ctm[0], ctm[1], ctm[2]}, {ctm[3], ctm[4], ctm[5]}, {ctm[6], ctm[7], ctm[8]}}};
                conversion                                  = conversion * Hyprgraphics::CMatrix3(values);
            }
            const auto                 mat = conversion.mat();
            const std::array<float, 9> CTM = {
                sc<float>(mat[0][0]), sc<float>(mat[0][1]), sc<float>(mat[0][2]), //
                sc<float>(mat[1][0]), sc<float>(mat[1][1]), sc<float>(mat[1][2]), //
                sc<float>(mat[2][0]), sc<float>(mat[2][1]), sc<float>(mat[2][2]), //
            };
            pMonitor->m_output->state->setCTM(CTM);
            pMonitor->m_desktopNoShaderCTM = true;
            pMonitor->m_ctmUpdated         = false;
        } else if (!wantDesktopCTM && pMonitor->m_desktopNoShaderCTM) {
            pMonitor->m_desktopNoShaderCTM = false;
            pMonitor->m_ctmUpdated         = true;
        }
    } else if (pMonitor->m_desktopNoShaderCTM) {
        pMonitor->m_desktopNoShaderCTM = false;
    }

    if (pMonitor->m_ctmUpdated && !pMonitor->m_noShaderCTM && !pMonitor->m_desktopNoShaderCTM) {
        pMonitor->m_ctmUpdated = false;
        pMonitor->m_output->state->setCTM(pMonitor->m_ctm);
    }

    // the fullscreen surface's preferred description depends on prefersHDRFor(), see getPreferredImageDescription()
    if (PROTO::colorManagement) {
        const auto AUTO_HDR_WINDOW = pMonitor->prefersHDRFor(FULLSCREEN_WINDOW) ? FULLSCREEN_WINDOW : nullptr;
        if (AUTO_HDR_WINDOW != pMonitor->m_autoHDRWindow) {
            pMonitor->m_autoHDRWindow = AUTO_HDR_WINDOW;
            PROTO::colorManagement->recheckFeedbacks();
        }
    }

    pMonitor->m_previousFSWindow = FULLSCREEN_WINDOW;
    pMonitor->m_previousFSDescId = FS_DESC_ID;
}

bool IHyprRenderer::commitPendingAndDoExplicitSync(PHLMONITOR pMonitor, std::optional<Monitor::CDamageRing::CTransaction> damage, const CRegion& renderedDamage) {
    handleFullscreenSettings(pMonitor);

    const auto                                staged = renderedDamage.empty() ? pMonitor->m_commitCoordinator->takeStagedRender() : std::nullopt;

    Monitor::COutputCommitCoordinator::SFrame frame{
        .kind              = Monitor::COutputCommitCoordinator::FRAME_COMPOSED,
        .damage            = std::move(damage),
        .renderedDamage    = staged ? staged->damage : renderedDamage,
#ifdef AQUAMARINE_HAS_OVERLAY_PLANES
        .overlayBuffer     = pMonitor->takePendingOverlayBuffer(),
#endif
        .rollbackSwapchain = true,
        .tearing           = pMonitor->m_output->state->state().presentationMode == Aquamarine::AQ_OUTPUT_PRESENTATION_IMMEDIATE,
        .vrr               = pMonitor->m_vrrActive,
        .copyFBPrepared    = staged ? staged->copyFBPrepared : pMonitor->needsACopyFB(),
    };

    const auto result = pMonitor->m_commitCoordinator->submit(std::move(frame));
    const bool ok     = result != Monitor::COutputCommitCoordinator::SUBMIT_FAILED;
    if (!ok)
        LOG(Log::TRACE, "Monitor state commit failed");

    return ok;
}

void IHyprRenderer::renderWorkspace(CRenderContext& ctx, PHLMONITOR pMonitor, PHLWORKSPACE pWorkspace, const Time::steady_tp& now, const CBox& geometry) {
    Vector2D translate = {geometry.x, geometry.y};
    float    scale     = sc<float>(geometry.width) / pMonitor->m_transformedSize.x;

    TRACY_GPU_ZONE("RenderWorkspace");

    if (!DELTALESSTHAN(sc<double>(geometry.width) / sc<double>(geometry.height), pMonitor->m_transformedSize.x / pMonitor->m_transformedSize.y, 0.01)) {
        LOG(Log::ERR, "Ignoring geometry in renderWorkspace: aspect ratio mismatch");
        scale     = 1.f;
        translate = Vector2D{};
    }

    renderAllClientsForWorkspace(ctx, pMonitor, pWorkspace, now, translate, scale);
}

void IHyprRenderer::renderWorkspace(CRenderContext& ctx, PHLWORKSPACE workspace, const Time::steady_tp& now, eSceneMode mode) {
    if (mode == eSceneMode::MONITOR || !workspace)
        return;

    const auto MONITOR = workspace->m_monitor.lock();
    if (!MONITOR)
        return;

    // Selection only: use the owner's geometry without relayout or workspace activation.
    renderAllClientsForWorkspace(ctx, MONITOR, workspace, now, mode);
}

void IHyprRenderer::sendFrameEventsToWorkspace(PHLMONITOR pMonitor, PHLWORKSPACE pWorkspace, const Time::steady_tp& now) {
    const auto SOLITARY            = pMonitor ? pMonitor->m_solitaryClient.lock() : nullptr;
    const bool SOLITARY_FULLSCREEN = SOLITARY && Fullscreen::controller()->isFullscreen(SOLITARY);
    const bool DPMS_OFF            = pMonitor && !pMonitor->m_dpmsStatus;
    const bool OUTPUT_CAPTURED     = pMonitor && Screenshare::mgr() && Screenshare::mgr()->isOutputBeingCaptured(pMonitor);

    for (const auto& view : Desktop::View::getViewsForWorkspace(pWorkspace)) {
        if (!view->mapped() || !view->acceptsInput() || !view->resource())
            continue;

        const auto alphaModifier = dynamicPointerCast<Desktop::View::IAlphaModifiable>(view);
        if (alphaModifier && !alphaModifier->alphaNonZero())
            continue;

        if (const auto window = Desktop::View::CWindow::fromView(view)) {
            const bool allowBackground = (window->m_ruleApplicator && window->m_ruleApplicator->renderUnfocused().valueOrDefault()) || OUTPUT_CAPTURED ||
                (Screenshare::mgr() && Screenshare::mgr()->isWindowBeingCaptured(window));
            if (!allowBackground) {
                if (DPMS_OFF)
                    continue;
                if (SOLITARY_FULLSCREEN && window != SOLITARY && !(window->isFloating() && window->isAllowedOverFullscreen()))
                    continue;
                if (window->m_occluded)
                    continue;
            }
        } else if (DPMS_OFF && !OUTPUT_CAPTURED)
            continue;

        auto sendSurfaceTreeFrames = [&now](const SP<CWLSurfaceResource>& root) {
            if (!root)
                return;
            root->breadthfirst(
                [&now](SP<CWLSurfaceResource> surf, const Vector2D&, void*) {
                    if (surf && surf->m_mapped)
                        surf->frame(now);
                },
                nullptr);
        };

        sendSurfaceTreeFrames(view->wlSurface()->resource());
        if (const auto window = Desktop::View::CWindow::fromView(view); window && window->popupHead()) {
            window->popupHead()->breadthfirst(
                [&sendSurfaceTreeFrames](WP<Desktop::View::CPopup> popup, void*) {
                    if (popup && popup->wlSurface() && popup->wlSurface()->resource())
                        sendSurfaceTreeFrames(popup->wlSurface()->resource());
                },
                nullptr);
        }
    }
}

void IHyprRenderer::sendFrameEventsToMonitor(PHLMONITOR pMonitor, const Time::steady_tp& now) {
    if (!pMonitor || pMonitor->isMirror())
        return;

    if (pMonitor->m_activeWorkspace)
        sendFrameEventsToWorkspace(pMonitor, pMonitor->m_activeWorkspace, now);
    if (pMonitor->m_activeSpecialWorkspace)
        sendFrameEventsToWorkspace(pMonitor, pMonitor->m_activeSpecialWorkspace, now);

    const bool DPMS_OFF        = !pMonitor->m_dpmsStatus;
    const bool OUTPUT_CAPTURED = Screenshare::mgr() && Screenshare::mgr()->isOutputBeingCaptured(pMonitor);
    if (DPMS_OFF && !OUTPUT_CAPTURED)
        return;

    auto sendSurfaceTreeFrames = [&now](const SP<CWLSurfaceResource>& root) {
        if (!root)
            return;
        root->breadthfirst(
            [&now](SP<CWLSurfaceResource> surf, const Vector2D&, void*) {
                if (surf && surf->m_mapped)
                    surf->frame(now);
            },
            nullptr);
    };

    for (const auto& layer : pMonitor->m_layerSurfaceLayers) {
        for (const auto& lsRef : layer) {
            const auto ls = lsRef.lock();
            if (!ls || !ls->mapped() || !ls->alphaNonZero())
                continue;
            if (!OUTPUT_CAPTURED && ls->isHiddenByFullscreen(pMonitor))
                continue;
            if (ls->wlSurface() && ls->wlSurface()->resource())
                sendSurfaceTreeFrames(ls->wlSurface()->resource());
            if (ls->popupHead()) {
                ls->popupHead()->breadthfirst(
                    [&sendSurfaceTreeFrames](WP<Desktop::View::CPopup> popup, void*) {
                        if (popup && popup->wlSurface() && popup->wlSurface()->resource())
                            sendSurfaceTreeFrames(popup->wlSurface()->resource());
                    },
                    nullptr);
            }
        }
    }
}

bool IHyprRenderer::hasPendingFrameCallbacks(PHLMONITOR pMonitor) {
    if (!pMonitor || pMonitor->isMirror())
        return false;

    if (!pMonitor->m_deferredFrameCallbacks.empty())
        return true;

    auto treeHasCallbacks = [](const SP<CWLSurfaceResource>& root) -> bool {
        if (!root)
            return false;
        bool found = false;
        root->breadthfirst(
            [&found](SP<CWLSurfaceResource> surf, const Vector2D&, void*) {
                if (!found && surf && surf->m_mapped && !surf->m_current.callbacks.empty())
                    found = true;
            },
            nullptr);
        return found;
    };

    auto workspaceHasCallbacks = [&](const PHLWORKSPACE& ws) -> bool {
        if (!ws)
            return false;
        for (const auto& view : Desktop::View::getViewsForWorkspace(ws)) {
            if (!view->mapped() || !view->acceptsInput() || !view->resource())
                continue;
            if (view->wlSurface() && treeHasCallbacks(view->wlSurface()->resource()))
                return true;
            if (const auto window = Desktop::View::CWindow::fromView(view); window && window->popupHead()) {
                bool popupFound = false;
                window->popupHead()->breadthfirst(
                    [&](WP<Desktop::View::CPopup> popup, void*) {
                        if (!popupFound && popup && popup->wlSurface() && treeHasCallbacks(popup->wlSurface()->resource()))
                            popupFound = true;
                    },
                    nullptr);
                if (popupFound)
                    return true;
            }
        }
        return false;
    };

    if (workspaceHasCallbacks(pMonitor->m_activeWorkspace) || workspaceHasCallbacks(pMonitor->m_activeSpecialWorkspace))
        return true;

    for (const auto& layer : pMonitor->m_layerSurfaceLayers) {
        for (const auto& lsRef : layer) {
            const auto ls = lsRef.lock();
            if (!ls || !ls->mapped() || !ls->alphaNonZero())
                continue;
            if (ls->wlSurface() && treeHasCallbacks(ls->wlSurface()->resource()))
                return true;
            if (ls->popupHead()) {
                bool popupFound = false;
                ls->popupHead()->breadthfirst(
                    [&](WP<Desktop::View::CPopup> popup, void*) {
                        if (!popupFound && popup && popup->wlSurface() && treeHasCallbacks(popup->wlSurface()->resource()))
                            popupFound = true;
                    },
                    nullptr);
                if (popupFound)
                    return true;
            }
        }
    }

    return false;
}

void IHyprRenderer::answerNoDamageFrameCallbacks(PHLMONITOR pMonitor, const Time::steady_tp& now) {
    if (!pMonitor || !hasPendingFrameCallbacks(pMonitor))
        return;

    const auto INTERVAL  = pMonitor->refreshInterval();
    const auto LAST_SENT = std::max(pMonitor->m_hasPresentTime ? pMonitor->m_lastPresentTime : Time::steady_tp{}, pMonitor->m_lastNoDamageFrameSent);

    if (LAST_SENT == Time::steady_tp{} || (now - LAST_SENT) >= INTERVAL) {
        pMonitor->m_lastNoDamageFrameSent = now;
        pMonitor->clearNoDamageFrameTimer();
        sendFrameEventsToMonitor(pMonitor, now);
        pMonitor->flushDeferredFrameCallbacks(now);
        return;
    }

    const auto REMAINING = std::max(INTERVAL - (now - LAST_SENT), std::chrono::nanoseconds(1'000'000));
    pMonitor->scheduleNoDamageFrameTimer(REMAINING);
}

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

void IHyprRenderer::renderDragIcon(CRenderContext& ctx, PHLMONITOR pMonitor, const Time::steady_tp& time) {
    PROTO::data->renderDND(ctx, pMonitor, time);
}

void IHyprRenderer::setCursorSurface(SP<Desktop::View::CWLSurface> surf, int hotspotX, int hotspotY, bool force) {
    m_cursorHasSurface = surf && surf->resource();

    m_lastCursorData.name     = "";
    m_lastCursorData.surf     = surf;
    m_lastCursorData.hotspotX = hotspotX;
    m_lastCursorData.hotspotY = hotspotY;

    if (m_cursorHidden && !force)
        return;

    Pointer::Cursor::mgr()->setCursorSurface(surf, {hotspotX, hotspotY});
}

void IHyprRenderer::setCursorFromName(const std::string& name, bool force) {
    m_cursorHasSurface = true;

    if (name == m_lastCursorData.name && !force)
        return;

    m_lastCursorData.name = name;

    static auto getShapeOrDefault = [](std::string_view name) -> wpCursorShapeDeviceV1Shape {
        const auto it = std::ranges::find(CURSOR_SHAPE_NAMES, name);

        if (it == CURSOR_SHAPE_NAMES.end()) {
            // clang-format off
            static const auto overrites = std::unordered_map<std::string_view, wpCursorShapeDeviceV1Shape> {
              {"top_side",  WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_N_RESIZE},
              {"bottom_side",  WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_S_RESIZE},
              {"left_side",  WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_W_RESIZE},
              {"right_side",  WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_E_RESIZE},
              {"top_left_corner",  WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NW_RESIZE},
              {"bottom_left_corner",  WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_SW_RESIZE},
              {"top_right_corner",  WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NE_RESIZE},
              {"bottom_right_corner",  WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_SE_RESIZE},
            };
            // clang-format on

            if (overrites.contains(name))
                return overrites.at(name);

            return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT;
        }

        return sc<wpCursorShapeDeviceV1Shape>(std::distance(CURSOR_SHAPE_NAMES.begin(), it));
    };

    const auto newShape = getShapeOrDefault(name);

    if (newShape != m_lastCursorData.shape) {
        m_lastCursorData.shapePrevious = m_lastCursorData.shape;
        m_lastCursorData.switchedTimer.reset();
    }

    m_lastCursorData.shape = newShape;

    m_lastCursorData.surf.reset();

    if (m_cursorHidden && !force)
        return;

    if (Pointer::Cursor::mgr())
        Pointer::Cursor::mgr()->setCursorFromName(name);
}

void IHyprRenderer::ensureCursorRenderingMode() {
    static auto PINVISIBLE     = CConfigValue<Config::BOOL>("cursor:invisible");
    static auto PCURSORTIMEOUT = CConfigValue<Config::FLOAT>("cursor:inactive_timeout");
    static auto PHIDEONTOUCH   = CConfigValue<Config::BOOL>("cursor:hide_on_touch");
    static auto PHIDEONTABLET  = CConfigValue<Config::BOOL>("cursor:hide_on_tablet");
    static auto PHIDEONKEY     = CConfigValue<Config::BOOL>("cursor:hide_on_key_press");

    if (*PCURSORTIMEOUT <= 0)
        m_cursorHiddenConditions.hiddenOnTimeout = false;
    if (*PHIDEONTOUCH == 0)
        m_cursorHiddenConditions.hiddenOnTouch = false;
    if (*PHIDEONTABLET == 0)
        m_cursorHiddenConditions.hiddenOnTablet = false;
    if (*PHIDEONKEY == 0)
        m_cursorHiddenConditions.hiddenOnKeyboard = false;

    if (*PCURSORTIMEOUT > 0)
        m_cursorHiddenConditions.hiddenOnTimeout = *PCURSORTIMEOUT < Input::mgr()->m_lastCursorMovement.getSeconds();

    scheduleCursorTicker(m_cursorTicker, m_cursorHiddenConditions.hiddenOnTimeout);

    m_cursorHiddenByCondition =
        m_cursorHiddenConditions.hiddenOnTimeout || m_cursorHiddenConditions.hiddenOnTouch || m_cursorHiddenConditions.hiddenOnTablet || m_cursorHiddenConditions.hiddenOnKeyboard;

    const bool HIDE = m_cursorHiddenByCondition || (*PINVISIBLE != 0) || PROTO::inputCapture->isCaptured();

    if (HIDE == m_cursorHidden)
        return;

    if (HIDE)
        LOG(Log::DEBUG, "Hiding the cursor (hl-mandated)");
    else
        LOG(Log::DEBUG, "Showing the cursor (hl-mandated)");

    for (auto const& m : State::monitorState()->monitors()) {
        if (!Pointer::mgr()->softwareLockedFor(m))
            continue;

        Pointer::mgr()->damageCursor(m, m->shouldSkipScheduleFrameOnMouseEvent());
    }

    setCursorHidden(HIDE);
}

void IHyprRenderer::setCursorHidden(bool hide) {

    if (hide == m_cursorHidden)
        return;

    m_cursorHidden = hide;

    if (hide) {
        Pointer::mgr()->resetCursorImage();
        return;
    }

    if (m_lastCursorData.surf.has_value())
        setCursorSurface(m_lastCursorData.surf.value(), m_lastCursorData.hotspotX, m_lastCursorData.hotspotY, true);
    else if (!m_lastCursorData.name.empty())
        setCursorFromName(m_lastCursorData.name, true);
    else
        setCursorFromName("left_ptr", true);
}

bool IHyprRenderer::shouldRenderCursor() {
    return !m_cursorHidden && m_cursorHasSurface;
}

std::tuple<float, float, float> IHyprRenderer::getRenderTimes(PHLMONITOR pMonitor) {
    const auto POVERLAY = &Debug::overlay()->m_monitorOverlays[pMonitor];

    float      avgRenderTime = 0;
    float      maxRenderTime = 0;
    float      minRenderTime = 9999;
    for (auto const& rt : POVERLAY->m_lastRenderTimes) {
        maxRenderTime = std::max(rt, maxRenderTime);
        minRenderTime = std::min(rt, minRenderTime);
        avgRenderTime += rt;
    }
    avgRenderTime /= POVERLAY->m_lastRenderTimes.empty() ? 1 : POVERLAY->m_lastRenderTimes.size();

    return std::make_tuple<>(avgRenderTime, maxRenderTime, minRenderTime);
}

static int handleCrashLoop(void* data) {

    Notification::overlay()->addNotification(std::format("Hyprland will crash in {}s.", 10 - sc<int>(Render::renderer()->m_crashingDistort * 2.f)), CHyprColor(0), 5000, ICON_INFO);

    Render::renderer()->m_crashingDistort += 0.5f;

    if (Render::renderer()->m_crashingDistort >= 5.5f)
        raise(SIGABRT);

    wl_event_source_timer_update(Render::renderer()->m_crashingLoop, 1000);

    return 1;
}

void IHyprRenderer::initiateManualCrash() {
    Notification::overlay()->addNotification("Manual crash initiated. Farewell...", CHyprColor(0), 5000, ICON_INFO);

    m_crashingLoop = wl_event_loop_add_timer(Core::compositor()->m_wlEventLoop, handleCrashLoop, nullptr);
    wl_event_source_timer_update(m_crashingLoop, 1000);

    m_crashingInProgress = true;
    m_crashingDistort    = 0.5;

    m_globalTimer.reset();

    **rc<Config::INTEGER* const*>(Config::mgr()->getConfigValue("debug:damage_tracking").dataptr) = 0;
}

SP<IRenderbuffer> IHyprRenderer::getOrCreateRenderbuffer(SP<Aquamarine::IBuffer> buffer, uint32_t fmt) {
    auto it = std::ranges::find_if(m_renderbuffers, [&](const auto& other) { return other->m_hlBuffer == buffer; });

    if (it != m_renderbuffers.end())
        return *it;

    auto buf = getOrCreateRenderbufferInternal(buffer, fmt);

    if (!buf->good())
        return nullptr;

    m_renderbuffers.emplace_back(buf);
    return buf;
}

bool IHyprRenderer::beginFullFakeRender(PHLMONITOR pMonitor, CRegion& damage, SP<IFramebuffer> fb) {
    return beginRender(pMonitor, damage, RENDER_MODE_FULL_FAKE, nullptr, fb, true);
}

bool IHyprRenderer::beginRenderToBuffer(PHLMONITOR pMonitor, CRegion& damage, SP<IHLBuffer> buffer, bool simple) {
    return beginRender(pMonitor, damage, RENDER_MODE_TO_BUFFER, buffer, nullptr, simple);
}

void IHyprRenderer::onRenderbufferDestroy(IRenderbuffer* rb) {
    std::erase_if(m_renderbuffers, [&](const auto& rbo) { return rbo.get() == rb; });
}

bool IHyprRenderer::isNvidia() {
    return m_nvidia;
}

bool IHyprRenderer::isIntel() {
    return m_intel;
}

bool IHyprRenderer::isSoftware() {
    return m_software;
}

bool IHyprRenderer::isMgpu() {
    return m_mgpu;
}

void IHyprRenderer::addWindowToRenderUnfocused(PHLWINDOW window) {
    static auto PFPS = CConfigValue<Config::INTEGER>("misc:render_unfocused_fps");

    if (*PFPS <= 0)
        return;

    if (std::ranges::find(m_renderUnfocused, window) != m_renderUnfocused.end())
        return;

    m_renderUnfocused.emplace_back(window);

    if (!m_renderUnfocusedTimer->armed())
        m_renderUnfocusedTimer->updateTimeout(std::chrono::milliseconds(1000 / *PFPS));
}

static DRMFormat snapshotFormat(PHLMONITOR monitor) {
    return monitor->useFP16() ? DRM_FORMAT_ABGR16161616F : DRM_FORMAT_ABGR8888;
}

SWindowSnapshotGeometry Render::computeWindowSnapshotGeometry(const CBox& windowBoxMonitorLocal, const Vector2D& monitorLogicalSize, const Vector2D& monitorPixelSize,
                                                              double monitorScale, bool allowDownscale) {
    const double scale = monitorScale > 0.0 ? monitorScale : 1.0;
    const int    monW  = std::max(1, sc<int>(std::round(monitorPixelSize.x)));
    const int    monH  = std::max(1, sc<int>(std::round(monitorPixelSize.y)));

    auto         fullMonitor = [&]() -> SWindowSnapshotGeometry {
        const bool     downscale = allowDownscale && std::max(monW, monH) > 2560;
        const float    snapScale = downscale ? 0.5F : 1.F;
        const Vector2D fbSize    = downscale ? Vector2D{std::max(1.0, std::round(monW * 0.5)), std::max(1.0, std::round(monH * 0.5))} : Vector2D{sc<double>(monW), sc<double>(monH)};
        return {
            .pixelBox   = {0.0, 0.0, sc<double>(monW), sc<double>(monH)},
            .logicalBox = {0.0, 0.0, monitorLogicalSize.x > 0.0 ? monitorLogicalSize.x : (monW / scale), monitorLogicalSize.y > 0.0 ? monitorLogicalSize.y : (monH / scale)},
            .fbSize     = fbSize,
            .snapScale  = snapScale,
            .tight      = false,
        };
    };

    if (windowBoxMonitorLocal.w <= 0.0 || windowBoxMonitorLocal.h <= 0.0)
        return fullMonitor();

    const CBox expanded = windowBoxMonitorLocal.copy().expand(4.0);
    const int  px0      = std::clamp(sc<int>(std::floor(expanded.x * scale)), 0, monW);
    const int  py0      = std::clamp(sc<int>(std::floor(expanded.y * scale)), 0, monH);
    const int  px1      = std::clamp(sc<int>(std::ceil((expanded.x + expanded.w) * scale)), 0, monW);
    const int  py1      = std::clamp(sc<int>(std::ceil((expanded.y + expanded.h) * scale)), 0, monH);

    if (px1 <= px0 || py1 <= py0)
        return fullMonitor();

    const int  pw    = px1 - px0;
    const int  ph    = py1 - py0;
    const bool tight = !(px0 == 0 && py0 == 0 && pw == monW && ph == monH);
    if (!tight)
        return fullMonitor();

    const bool     downscale = allowDownscale && std::max(pw, ph) > 2560;
    const float    snapScale = downscale ? 0.5F : 1.F;
    const Vector2D fbSize    = downscale ? Vector2D{std::max(1.0, std::round(pw * 0.5)), std::max(1.0, std::round(ph * 0.5))} : Vector2D{sc<double>(pw), sc<double>(ph)};

    return {
        .pixelBox   = {sc<double>(px0), sc<double>(py0), sc<double>(pw), sc<double>(ph)},
        .logicalBox = {sc<double>(px0) / scale, sc<double>(py0) / scale, sc<double>(pw) / scale, sc<double>(ph) / scale},
        .fbSize     = fbSize,
        .snapScale  = snapScale,
        .tight      = true,
    };
}

SP<IFramebuffer> IHyprRenderer::acquireSnapshotFB(PHLMONITOR pMonitor, const Vector2D& size, DRMFormat fmt, const char* name, bool usePool) {
    if (usePool) {
        for (auto& pooled : m_snapshotFBPool) {
            if (pooled && pooled.strongRef() == 1 && pooled->isAllocated() && pooled->m_size == size && pooled->m_drmFormat == fmt) {
                if (const auto tex = pooled->getTexture(); tex && tex->minFilter != GL_LINEAR) {
                    tex->bind();
                    tex->setTexParameter(GL_TEXTURE_MAX_LEVEL, 1000);
                    tex->minFilter = GL_LINEAR;
                }
                pooled->m_snapshotLogicalBox.reset();
                return pooled;
            }
        }
    }
    auto fb = createFB(name);
    if (!fb->alloc(size.x, size.y, fmt))
        return nullptr;
    fb->m_snapshotLogicalBox.reset();
    if (usePool) {
        std::erase_if(m_snapshotFBPool, [](const auto& e) { return !e; });
        while (m_snapshotFBPool.size() >= 6) {
            auto it = std::ranges::find_if(m_snapshotFBPool, [&](const auto& e) { return e.strongRef() == 1 && (e->m_size != size || e->m_drmFormat != fmt); });
            if (it == m_snapshotFBPool.end())
                break;
            m_snapshotFBPool.erase(it);
        }
        if (m_snapshotFBPool.size() < 6)
            m_snapshotFBPool.push_back(fb);
    }
    return fb;
}

SP<IFramebuffer> IHyprRenderer::makeSnapshotFB(PHLWINDOW pWindow) {
    return makeSnapshotFB(pWindow, eSceneMode::MONITOR, true);
}

static bool windowNeedsSnapshotBlur(const PHLWINDOW& pWindow, const Render::SWindowRenderPresentation& presentation) {
    if (!pWindow || !pWindow->wlSurface() || !pWindow->wlSurface()->resource())
        return false;
    if (pWindow->shouldBlur(presentation))
        return true;

    static auto PBLUR = CConfigValue<Config::BOOL>("decoration:blur:enabled");
    if (!*PBLUR || pWindow->m_ruleApplicator->noBlur().valueOrDefault() || pWindow->m_ruleApplicator->RGBX().valueOrDefault())
        return false;

    bool hasSubsurfaceBackdrop = false;
    pWindow->wlSurface()->resource()->breadthfirst(
        [&](SP<CWLSurfaceResource> s, const Vector2D&, void*) {
            if (hasSubsurfaceBackdrop || !s || s == pWindow->wlSurface()->resource())
                return;
            const auto hlSurf = Desktop::View::CWLSurface::fromResource(s);
            if (!hlSurf || !hlSurf->m_backdrop.active || hlSurf->m_backdrop.disabled)
                return;
            if (hlSurf->m_backdrop.mode == Render::eBlurMode::BLUR_MODE_SHAPES && hlSurf->m_backdrop.shapes.empty())
                return;
            hasSubsurfaceBackdrop = true;
        },
        nullptr);
    return hasSubsurfaceBackdrop;
}

SP<IFramebuffer> IHyprRenderer::makeSnapshotFB(PHLWINDOW pWindow, eSceneMode mode, bool withDecorations) {
    if (m_context.active())
        return nullptr;

    const bool WORKSPACE = mode != eSceneMode::MONITOR;
    if (WORKSPACE && (!Screenshare::mgr() || !Screenshare::mgr()->needsWorkspaceCaptureSnapshot(pWindow)))
        return nullptr;

    // we trust the window is valid.
    const auto PMONITOR = pWindow->presentation().monitor();

    if (!PMONITOR || !PMONITOR->m_output || PMONITOR->m_pixelSize.x <= 0 || PMONITOR->m_pixelSize.y <= 0)
        return nullptr;

    if (!WORKSPACE && !shouldRenderWindow(pWindow))
        return nullptr; // ignore, window is not being rendered

    LOG(Log::DEBUG, "renderer: making a snapshot of {:x}", rc<uintptr_t>(pWindow.get()));

    const auto PRESENTATION = resolveWindowSnapshotPresentation(pWindow->presentation().renderPresentation(mode));
    const auto NOW          = Time::steadyNow();
    const bool WANT_BLUR    = withDecorations && !WORKSPACE && windowNeedsSnapshotBlur(pWindow, PRESENTATION);

    const CBox RAW_WIN_LOCAL =
        pWindow->effects().transformBoxForDamage(pWindow->getFullWindowBoundingBox().translate(PRESENTATION.floatingOffset + PRESENTATION.workspaceOffset)).translate(-PMONITOR->m_position);
    const auto SNAP_GEOM = computeWindowSnapshotGeometry(RAW_WIN_LOCAL, PMONITOR->m_size, PMONITOR->m_transformedSize, PMONITOR->m_scale, !WORKSPACE && !WANT_BLUR);

    const DRMFormat fmt      = WORKSPACE ? DRM_FORMAT_ARGB8888 : snapshotFormat(PMONITOR);
    const auto      imgDesc  = WORKSPACE ? DEFAULT_SRGB_IMAGE_DESCRIPTION : PMONITOR->workBufferImageDescription();

    // Blurred snapshots render at 1:1 monitor coordinates so blurUV/blurShapes align with backdropFB,
    // then blit only the tight window rectangle into a compact framebuffer.
    const bool       BLUR_TIGHT_BLIT = WANT_BLUR && SNAP_GEOM.tight && glBackend() != nullptr;
    SP<IFramebuffer> renderTarget;
    SP<IFramebuffer> PFRAMEBUFFER;
    if (BLUR_TIGHT_BLIT) {
        renderTarget = PMONITOR->resources()->getUnusedWorkBuffer(fmt, imgDesc);
    }
    const bool USE_BLUR_BLIT = BLUR_TIGHT_BLIT && renderTarget != nullptr;

    if (!USE_BLUR_BLIT) {
        const Vector2D allocSize = WANT_BLUR ? PMONITOR->m_transformedSize : SNAP_GEOM.fbSize;
        PFRAMEBUFFER             = acquireSnapshotFB(PMONITOR, allocSize, fmt, WORKSPACE ? "workspace window snapshot" : "window snapshot", !WORKSPACE);
        if (!PFRAMEBUFFER)
            return nullptr;
        PFRAMEBUFFER->setImageDescription(imgDesc);
        renderTarget = PFRAMEBUFFER;
    }

    const bool USE_DIRECT_TIGHT = !WANT_BLUR && (SNAP_GEOM.tight || SNAP_GEOM.snapScale != 1.F);
    CRegion    fakeDamage       = USE_BLUR_BLIT ?
        CRegion{SNAP_GEOM.pixelBox} :
        (WANT_BLUR ? CRegion{0, 0, sc<int>(PMONITOR->m_transformedSize.x), sc<int>(PMONITOR->m_transformedSize.y)} :
                     CRegion{0, 0, sc<int>(SNAP_GEOM.fbSize.x), sc<int>(SNAP_GEOM.fbSize.y)});

    // Bake the backdrop behind blurred windows into a scratch buffer so translucent/frosted
    // regions stay blurred instead of turning clear during minimize/restore snapshots.
    SP<IFramebuffer> backdropFB;
    if (WANT_BLUR) {
        CRegion backdropDamage{SNAP_GEOM.pixelBox};
        expandBlurDamage(backdropDamage, 1.5F);
        backdropDamage.expand(16.F);
        backdropDamage.intersect(CBox{{}, PMONITOR->m_transformedSize});

        if (!backdropDamage.empty()) {
            backdropFB = PMONITOR->resources()->getUnusedWorkBuffer();
            if (backdropFB && beginRender(PMONITOR, backdropDamage, RENDER_MODE_FULL_FAKE, nullptr, backdropFB, true)) {
                bool              backdropFinishing = false;
                const CScopeGuard backdropCleanup([&] {
                    if (!backdropFinishing) {
                        abortRender();
                        backdropFB.reset();
                    }
                });

                m_context.m_blockSurfaceFeedback = true;
                draw(m_context, CClearPassElement::SClearData{CHyprColor(0, 0, 0, 1)});
                startRenderPass(m_context);

                renderMonitorBackground(m_context, PMONITOR, NOW, nullptr, eSceneMode::MONITOR);
                for (auto const& ls : PMONITOR->m_layerSurfaceLayers[ZWLR_LAYER_SHELL_V1_LAYER_BOTTOM])
                    renderLayer(m_context, ls.lock(), PMONITOR, NOW);

                if (const auto PWORKSPACE = pWindow->presentation().workspace()) {
                    const bool SPECIAL     = PWORKSPACE->type() == Workspace::eWorkspaceType::SPECIAL;
                    auto       renderBelow = [&](const PHLWINDOW& w, eRenderPassMode passMode) {
                        if (!w || w == pWindow || w->isHidden() || !w->mapped())
                            return;
                        if (!shouldRenderWindowInScene(w, PMONITOR, PWORKSPACE, eSceneMode::MONITOR))
                            return;
                        const auto WWS            = w->presentation().workspace();
                        const bool IGNORE_SPECIAL = w->presentation().movingFromMonitor() && (WWS && !WWS->visible());
                        if (!IGNORE_SPECIAL && SPECIAL != w->presentation().onSpecialWorkspace())
                            return;
                        if (w->isFloating() && ((w->m_state & WINDOW_STATE_PINNED) || (SPECIAL && w->presentation().monitor() != PWORKSPACE->m_monitor)))
                            return;
                        renderWindow(m_context, w, PMONITOR, w->presentation().renderPresentation(eSceneMode::MONITOR), NOW, true, passMode);
                    };

                    const auto& allWindows = Desktop::windowState()->windows();
                    if (Desktop::CWindowState::tiledAboveFloating(allWindows, PWORKSPACE)) {
                        for (auto const& w : allWindows) {
                            if (w == pWindow)
                                break;
                            renderBelow(w, RENDER_PASS_ALL);
                        }
                    } else if (pWindow->isFloating()) {
                        for (auto const& w : allWindows) {
                            if (!w->isFloating())
                                renderBelow(w, RENDER_PASS_ALL);
                        }
                        for (auto const& w : allWindows) {
                            if (w == pWindow)
                                break;
                            if (w->isFloating())
                                renderBelow(w, RENDER_PASS_ALL);
                        }
                    } else {
                        for (auto const& w : allWindows) {
                            if (w == pWindow)
                                break;
                            if (!w->isFloating())
                                renderBelow(w, RENDER_PASS_MAIN);
                        }
                    }
                }

                backdropFinishing = true;
                endRender();
            } else {
                backdropFB.reset();
            }
        }
    }

    SRenderOptions options;
    if (WORKSPACE)
        options.sceneResources = makeShared<CSceneResources>(createFB("workspace snapshot blur"),
                                                             SSceneBufferDescription{.format = DRM_FORMAT_ARGB8888, .imageDescription = DEFAULT_SRGB_IMAGE_DESCRIPTION});

    if (!beginRender(PMONITOR, fakeDamage, RENDER_MODE_FULL_FAKE, nullptr, renderTarget, true, options))
        return nullptr;
    bool              finishing = false;
    const CScopeGuard cleanup([&] {
        if (!finishing)
            abortRender();
    });

    m_context.m_renderingSnapshot    = true;
    m_context.m_renderingCapture     = WORKSPACE;
    m_context.m_blockSurfaceFeedback = WORKSPACE;
    if (backdropFB)
        m_context.m_backdropCaptures.emplace_back(CRenderContext::SBackdropCapture{.scope = nullptr, .framebuffer = backdropFB});
    if (USE_DIRECT_TIGHT)
        m_context.m_data.noSimplify = true;

    draw(m_context, CClearPassElement::SClearData{CHyprColor(0, 0, 0, 0)});
    startRenderPass(m_context);

    if (USE_DIRECT_TIGHT) {
        SRenderModifData snapModif;
        if (SNAP_GEOM.pixelBox.x != 0.0 || SNAP_GEOM.pixelBox.y != 0.0)
            snapModif.modifs.emplace_back(SRenderModifData::RMOD_TYPE_TRANSLATE, Vector2D{-SNAP_GEOM.pixelBox.x, -SNAP_GEOM.pixelBox.y});
        if (SNAP_GEOM.snapScale != 1.F)
            snapModif.modifs.emplace_back(SRenderModifData::RMOD_TYPE_SCALE, SNAP_GEOM.snapScale);
        currentPass(m_context).add(makeUnique<CRendererHintsPassElement>(CRendererHintsPassElement::SData{snapModif}));
    }

    LOG(Log::DEBUG, "renderer: cleared a snapshot of {:x}", rc<uintptr_t>(pWindow.get()));

    renderWindow(m_context, pWindow, PMONITOR, PRESENTATION, NOW, withDecorations && !pWindow->backend().traits().suggestsNoBorder,
                 withDecorations ? RENDER_PASS_ALL : RENDER_PASS_MAIN);

    if (USE_DIRECT_TIGHT)
        currentPass(m_context).add(makeUnique<CRendererHintsPassElement>(CRendererHintsPassElement::SData{SRenderModifData{}}));

    LOG(Log::DEBUG, "renderer: rendered a snapshot of {:x}", rc<uintptr_t>(pWindow.get()));

    finishing = true;
    endRender();

    if (USE_BLUR_BLIT) {
        PFRAMEBUFFER = acquireSnapshotFB(PMONITOR, SNAP_GEOM.fbSize, fmt, "window snapshot", true);
        if (!PFRAMEBUFFER)
            return nullptr;
        PFRAMEBUFFER->setImageDescription(imgDesc);

        const auto backend = glBackend();
        const auto srcGL   = dynamicPointerCast<Render::GL::CGLFramebuffer>(renderTarget);
        const auto dstGL   = dynamicPointerCast<Render::GL::CGLFramebuffer>(PFRAMEBUFFER);
        if (backend && srcGL && dstGL && srcGL->getFBID() != 0 && dstGL->getFBID() != 0) {
            Render::GL::CFramebufferBindingGuard fbGuard{backend};
            backend->disableScissor();
            backend->bindFramebuffer(GL_READ_FRAMEBUFFER, srcGL->getFBID());
            backend->bindFramebuffer(GL_DRAW_FRAMEBUFFER, dstGL->getFBID());
            dstGL->clearAfterInvalidation();
            const GLint sx0 = sc<GLint>(SNAP_GEOM.pixelBox.x);
            const GLint sy0 = sc<GLint>(SNAP_GEOM.pixelBox.y);
            const GLint sw  = sc<GLint>(SNAP_GEOM.pixelBox.w);
            const GLint sh  = sc<GLint>(SNAP_GEOM.pixelBox.h);
            glBlitFramebuffer(sx0, sy0, sx0 + sw, sy0 + sh, 0, 0, sw, sh, GL_COLOR_BUFFER_BIT, GL_NEAREST);
            PFRAMEBUFFER->m_snapshotLogicalBox = SNAP_GEOM.logicalBox;
        } else {
            return nullptr;
        }

        if (srcGL && srcGL->isAllocated()) {
            Render::GL::CFramebufferBindingGuard fbGuard{backend};
            srcGL->bind();
            srcGL->invalidate({GL_COLOR_ATTACHMENT0});
        }
    } else if (SNAP_GEOM.tight && !WANT_BLUR) {
        PFRAMEBUFFER->m_snapshotLogicalBox = SNAP_GEOM.logicalBox;
    } else {
        PFRAMEBUFFER->m_snapshotLogicalBox.reset();
    }

    if (const auto GL_BACKDROP = dynamicPointerCast<Render::GL::CGLFramebuffer>(backdropFB); GL_BACKDROP && GL_BACKDROP->isAllocated()) {
        Render::GL::CFramebufferBindingGuard fbGuard{glBackend()};
        GL_BACKDROP->bind();
        GL_BACKDROP->invalidate({GL_COLOR_ATTACHMENT0});
    }

    LOG(Log::DEBUG, "renderer: made a snapshot of {:x}", rc<uintptr_t>(pWindow.get()));

    return PFRAMEBUFFER;
}

SP<IFramebuffer> IHyprRenderer::makeSnapshotFB(PHLLS pLayer) {
    if (m_context.active())
        return nullptr;

    // we trust the window is valid.
    const auto PMONITOR = pLayer->m_monitor.lock();

    if (!PMONITOR || !PMONITOR->m_output || PMONITOR->m_pixelSize.x <= 0 || PMONITOR->m_pixelSize.y <= 0)
        return nullptr;

    LOG(Log::DEBUG, "renderer: making a snapshot of layer {:x}", rc<uintptr_t>(pLayer.get()));

    // we need to "damage" the entire monitor
    // so that we render the entire window
    // this is temporary, doesn't mess with the actual damage
    CRegion    fakeDamage{0, 0, sc<int>(PMONITOR->m_transformedSize.x), sc<int>(PMONITOR->m_transformedSize.y)};

    const auto PFRAMEBUFFER = acquireSnapshotFB(PMONITOR, PMONITOR->m_transformedSize, snapshotFormat(PMONITOR), "layer snapshot", true);
    if (!PFRAMEBUFFER)
        return nullptr;
    PFRAMEBUFFER->setImageDescription(PMONITOR->workBufferImageDescription());

    if (!beginFullFakeRender(PMONITOR, fakeDamage, PFRAMEBUFFER))
        return nullptr;
    bool              finishing = false;
    const CScopeGuard cleanup([&] {
        if (!finishing)
            abortRender();
    });

    m_context.m_renderingSnapshot = true;

    draw(m_context, CClearPassElement::SClearData{CHyprColor(0, 0, 0, 0)});
    startRenderPass(m_context);

    LOG(Log::DEBUG, "renderer: cleared a snapshot of layer {:x}", rc<uintptr_t>(pLayer.get()));

    // draw the layer
    renderLayer(m_context, pLayer, PMONITOR, Time::steadyNow());

    LOG(Log::DEBUG, "renderer: rendered a snapshot of layer {:x}", rc<uintptr_t>(pLayer.get()));

    finishing = true;
    endRender();

    LOG(Log::DEBUG, "renderer: made a snapshot of layer {:x}", rc<uintptr_t>(pLayer.get()));

    return PFRAMEBUFFER;
}

SP<IFramebuffer> IHyprRenderer::makeSnapshotFB(WP<Desktop::View::CPopup> popup) {
    return makeSnapshotFB(popup, eSceneMode::MONITOR);
}

SP<IFramebuffer> IHyprRenderer::makeSnapshotFB(WP<Desktop::View::CPopup> popup, eSceneMode mode) {
    if (m_context.active())
        return nullptr;

    const bool WORKSPACE = mode != eSceneMode::MONITOR;
    const auto WINDOW    = popup->windowOwner();
    if (WORKSPACE && (!Screenshare::mgr() || !Screenshare::mgr()->needsWorkspaceCaptureSnapshot(WINDOW) || !shouldRenderPopup(popup, true)))
        return nullptr;

    // we trust the window is valid.
    const auto PMONITOR = WINDOW ? WINDOW->presentation().monitor() : popup->getMonitor();

    if (!PMONITOR || !PMONITOR->m_output || PMONITOR->m_pixelSize.x <= 0 || PMONITOR->m_pixelSize.y <= 0)
        return nullptr;

    if (!WORKSPACE && (!popup->mapped() || !popupInputAllowsRendering(popup) || !popup->alphaNonZero()))
        return nullptr;

    LOG(Log::DEBUG, "renderer: making a snapshot of {:x}", rc<uintptr_t>(popup.get()));

    CRegion    fakeDamage{0, 0, PMONITOR->m_transformedSize.x, PMONITOR->m_transformedSize.y};

    const auto PFRAMEBUFFER = acquireSnapshotFB(PMONITOR, PMONITOR->m_transformedSize, WORKSPACE ? DRM_FORMAT_ARGB8888 : snapshotFormat(PMONITOR),
                                                WORKSPACE ? "workspace popup snapshot" : "popup snapshot", !WORKSPACE);
    if (!PFRAMEBUFFER)
        return nullptr;
    PFRAMEBUFFER->setImageDescription(WORKSPACE ? DEFAULT_SRGB_IMAGE_DESCRIPTION : PMONITOR->workBufferImageDescription());

    SRenderOptions options;
    if (WORKSPACE)
        options.sceneResources = makeShared<CSceneResources>(createFB("workspace snapshot blur"),
                                                             SSceneBufferDescription{.format = DRM_FORMAT_ARGB8888, .imageDescription = DEFAULT_SRGB_IMAGE_DESCRIPTION});

    if (!beginRender(PMONITOR, fakeDamage, RENDER_MODE_FULL_FAKE, nullptr, PFRAMEBUFFER, true, options))
        return nullptr;
    bool              finishing = false;
    const CScopeGuard cleanup([&] {
        if (!finishing)
            abortRender();
    });

    m_context.m_renderingSnapshot    = true;
    m_context.m_renderingCapture     = WORKSPACE;
    m_context.m_blockSurfaceFeedback = WORKSPACE;

    auto& ctx = m_context;
    draw(ctx, CClearPassElement::SClearData{CHyprColor(0, 0, 0, 0)});

    CSurfacePassElement::SRenderData renderdata;
    renderdata.pos             = popup->coordsGlobal();
    renderdata.alpha           = 1.F;
    renderdata.dontRound       = true; // don't round popups
    renderdata.pMonitor        = PMONITOR;
    renderdata.squishOversized = false; // don't squish popups
    renderdata.popup           = true;
    renderdata.blur            = false;

    if (WORKSPACE) {
        renderdata.workspacePresentation = WINDOW->presentation().renderPresentation(mode);
        // coordsGlobal() contains the raw window position, without workspace offsets.
        renderdata.pos += renderdata.workspacePresentation.floatingOffset;
        renderdata.alpha              = WINDOW->m_ruleApplicator->opaque().valueOrDefault() ? 1.F : renderdata.workspacePresentation.alpha;
        renderdata.fadeAlpha          = renderdata.workspacePresentation.fadeAlpha;
        renderdata.pWindow            = WINDOW;
        renderdata.useNearestNeighbor = WINDOW->m_ruleApplicator->nearestNeighbor().valueOrDefault();
    }

    popup->wlSurface()->resource()->breadthfirst(
        [this, &ctx, &renderdata](SP<CWLSurfaceResource> s, const Vector2D& offset, void* data) {
            if (!s->m_current.texture)
                return;

            if (s->m_current.size.x < 1 || s->m_current.size.y < 1)
                return;

            renderdata.localPos    = offset;
            renderdata.texture     = s->m_current.texture;
            renderdata.surface     = s;
            renderdata.mainSurface = false;
            addPassElement(ctx, makeUnique<CSurfacePassElement>(renderdata));
            renderdata.surfaceCounter++;
        },
        nullptr);

    finishing = true;
    endRender();

    return PFRAMEBUFFER;
}

void IHyprRenderer::renderFadeouts(CRenderContext& ctx, PHLMONITOR monitor, Desktop::eFadeoutPlane plane, PHLWORKSPACE workspace) {
    renderFadeouts(ctx, monitor, plane, workspace, eSceneMode::MONITOR);
}

void IHyprRenderer::renderFadeouts(CRenderContext& ctx, PHLMONITOR monitor, Desktop::eFadeoutPlane plane, PHLWORKSPACE workspace, eSceneMode mode, eFadeoutFilter filter) {
    if (!monitor)
        return;

    if (mode != eSceneMode::MONITOR && !workspace)
        return;

    std::vector<SP<Desktop::IFadeout>> fadeouts;
    for (auto const& fadeout : Desktop::fadingOutState()->fadeouts()) {
        if (!fadeout || fadeout->monitor() != monitor || fadeout->done())
            continue;

        const auto SOURCE = fadeout->source();
        if (!ctx.shouldRenderContent(SOURCE.noScreenShare))
            continue;

        if (sceneFadeoutPlane(mode, fadeout->plane(), SOURCE.pinned) != plane)
            continue;

        const bool IS_WS_FS_FADEOUT = isWorkspaceFullscreenWindow(fadeout->followedWindow());
        if (filter == eFadeoutFilter::EXCLUDE_WORKSPACE_FS && IS_WS_FS_FADEOUT)
            continue;
        if (filter == eFadeoutFilter::ONLY_WORKSPACE_FS && !IS_WS_FS_FADEOUT)
            continue;

        if (mode == eSceneMode::MONITOR) {
            if (fadeout->workspace() && fadeout->workspace() != workspace)
                continue;
        } else {
            if (!sceneSelectsFadeout(mode, SOURCE.type, SOURCE.workspace && SOURCE.workspace == workspace, SOURCE.pinned))
                continue;
        }

        fadeouts.emplace_back(fadeout);
    }

    std::ranges::sort(fadeouts, {}, [](const auto& fadeout) { return fadeout->zIndex(); });

    CRegion fakeDamage{0, 0, monitor->m_transformedSize.x, monitor->m_transformedSize.y};
    for (auto const& fadeout : fadeouts) {
        const auto FB = fadeout->framebuffer(mode);
        if (!FB || !FB->getTexture())
            continue;

        const auto EFFECTS = fadeout->effects();

        if (EFFECTS.dimAroundAlpha > 0.F) {
            CRectPassElement::SRectData data;
            data.box   = {0, 0, monitor->m_transformedSize.x, monitor->m_transformedSize.y};
            data.color = CHyprColor(0, 0, 0, EFFECTS.dimAroundAlpha);
            addPassElement(ctx, makeUnique<CRectPassElement>(data));
        }

        if (EFFECTS.preBlur) {
            CRectPassElement::SRectData data;
            data.box           = EFFECTS.preBlur->box;
            data.color         = CHyprColor(0, 0, 0, 0);
            data.blur          = true;
            data.blurA         = EFFECTS.preBlur->alpha;
            data.round         = EFFECTS.preBlur->round;
            data.roundingPower = EFFECTS.preBlur->roundingPower;
            data.xray          = EFFECTS.preBlur->xray;
            addPassElement(ctx, makeUnique<CRectPassElement>(data));
        }

        if (const auto WIN = fadeout->followedWindow(); WIN && WIN->isSizeChangePending() && WIN->sizeChangeSurfaceMatchesOld())
            continue;

        const float FADEOUT_ALPHA = fadeout->alpha();
        if (FADEOUT_ALPHA < 0.004F)
            continue;

        CTexPassElement::SRenderData data;
        data.tex                   = FB->getTexture();
        data.box                   = fadeout->renderBox(mode);
        data.a                     = FADEOUT_ALPHA;
        data.damage                = fakeDamage;
        data.blur                  = EFFECTS.textureBlur.enabled;
        data.blurA                 = EFFECTS.textureBlur.alpha;
        data.forceBlurBlend        = EFFECTS.textureBlur.forceBlend;
        data.blurMask              = EFFECTS.textureBlur.blurMask;
        data.blurStrength          = EFFECTS.textureBlur.blurStrength;
        data.blurVariant           = EFFECTS.textureBlur.blurVariant;
        data.blurShapeInvalid      = true;
        data.ignoreAlpha           = EFFECTS.textureBlur.ignoreAlpha;
        data.blockBlurOptimization = EFFECTS.textureBlur.blockBlurOptimization;
        if (EFFECTS.clipBox)
            data.clipRegion = CRegion{*EFFECTS.clipBox};

        addPassElement(ctx, makeUnique<CTexPassElement>(std::move(data)));
    }
}

NColorManagement::PImageDescription IHyprRenderer::workBufferImageDescription(const CRenderContext& ctx) {
    if (ctx.sceneResources() && ctx.sceneResources()->bufferDescription())
        return ctx.sceneResources()->bufferDescription()->imageDescription;

    if (!ctx.m_data.pMonitor)
        return LINEAR_IMAGE_DESCRIPTION;

    return ctx.m_data.pMonitor->workBufferImageDescription();
}

SP<ITexture> IHyprRenderer::renderSplash(const std::function<SP<ITexture>(const int, const int, unsigned char* const)>& handleData, const int fontSize, const int maxWidth,
                                         const int maxHeight) {
    static auto PSPLASHCOLOR = CConfigValue<Config::INTEGER>("misc:col.splash");
    static auto PSPLASHFONT  = CConfigValue<std::string>("misc:splash_font_family");
    static auto FALLBACKFONT = CConfigValue<std::string>("misc:font_family");

    const auto  FONTFAMILY = *PSPLASHFONT != STRVAL_EMPTY ? *PSPLASHFONT : *FALLBACKFONT;
    const auto  COLOR      = CHyprColor(*PSPLASHCOLOR);

    const auto  CAIROSURFACE = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, maxWidth, maxHeight);
    const auto  CAIRO        = cairo_create(CAIROSURFACE);

    cairo_set_antialias(CAIRO, CAIRO_ANTIALIAS_GOOD);
    cairo_save(CAIRO);
    cairo_set_source_rgba(CAIRO, 0, 0, 0, 0);
    cairo_set_operator(CAIRO, CAIRO_OPERATOR_SOURCE);
    cairo_paint(CAIRO);
    cairo_restore(CAIRO);

    PangoLayout*          layoutText = pango_cairo_create_layout(CAIRO);
    PangoFontDescription* pangoFD    = pango_font_description_new();

    pango_font_description_set_family_static(pangoFD, FONTFAMILY.c_str());
    pango_font_description_set_absolute_size(pangoFD, fontSize * PANGO_SCALE);
    pango_font_description_set_style(pangoFD, PANGO_STYLE_NORMAL);
    pango_font_description_set_weight(pangoFD, PANGO_WEIGHT_NORMAL);
    pango_layout_set_font_description(layoutText, pangoFD);

    cairo_set_source_rgba(CAIRO, COLOR.r, COLOR.g, COLOR.b, COLOR.a);
    int textW = 0, textH = 0;
    pango_layout_set_text(layoutText, Core::compositor()->m_currentSplash.c_str(), -1);
    pango_layout_get_size(layoutText, &textW, &textH);
    textW = std::ceil((float)textW / PANGO_SCALE + fontSize / 10.f);
    textH = std::ceil((float)textH / PANGO_SCALE + fontSize / 10.f);

    cairo_move_to(CAIRO, 0, 0);
    pango_cairo_show_layout(CAIRO, layoutText);

    pango_font_description_free(pangoFD);
    g_object_unref(layoutText);

    cairo_surface_flush(CAIROSURFACE);

    const auto smallSurf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, textW, textH);
    const auto small     = cairo_create(smallSurf);
    cairo_set_source_surface(small, CAIROSURFACE, 0, 0);
    cairo_rectangle(small, 0, 0, textW, textH);
    cairo_set_operator(small, CAIRO_OPERATOR_SOURCE);
    cairo_fill(small);
    cairo_surface_flush(smallSurf);

    auto tex = handleData(textW, textH, cairo_image_surface_get_data(smallSurf));

    cairo_surface_destroy(smallSurf);
    cairo_destroy(small);

    cairo_surface_destroy(CAIROSURFACE);
    cairo_destroy(CAIRO);
    return tex;
}

// color, target description, SDR min and max luminance, saturation, brightness
using ColorConversionKey = std::tuple<float, float, float, float, uint64_t, float, int, float, float>;

struct SColorConversionKeyHash {
    size_t operator()(const ColorConversionKey& key) const {
        size_t hash = 0;

        // fold each tuple element to a order sensitive hash the constant is
        // the 64-bit golden-ratio value used to
        // distribute bits and reduce collisions between adjacent fields.
        const auto hashCombine = [&hash](const auto& value) { hash ^= std::hash<std::decay_t<decltype(value)>>{}(value) + 0x9e3779b97f4a7c15ULL + (hash << 6) + (hash >> 2); };

        std::apply([&hashCombine](const auto&... values) { (hashCombine(values), ...); }, key);

        return hash;
    }
};

constexpr const size_t MAX_COLOR_CONVERSION_CACHE_SIZE = 4096;

static auto            colorConversionCache = []() {
    std::unordered_map<ColorConversionKey, CHyprColor, SColorConversionKeyHash> cache;
    cache.reserve(MAX_COLOR_CONVERSION_CACHE_SIZE);
    return cache;
}();

//
CHyprColor IHyprRenderer::getConvertedColor(CRenderContext& ctx, const CHyprColor& color) {
    const auto DESCR = ctx.m_data.currentFB ? ctx.m_data.currentFB->imageDescription() : workBufferImageDescription(ctx);

    if (!DESCR) {
        LOG(Log::ERR, "getConvertedColor: failed to get image description");
        return color;
    }

    if (colorConversionCache.size() >= MAX_COLOR_CONVERSION_CACHE_SIZE)
        colorConversionCache.clear();

    const auto               PMONITOR        = ctx.m_data.pMonitor;
    const float              SDRMINLUMINANCE = PMONITOR ? PMONITOR->m_sdrMinLuminance : -1.F;
    const int                SDRMAXLUMINANCE = PMONITOR ? PMONITOR->m_sdrMaxLuminance : -1;
    const ColorConversionKey key             = {
        color.r, color.g, color.b, color.a, DESCR->id(), SDRMINLUMINANCE, SDRMAXLUMINANCE, PMONITOR ? PMONITOR->m_sdrSaturation : 1.F, PMONITOR ? PMONITOR->m_sdrBrightness : 1.F,
    };

    if (const auto IT = colorConversionCache.find(key); IT != colorConversionCache.end())
        return IT->second;

    const auto settings  = getCMSettings(ctx, DEFAULT_SRGB_IMAGE_DESCRIPTION, DESCR, nullptr, true, SDRMINLUMINANCE, SDRMAXLUMINANCE);
    const auto converted = convertColor(color, DEFAULT_SRGB_IMAGE_DESCRIPTION, DESCR, settings);
    colorConversionCache.emplace(key, converted);

    return converted;
}
