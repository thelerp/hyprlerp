#include "AnimationManager.hpp"
#include "../Compositor.hpp"
#include "../desktop/DesktopTypes.hpp"
#include "../helpers/AnimatedVariable.hpp"
#include "../macros.hpp"
#include "../config/ConfigValue.hpp"
#include "../desktop/view/window/Window.hpp"
#include "../desktop/view/window/WindowEffectsController.hpp"
#include "../desktop/view/window/WindowPresentation.hpp"
#include "../render/decorations/IHyprWindowDecoration.hpp"
#include "../desktop/view/LayerSurface.hpp"
#include "../eventLoop/EventLoopManager.hpp"
#include "../fullscreen/FullscreenController.hpp"
#include "../fullscreen/FullscreenTypes.hpp"
#include "../render/Renderer.hpp"
#include "../event/EventBus.hpp"
#include "../state/MonitorState.hpp"

#include <hyprgraphics/color/Color.hpp>
#include <hyprutils/animation/AnimatedVariable.hpp>
#include <hyprutils/animation/AnimationManager.hpp>
#include <algorithm>
#include <cmath>

using namespace Animation;

UP<CHyprAnimationManager>& Animation::mgr() {
    static UP<CHyprAnimationManager> p;
    return p;
}

static int wlTick(SP<EventLoop::CEventLoopTimer> self, void* data) {
    if (mgr())
        mgr()->frameTick();

    return 0;
}

CHyprAnimationManager::CHyprAnimationManager() {
    m_animationTimer = makeShared<EventLoop::CEventLoopTimer>(std::chrono::microseconds(500), wlTick, nullptr);
    if (EventLoop::mgr()) // null in --verify-config mode
        EventLoop::mgr()->addTimer(m_animationTimer);

    addBezierWithName("linear", Vector2D(0.0, 0.0), Vector2D(1.0, 1.0));
}

// returns false if the var was warped. Warping runs the end callback, which may destroy the var.
template <Animable VarType>
static bool updateVariable(CAnimatedVariable<VarType>& av, const float POINTY, bool warp = false) {
    if (warp || av.value() == av.goal()) {
        av.warp(true, false);
        return false;
    }

    const auto DELTA = av.goal() - av.begun();
    av.value()       = av.begun() + DELTA * POINTY;
    return true;
}

// see updateVariable
static bool updateColorVariable(CAnimatedVariable<CHyprColor>& av, const float POINTY, bool warp = false) {
    if (warp || av.value() == av.goal()) {
        av.warp(true, false);
        return false;
    }

    // convert both to OkLab, then lerp that, and convert back.
    // This is not as fast as just lerping rgb, but it's WAY more precise...
    // Use the CHyprColor cache for OkLab

    const auto&                L1 = av.begun().asOkLab();
    const auto&                L2 = av.goal().asOkLab();

    const Hyprgraphics::CColor lerped = Hyprgraphics::CColor::SOkLab{
        .l = std::lerp(L1.l, L2.l, POINTY),
        .a = std::lerp(L1.a, L2.a, POINTY),
        .b = std::lerp(L1.b, L2.b, POINTY),
    };

    av.value() = {lerped, std::lerp(av.begun().a, av.goal().a, POINTY)};
    return true;
}

static SAnimationContext& getContext(Hyprutils::Animation::CBaseAnimatedVariable* pAV) {
    switch (pAV->m_Type) {
        case AVARTYPE_FLOAT: return dc<CAnimatedVariable<float>*>(pAV)->m_Context;
        case AVARTYPE_VECTOR: return dc<CAnimatedVariable<Vector2D>*>(pAV)->m_Context;
        case AVARTYPE_COLOR: return dc<CAnimatedVariable<CHyprColor>*>(pAV)->m_Context;
        default: UNREACHABLE();
    }
}

static void damageWindowForPolicies(PHLWINDOW pWindow, bool entire, const std::vector<SP<IHyprWindowDecoration>>& decorations) {
    if (entire)
        Render::renderer()->damageWindow(pWindow); // damageWindow already damages all decorations
    else
        for (const auto& decoration : decorations)
            decoration->damageEntire();
}

