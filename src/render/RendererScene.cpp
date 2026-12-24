#include "Renderer.hpp"
#include "RendererInternal.hpp"
#include "../desktop/rule/BlurRuleEffects.hpp"
#include "../desktop/view/Subsurface.hpp"
#include "../Compositor.hpp"
#include "../helpers/math/Math.hpp"
#include <algorithm>
#include <aquamarine/backend/DRM.hpp>
#include <aquamarine/output/Output.hpp>
#include <cerrno>
#include <cmath>
#include <cstring>
#include <drm_mode.h>
#include "decorations/titlebar/WindowMotion.hpp"
#include "../config/ConfigValue.hpp"
#include "../config/ConfigManager.hpp"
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
#include "../protocols/core/Compositor.hpp"
#include "../layout/algorithm/Algorithm.hpp"
#include "../layout/algorithm/FloatingAlgorithm.hpp"
#include "../layout/space/Space.hpp"
#include "../desktop/DesktopTypes.hpp"
#include "../event/EventBus.hpp"
#include "../output/Monitor.hpp"
#include "../state/MonitorState.hpp"
#include "../state/workspace/State.hpp"
#include "macros.hpp"
#include "pass/ClearPassElement.hpp"
#include "pass/RectPassElement.hpp"
#include "pass/RendererHintsPassElement.hpp"
#include "pass/SurfacePassElement.hpp"
#include "pass/BackdropScopePassElement.hpp"
#include "scene/SceneSelection.hpp"
#include "SceneResources.hpp"
#include "../debug/log/Logger.hpp"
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
#include <type_traits>
#include <unordered_map>

#include <hyprutils/utils/ScopeGuard.hpp>
using namespace Hyprutils::Utils;
using namespace Hyprutils::OS;
using namespace Desktop::View;
using namespace Render;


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

bool Render::Detail::isWorkspaceFullscreenWindow(const PHLWINDOW& w) {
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

        if (Render::Detail::isWorkspaceFullscreenWindow(w))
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

        if (PWORKSPACE != pWorkspace || !Render::Detail::isWorkspaceFullscreenWindow(w)) {
            if (mode != eSceneMode::MONITOR)
                continue;

            if (!(PWORKSPACE && (PWORKSPACE->m_renderOffset->isBeingAnimated() || PWORKSPACE->m_alpha->isBeingAnimated() || PWORKSPACE->m_forceRendering)))
                continue;

            if (w->presentation().monitor() != pMonitor)
                continue;
        }

        if (!Render::Detail::isWorkspaceFullscreenWindow(w))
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
            !w->presentation().shouldRenderOverFullscreen() || !w->mapped() || Render::Detail::isWorkspaceFullscreenWindow(w);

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

bool Render::Detail::popupInputAllowsRendering(WP<Desktop::View::CPopup> popup) {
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

bool Render::Detail::shouldRenderPopup(WP<Desktop::View::CPopup> popup, bool workspaceScene) {
    if (!popup || !popup->mapped() || !popup->resource())
        return false;

    return sceneSelectsPopup(workspaceScene,
                             {
                                 .mapped       = true,
                                 .hasResource  = true,
                                 .alphaVisible = popup->alphaNonZero(),
                                 .inert        = popup->inert(),
                                 .acceptsInput = !workspaceScene && Render::Detail::popupInputAllowsRendering(popup),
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
                    if (!Render::Detail::shouldRenderPopup(popup, renderdata.workspacePresentation.workspaceScene))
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
                if (!Render::Detail::shouldRenderPopup(popup, workspaceScene))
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