static void preDamageWorkspace(PHLWORKSPACE pWorkspace, PHLMONITOR pMonitor) {
    // don't damage the whole monitor on workspace change, unless it's a special workspace, because dim/blur etc
    if (pWorkspace->type() == Workspace::eWorkspaceType::SPECIAL)
        Render::renderer()->damageMonitor(pMonitor);

    // TODO: just make this into a damn callback already vax...
    for (auto const& w : Desktop::windowState()->windows()) {
        if (!w->mapped() || w->isHidden() || w->presentation().workspace() != pWorkspace)
            continue;

        if (w->isFloating() && !(w->m_state & Desktop::View::WINDOW_STATE_PINNED)) {
            // still doing the full damage hack for floating because sometimes when the window
            // goes through multiple monitors the last rendered frame is missing damage somehow??
            const CBox windowBoxNoOffset = w->getFullWindowBoundingBox();
            const CBox monitorBox        = {pMonitor->m_position, pMonitor->m_size};
            if (windowBoxNoOffset.intersection(monitorBox) != windowBoxNoOffset) // on edges between multiple monitors
                Render::renderer()->damageWindow(w, true);
        }

        if (pWorkspace->type() == Workspace::eWorkspaceType::SPECIAL)
            Render::renderer()->damageWindow(w, true); // hack for special too because it can cross multiple monitors
    }

    // damage any workspace window that is on any monitor
    for (auto const& w : Desktop::windowState()->windows()) {
        if (!validMapped(w) || w->presentation().workspace() != pWorkspace || (w->m_state & Desktop::View::WINDOW_STATE_PINNED))
            continue;

        Render::renderer()->damageWindow(w);
    }
}

static float computePresentationLeadMs(const PHLMONITOR& mon, Time::steady_tp now) {
    if (!mon || !mon->m_hasPresentTime || mon->m_vrrActive)
        return 0.f;
    const auto TARGET = mon->predictNextPresentTime(now);
    if (TARGET <= now)
        return 0.f;
    return std::chrono::duration<float, std::milli>(TARGET - now).count();
}

static PHLMONITOR ownerMonitorForContext(const SAnimationContext& ctx) {
    if (auto w = ctx.pWindow.lock())
        return w->presentation().monitor();
    if (auto ws = ctx.pWorkspace.lock())
        return ws->m_monitor.lock();
    if (auto ls = ctx.pLayer.lock())
        return State::monitorState()->query().vec(ls->position(Desktop::View::IGeometric::GEOMETRIC_GOAL) + ls->size(Desktop::View::IGeometric::GEOMETRIC_GOAL) / 2.F).run();
    return nullptr;
}

float CHyprAnimationManager::presentationLeadMsFor(PHLMONITOR pMonitor) const {
    return computePresentationLeadMs(pMonitor, std::chrono::steady_clock::now());
}

template <Animable VarType>
static void handleUpdate(CAnimatedVariable<VarType>& av, bool warp, const PHLMONITOR& frameMonitor, Time::steady_tp now) {
    bool       animationsDisabled = warp;
    PHLMONITOR ownerMonitor       = frameMonitor;

    if (auto w = av.m_Context.pWindow.lock()) {
        ownerMonitor = w->presentation().monitor();
        if (!ownerMonitor)
            return;
        animationsDisabled = w->m_ruleApplicator->noAnim().valueOr(animationsDisabled);
    } else if (auto ws = av.m_Context.pWorkspace.lock()) {
        ownerMonitor = ws->m_monitor.lock();
        if (!ownerMonitor)
            return;
    } else if (auto ls = av.m_Context.pLayer.lock()) {
        ownerMonitor =
            State::monitorState()->query().vec(ls->position(Desktop::View::IGeometric::GEOMETRIC_GOAL) + ls->size(Desktop::View::IGeometric::GEOMETRIC_GOAL) / 2.F).run();
        if (!ownerMonitor)
            return;
        animationsDisabled = animationsDisabled || ls->m_ruleApplicator->noanim().valueOrDefault();
    }

    Hyprutils::Animation::CBaseAnimatedVariable::SCurveStepResult STEP;
    const float                                                   LEAD_MS = computePresentationLeadMs(ownerMonitor, now);

    if (!av.isSpringCurve() && LEAD_MS > 0.f) {
        const auto CFG = av.getConfig().lock();
        if (CFG && CFG->pValues && CFG->pValues->internalSpeed > 0.f) {
            const float DURATION_MS = CFG->pValues->internalSpeed * 100.f;
            const float PERCENT     = std::clamp(av.getPercent() + LEAD_MS / DURATION_MS, 0.f, 1.f);
            if (PERCENT >= 1.f)
                STEP = {.value = 1.f, .finished = true};
            else {
                const auto CURVE = mgr()->getBezier(av.getBezierName());
                STEP             = {.value = CURVE ? CURVE->getYForPoint(PERCENT) : PERCENT, .finished = false};
            }
        } else {
            STEP = av.getCurveStep();
        }
    } else {
        STEP = av.getCurveStep();
    }

    bool stillAnimating = false;

    if constexpr (std::same_as<VarType, CHyprColor>)
        stillAnimating = updateColorVariable(av, STEP.value, STEP.finished || animationsDisabled);
    else
        stillAnimating = updateVariable<VarType>(av, STEP.value, STEP.finished || animationsDisabled);

    // warp() already ran the update callback, and av may be gone by now
    if (!stillAnimating)
        return;

    av.onUpdate();
}

void CHyprAnimationManager::tick(PHLMONITOR pMonitor) {
    static std::chrono::time_point lastTick = std::chrono::steady_clock::now();
    const auto                     NOW      = std::chrono::steady_clock::now();
    m_lastTickTimeMs                        = std::chrono::duration_cast<std::chrono::microseconds>(NOW - lastTick).count() / 1000.0;
    lastTick                                = NOW;
    m_lastLeadMs                            = computePresentationLeadMs(pMonitor, NOW);

    static auto PANIMENABLED = CConfigValue<Config::BOOL>("animations:enabled");

    if (m_vActiveAnimatedVariables.empty()) {
        tickDone();
        return;
    }

    const auto CPY = m_vActiveAnimatedVariables;

    // batch damage per owner to avoid redundant damage calls, otherwise
    // we could be damaging many many times too much
    struct SDamageOwner {
        PHLWINDOW                              window;
        PHLWORKSPACE                           workspace;
        PHLLS                                  layer;
        PHLMONITOR                             monitor;
        CBox                                   previousFull;
        std::vector<SP<IHyprWindowDecoration>> decorations;
        bool                                   entire            = false;
        bool                                   trackWindowMotion = false;
    };

    std::vector<SDamageOwner> owners;
    owners.reserve(4);

    // Collect per-owner damage policies
    for (const auto& PAV : CPY) {
        if (!PAV)
            continue;

        const auto& ctx = getContext(PAV.get());
        if (pMonitor) {
            const auto avMonitor = ownerMonitorForContext(ctx);
            if (avMonitor && avMonitor != pMonitor)
                continue;
        }

        SDamageOwner* owner = nullptr;

        if (auto w = ctx.pWindow.lock()) {
            for (auto& o : owners) {
                if (o.window == w) {
                    owner = &o;
                    break;
                }
            }
            if (!owner) {
                auto monitor = w->presentation().monitor();
                if (!monitor)
                    continue;
                owners.emplace_back(SDamageOwner{.window = w, .monitor = monitor});
                owner = &owners.back();
            }
        } else if (auto ws = ctx.pWorkspace.lock()) {
            for (auto& o : owners) {
                if (o.workspace == ws) {
                    owner = &o;
                    break;
                }
            }
            if (!owner) {
                auto monitor = ws->m_monitor.lock();
                if (!monitor)
                    continue;
                owners.emplace_back(SDamageOwner{.workspace = ws, .monitor = monitor});
                owner = &owners.back();
            }
        } else if (auto ls = ctx.pLayer.lock()) {
            for (auto& o : owners) {
                if (o.layer == ls) {
                    owner = &o;
                    break;
                }
            }
            if (!owner) {
                auto monitor =
                    State::monitorState()->query().vec(ls->position(Desktop::View::IGeometric::GEOMETRIC_GOAL) + ls->size(Desktop::View::IGeometric::GEOMETRIC_GOAL) / 2.F).run();
                if (!monitor)
                    continue;
                owners.emplace_back(SDamageOwner{.layer = ls, .monitor = monitor});
                owner = &owners.back();
            }
        } else
            continue;

        switch (ctx.eDamagePolicy) {
            case AVARDAMAGE_ENTIRE:
                owner->entire = true;
                owner->decorations.clear();
                break;
            case AVARDAMAGE_DECORATION: {
                const auto DECORATION = ctx.pDecoration.lock();
                if (!owner->entire && DECORATION && std::ranges::find(owner->decorations, DECORATION) == owner->decorations.end())
                    owner->decorations.emplace_back(DECORATION);
                break;
            }
            default: break;
        }
    }

    for (auto& owner : owners) {
        if (!owner.window)
            continue;

        owner.previousFull      = owner.window->getFullWindowBoundingBox();
        owner.trackWindowMotion = true;
    }

    // pre-damage each owner once (old state)
    for (const auto& owner : owners) {
        if (owner.window)
            damageWindowForPolicies(owner.window, owner.entire, owner.decorations);
        else if (owner.workspace)
            preDamageWorkspace(owner.workspace, owner.monitor);
        else if (owner.layer) {
            CBox expandBox = owner.layer->geometricBox(Desktop::View::IGeometric::GEOMETRIC_CURRENT);
            expandBox.expand(5);
            Render::renderer()->damageBox(expandBox);
        }
    }

    // update all variable values
    for (const auto& PAV : CPY) {
        if (!PAV)
            continue;

        if (pMonitor) {
            const auto avMonitor = ownerMonitorForContext(getContext(PAV.get()));
            if (avMonitor && avMonitor != pMonitor)
                continue;
        }

        bool warp = !*PANIMENABLED || !PAV->enabled();

        switch (PAV->m_Type) {
            case AVARTYPE_FLOAT: {
                auto pTypedAV = dc<CAnimatedVariable<float>*>(PAV.get());
                RASSERT(pTypedAV, "Failed to upcast animated float");
                handleUpdate(*pTypedAV, warp, pMonitor, NOW);
            } break;
            case AVARTYPE_VECTOR: {
                auto pTypedAV = dc<CAnimatedVariable<Vector2D>*>(PAV.get());
                RASSERT(pTypedAV, "Failed to upcast animated Vector2D");
                handleUpdate(*pTypedAV, warp, pMonitor, NOW);
            } break;
            case AVARTYPE_COLOR: {
                auto pTypedAV = dc<CAnimatedVariable<CHyprColor>*>(PAV.get());
                RASSERT(pTypedAV, "Failed to upcast animated CHyprColor");
                handleUpdate(*pTypedAV, warp, pMonitor, NOW);
            } break;
            default: UNREACHABLE();
        }
    }

    for (const auto& owner : owners) {
        if (!owner.window || !owner.trackWindowMotion)
            continue;

        owner.window->effects().onPositionUpdate(owner.previousFull, owner.window->getFullWindowBoundingBox(), Desktop::View::WINDOW_UPDATE_ANIMATION);
    }

    // post-damage each owner once (new state) + schedule frames
    for (const auto& owner : owners) {
        if (owner.window)
            damageWindowForPolicies(owner.window, owner.entire, owner.decorations);
        else if (owner.workspace) {
            if (owner.entire) {
                for (auto const& w : Desktop::windowState()->windows()) {
                    if (!validMapped(w) || w->presentation().workspace() != owner.workspace || (w->m_state & Desktop::View::WINDOW_STATE_PINNED))
                        continue;

                    Render::renderer()->damageWindow(w);
                }
            }
        } else if (owner.layer) {
            if (owner.entire) {
                if (owner.layer->m_layer <= 1)
                    owner.monitor->m_blurFBDirty = true;

                CBox expandBox = owner.layer->geometricBox(Desktop::View::IGeometric::GEOMETRIC_CURRENT);
                expandBox.expand(5);
                Render::renderer()->damageBox(expandBox);
            }
        }

        const auto WORKSPACE = owner.monitor->getCurrentWorkspace();
        if (!Fullscreen::controller()->getPresentedFullscreenWindow(WORKSPACE, Fullscreen::FSMODE_FULLSCREEN))
            owner.monitor->scheduleFrame(Aquamarine::IOutput::AQ_SCHEDULE_ANIMATION);
    }

    tickDone();
}

void CHyprAnimationManager::frameTick(PHLMONITOR pMonitor) {
    onTicked();

    const bool MANUALTICK = m_manualTickRequested;
    m_manualTickRequested = false;

    if (!MANUALTICK && !shouldTickForNext())
        return;

    if UNLIKELY (!Core::compositor()->m_sessionActive || !std::ranges::any_of(State::monitorState()->monitors(), [](const auto& mon) { return mon->m_enabled && mon->m_output; }))
        return;

    const bool RENDER_TICK = pMonitor != nullptr;
    const bool SHOULD_RUN  = !m_lastTickValid || m_lastTickTimer.getMillis() >= 1.0f || (RENDER_TICK && m_lastTickMonitor.lock() != pMonitor);

    if (SHOULD_RUN) {
        m_lastTickTimer.reset();
        m_lastTickValid   = true;
        m_lastTickMonitor = pMonitor;
        m_inFrameTick     = true;

        tick(pMonitor);
        Event::bus()->m_events.tick.emit();

        m_inFrameTick = false;
    } else if (MANUALTICK)
        m_manualTickRequested = true;

    if (m_manualTickRequested || shouldTickForNext()) {
        // When driven by monitor rendering, frame callbacks wake us every vblank; only arm a
        // safety fallback timer so headless/fullscreen-suppressed animations still complete
        // without causing 1ms mid-frame CPU wakeups.
        int fallbackMs = 34;
        if (pMonitor) {
            const auto INTERVAL_MS = std::chrono::duration_cast<std::chrono::milliseconds>(pMonitor->refreshInterval()).count();
            fallbackMs             = std::clamp(sc<int>(INTERVAL_MS * 2), 20, 50);
        }
        scheduleTickWithDelay(std::chrono::milliseconds(fallbackMs));
    }
}

void CHyprAnimationManager::requestTick() {
    m_manualTickRequested = true;
    if (!m_inFrameTick)
        scheduleTick();
}

bool CHyprAnimationManager::hasActiveAnimationFor(PHLMONITOR pMonitor, bool ignoreFullscreenSuppression) const {
    if (!pMonitor || !pMonitor->m_enabled || !pMonitor->m_output || m_vActiveAnimatedVariables.empty())
        return false;

    const auto WORKSPACE = pMonitor->getCurrentWorkspace();
    if (!ignoreFullscreenSuppression && Fullscreen::controller()->getPresentedFullscreenWindow(WORKSPACE, Fullscreen::FSMODE_FULLSCREEN))
        return false;

    for (const auto& PAV : m_vActiveAnimatedVariables) {
        if (!PAV)
            continue;

        const auto& ctx = getContext(PAV.get());
        if (auto w = ctx.pWindow.lock()) {
            if (w->presentation().monitor() == pMonitor)
                return true;
        } else if (auto ws = ctx.pWorkspace.lock()) {
            if (ws->m_monitor.lock() == pMonitor)
                return true;
        } else if (auto ls = ctx.pLayer.lock()) {
            const auto mon =
                State::monitorState()->query().vec(ls->position(Desktop::View::IGeometric::GEOMETRIC_GOAL) + ls->size(Desktop::View::IGeometric::GEOMETRIC_GOAL) / 2.F).run();
            if (mon == pMonitor)
                return true;
        } else {
            // Unowned AVARDAMAGE_NONE animations (Genie, Mission Control, ShowDesktop, fadeouts).
            return true;
        }
    }

    return false;
}

void CHyprAnimationManager::scheduleTick() {
    if (m_inFrameTick)
        return;

    bool hasScheduledMonitor = false;
    bool needsFallbackTimer  = m_manualTickRequested || m_vActiveAnimatedVariables.empty();

    if (State::monitorState()) {
        std::vector<PHLMONITOR> targetMonitors;
        bool                    hasUnowned = false;

        for (const auto& PAV : m_vActiveAnimatedVariables) {
            if (!PAV)
                continue;

            const auto& ctx = getContext(PAV.get());
            if (const auto mon = ownerMonitorForContext(ctx)) {
                if (mon->m_enabled && mon->m_output) {
                    if (!std::ranges::contains(targetMonitors, mon))
                        targetMonitors.push_back(mon);
                } else {
                    needsFallbackTimer = true;
                }
            } else if (ctx.pWindow.expired() && ctx.pWorkspace.expired() && ctx.pLayer.expired()) {
                hasUnowned = true;
            } else {
                needsFallbackTimer = true;
            }
        }

        if (hasUnowned) {
            for (const auto& mon : State::monitorState()->monitors()) {
                if (mon && mon->m_enabled && mon->m_output && !std::ranges::contains(targetMonitors, mon))
                    targetMonitors.push_back(mon);
            }
            needsFallbackTimer = true;
        }

        const bool hasBackend = Core::compositor() && Core::compositor()->m_aqBackend;
        for (const auto& mon : targetMonitors) {
            if (!hasBackend || !mon->m_dpmsStatus) {
                needsFallbackTimer = true;
                continue;
            }
            const auto WORKSPACE = mon->getCurrentWorkspace();
            if (Fullscreen::controller() && Fullscreen::controller()->getPresentedFullscreenWindow(WORKSPACE, Fullscreen::FSMODE_FULLSCREEN)) {
                needsFallbackTimer = true;
                continue;
            }
            mon->scheduleFrame(Aquamarine::IOutput::AQ_SCHEDULE_ANIMATION);
            hasScheduledMonitor = true;
        }
    }

    if (!hasScheduledMonitor || needsFallbackTimer)
        scheduleTickWithDelay(std::chrono::milliseconds(32));
}

void CHyprAnimationManager::scheduleTickWithDelay(std::chrono::milliseconds delay) {
    if (!m_animationTimer || !EventLoop::mgr()) {
        m_tickScheduled  = false;
        m_scheduledDelay = std::chrono::milliseconds(0);
        return;
    }

    if (m_tickScheduled && m_scheduledDelay > std::chrono::milliseconds(0) && m_scheduledDelay <= delay)
        return;

    m_tickScheduled  = true;
    m_scheduledDelay = delay;
    m_animationTimer->updateTimeout(delay);
}

void CHyprAnimationManager::onTicked() {
    m_tickScheduled  = false;
    m_scheduledDelay = std::chrono::milliseconds(0);
}

void CHyprAnimationManager::resetTickState() {
    m_lastTickValid  = false;
    m_tickScheduled  = false;
    m_scheduledDelay = std::chrono::milliseconds(0);
    m_lastLeadMs     = 0.f;
    m_lastTickMonitor.reset();
}

std::string CHyprAnimationManager::styleValidInConfigVar(const std::string& config, const std::string& style) {
    if (config.starts_with("window")) {
        if (style.starts_with("slide") || style == "gnome" || style == "gnomed")
            return "";
        else if (style.starts_with("popin")) {
            // try parsing
            float minPerc = 0.f;
            if (style.find('%') != std::string::npos) {
                try {
                    auto percstr = style.substr(style.find_last_of(' '));
                    minPerc      = std::stoi(percstr.substr(0, percstr.length() - 1));
                } catch (std::exception& e) { return "invalid minperc"; }

                return "";
            }

            minPerc; // fix warning

            return "";
        }

        return "unknown style";
    } else if (config.starts_with("workspaces") || config.starts_with("specialWorkspace")) {
        if (style == "slide" || style == "slidevert" || style == "fade")
            return "";
        else if (style.starts_with("slide")) {
            // try parsing
            float movePerc = 0.f;
            if (style.find('%') != std::string::npos) {
                try {
                    auto percstr = style.substr(style.find_last_of(' ') + 1);
                    movePerc     = std::stoi(percstr.substr(0, percstr.length() - 1));
                } catch (std::exception& e) { return "invalid movePerc"; }

                return "";
            }

            movePerc; // fix warning

            return "";
        }

        return "unknown style";
    } else if (config.ends_with("angle")) {
        if (style == "loop" || style == "once")
            return "";
        return "unknown style";
    } else if (config.starts_with("layers")) {
        if (style.empty() || style == "fade" || style.starts_with("slide"))
            return "";
        else if (style.starts_with("popin")) {
            // try parsing
            float minPerc = 0.f;
            if (style.find('%') != std::string::npos) {
                try {
                    auto percstr = style.substr(style.find_last_of(' '));
                    minPerc      = std::stoi(percstr.substr(0, percstr.length() - 1));
                } catch (std::exception& e) { return "invalid minperc"; }

                return "";
            }

            minPerc; // fix warning

            return "";
        }
        return "unknown style";
    } else {
        return "animation has no styles";
    }

    return "";
}
