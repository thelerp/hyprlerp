#include "AnimationManager.hpp"
#include "../Compositor.hpp"
#include "../desktop/DesktopTypes.hpp"
#include "../helpers/AnimatedVariable.hpp"
#include "../macros.hpp"
#include "../config/ConfigManager.hpp"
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

    if (const auto SIGNALS = getSignals()) {
        m_disconnectListener = SIGNALS->disconnect.listen([this](WP<Hyprutils::Animation::CBaseAnimatedVariable> var) {
            if (const auto* raw = var.get())
                m_springTracks.erase(raw);
        });
    }

    addBezierWithName("linear", Vector2D(0.0, 0.0), Vector2D(1.0, 1.0));
}

void CHyprAnimationManager::addBezierWithName(std::string name, const Vector2D& p1, const Vector2D& p2) {
    Hyprutils::Animation::CAnimationManager::addBezierWithName(name, p1, p2);
    if (const auto BEZ = getBezier(name))
        m_monotonicBeziers.insert_or_assign(std::move(name), SMonotonicCacheEntry{.bezier = BEZ, .monotonic = CMonotonicCurve{BEZ}});
}

void CHyprAnimationManager::removeAllBeziers() {
    Hyprutils::Animation::CAnimationManager::removeAllBeziers();
    m_monotonicBeziers.clear();
}

const CMonotonicCurve* CHyprAnimationManager::getMonotonicBezier(const std::string& name) {
    if (!bezierExists(name)) {
        m_monotonicBeziers.erase(name);
        return nullptr;
    }

    const auto BEZ = getBezier(name);
    if (!BEZ) {
        m_monotonicBeziers.erase(name);
        return nullptr;
    }

    if (const auto IT = m_monotonicBeziers.find(name); IT != m_monotonicBeziers.end() && IT->second.bezier == BEZ)
        return &IT->second.monotonic;

    auto [it, _] = m_monotonicBeziers.insert_or_assign(name, SMonotonicCacheEntry{.bezier = BEZ, .monotonic = CMonotonicCurve{BEZ}});
    return &it->second.monotonic;
}

std::optional<Vector2D> CHyprAnimationManager::springVelocityFor(const Hyprutils::Animation::CBaseAnimatedVariable* var) const {
    if (!var)
        return std::nullopt;
    const auto IT = m_springTracks.find(var);
    if (IT == m_springTracks.end() || !IT->second.initialized || IT->second.var.expired())
        return std::nullopt;
    return IT->second.currentVelocity;
}

void CHyprAnimationManager::pruneSpringTracks() {
    std::erase_if(m_springTracks, [](const auto& kv) {
        if (kv.second.var.expired())
            return true;
        const auto* P = kv.second.var.get();
        return !P || !P->isBeingAnimated();
    });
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

static Time::steady_tp seedSpringStartTime(const PHLMONITOR& mon, Time::steady_tp now) {
    if (mon && mon->m_hasPresentTime && mon->m_lastPresentTime <= now) {
        const auto REFRESH = mon->refreshInterval();
        if (REFRESH > std::chrono::nanoseconds::zero() && (now - mon->m_lastPresentTime) <= REFRESH)
            return mon->m_lastPresentTime;
    }
    return now;
}

template <Animable VarType>
static Vector2D toSpringVec(const VarType& v) {
    if constexpr (std::same_as<VarType, Vector2D>)
        return v;
    else if constexpr (std::same_as<VarType, float>)
        return Vector2D{sc<double>(v), 0.0};
    else
        return {};
}

template <Animable VarType>
static VarType fromSpringVec(const Vector2D& v) {
    if constexpr (std::same_as<VarType, Vector2D>)
        return v;
    else if constexpr (std::same_as<VarType, float>)
        return sc<float>(v.x);
    else
        return {};
}

float CHyprAnimationManager::presentationLeadMsFor(PHLMONITOR pMonitor) const {
    return computePresentationLeadMs(pMonitor, std::chrono::steady_clock::now());
}

template <Animable VarType>
void CHyprAnimationManager::handleUpdate(CAnimatedVariable<VarType>& av, const WP<Hyprutils::Animation::CBaseAnimatedVariable>& weakAV, bool warp,
                                         const PHLMONITOR& frameMonitor, Time::steady_tp now) {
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

    const float LEAD_MS = computePresentationLeadMs(ownerMonitor, now);

    if constexpr (!std::same_as<VarType, CHyprColor>) {
        if (av.isSpringCurve()) {
            std::string_view springName = av.getBezierName();
            if (springName.starts_with("spring:"))
                springName.remove_prefix(7);

            if (const auto SPRING_CURVE = getSpring(std::string{springName})) {
                if (animationsDisabled) {
                    m_springTracks.erase(&av);
                    av.warp(true, false);
                    return;
                }

                SpringPhysics::SSpringParams params = SpringPhysics::SSpringParams::fromHyprutilsSpring(*SPRING_CURVE);
                if (av.m_Context.clampMonotonic) {
                    const double minCriticalDamping = 2.0 * std::sqrt(std::max(1e-4, params.stiffness) * std::max(1e-4, params.mass));
                    params.damping                  = std::max(params.damping, minCriticalDamping);
                }

                constexpr double MAX_HANDOFF_VELOCITY = 100000.0;
                const auto       LEAD_NS = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::duration<double, std::milli>(sc<double>(LEAD_MS)));
                const auto       EVAL_TP = now + LEAD_NS;

                const Vector2D   CUR_VALUE = toSpringVec(av.value());
                const Vector2D   CUR_GOAL  = toSpringVec(av.goal());
                const Vector2D   CUR_BEGUN = toSpringVec(av.begun());

                auto&            track    = m_springTracks[&av];
                const bool       SAME_VAR = track.initialized && !track.var.expired() && track.var.get() == &av;

                if (!SAME_VAR) {
                    track.var             = weakAV;
                    track.from            = CUR_VALUE;
                    track.goal            = CUR_GOAL;
                    track.lastBegun       = CUR_BEGUN;
                    track.lastValue       = CUR_VALUE;
                    track.initialVelocity = {0.0, 0.0};
                    track.currentVelocity = {0.0, 0.0};
                    track.startTp         = seedSpringStartTime(ownerMonitor, now);
                    track.lastEvalTp      = track.startTp;
                    track.initialized     = true;
                } else if (CUR_VALUE != track.lastValue) {
                    // External discontinuous override (such as setValue) resets velocity.
                    track.from            = CUR_VALUE;
                    track.goal            = CUR_GOAL;
                    track.lastBegun       = CUR_BEGUN;
                    track.lastValue       = CUR_VALUE;
                    track.initialVelocity = {0.0, 0.0};
                    track.currentVelocity = {0.0, 0.0};
                    track.startTp         = seedSpringStartTime(ownerMonitor, now);
                    track.lastEvalTp      = track.startTp;
                } else if (CUR_GOAL != track.goal || CUR_BEGUN != track.lastBegun) {
                    // Retarget mid-flight: preserve live per-axis physical velocity directly in logical units/sec.
                    const Vector2D HANDOFF = {
                        std::clamp(track.currentVelocity.x, -MAX_HANDOFF_VELOCITY, MAX_HANDOFF_VELOCITY),
                        std::clamp(track.currentVelocity.y, -MAX_HANDOFF_VELOCITY, MAX_HANDOFF_VELOCITY),
                    };
                    track.from            = CUR_VALUE;
                    track.goal            = CUR_GOAL;
                    track.lastBegun       = CUR_BEGUN;
                    track.initialVelocity = HANDOFF;
                    track.currentVelocity = HANDOFF;
                    const auto SEEDED     = seedSpringStartTime(ownerMonitor, now);
                    track.startTp         = std::min(EVAL_TP, std::max(SEEDED, track.lastEvalTp));
                }

                const double ELAPSED_SEC = std::max(0.0, std::chrono::duration<double>(EVAL_TP - track.startTp).count());

                const auto   SAMPLE_X = SpringPhysics::solveSpringPhysics(track.from.x - track.goal.x, track.initialVelocity.x, ELAPSED_SEC, params);
                SpringPhysics::SSpringSample sampleY{};
                if constexpr (std::same_as<VarType, Vector2D>)
                    sampleY = SpringPhysics::solveSpringPhysics(track.from.y - track.goal.y, track.initialVelocity.y, ELAPSED_SEC, params);

                double dispX = SAMPLE_X.displacement;
                double velX  = SAMPLE_X.velocity;
                double dispY = sampleY.displacement;
                double velY  = sampleY.velocity;

                if (av.m_Context.clampMonotonic) {
                    auto clampAxis = [](double initialDisp, double& disp, double& vel) {
                        if (initialDisp == 0.0 || initialDisp * disp < 0.0) {
                            disp = 0.0;
                            vel  = 0.0;
                        }
                    };
                    clampAxis(track.from.x - track.goal.x, dispX, velX);
                    if constexpr (std::same_as<VarType, Vector2D>)
                        clampAxis(track.from.y - track.goal.y, dispY, velY);
                }

                double settleEps = 0.5 / 255.0;
                if constexpr (std::same_as<VarType, Vector2D>) {
                    const double MON_SCALE = (ownerMonitor && ownerMonitor->m_scale > 0.f) ? sc<double>(ownerMonitor->m_scale) : 1.0;
                    settleEps              = 0.5 / MON_SCALE;
                }

                const bool UNDAMPED_TIMEOUT = params.damping <= 1e-6 && ELAPSED_SEC >= 10.0;
                bool       settled          = UNDAMPED_TIMEOUT || SpringPhysics::isSpringTailSettled(dispX, velX, params, settleEps);
                if constexpr (std::same_as<VarType, Vector2D>)
                    settled = settled && (UNDAMPED_TIMEOUT || SpringPhysics::isSpringTailSettled(dispY, velY, params, settleEps));

                if (settled) {
                    m_springTracks.erase(&av);
                    av.warp(true, false);
                    return;
                }

                const Vector2D NEW_VAL = {track.goal.x + dispX, track.goal.y + dispY};
                track.currentVelocity  = {velX, velY};
                track.lastEvalTp       = EVAL_TP;

                av.value()      = fromSpringVec<VarType>(NEW_VAL);
                track.lastValue = toSpringVec(av.value());
                av.onUpdate();
                return;
            }
        }
    }

    Hyprutils::Animation::CBaseAnimatedVariable::SCurveStepResult STEP;

    if (!av.isSpringCurve() && (LEAD_MS > 0.f || av.m_Context.clampMonotonic)) {
        const auto CFG = av.getConfig().lock();
        if (LEAD_MS > 0.f && CFG && CFG->pValues && CFG->pValues->internalSpeed > 0.f) {
            const float DURATION_MS = CFG->pValues->internalSpeed * 100.f;
            const float PERCENT     = std::clamp(av.getPercent() + LEAD_MS / DURATION_MS, 0.f, 1.f);
            if (PERCENT >= 1.f)
                STEP = {.value = 1.f, .finished = true};
            else if (av.m_Context.clampMonotonic) {
                const auto* MONO = getMonotonicBezier(av.getBezierName());
                STEP             = {.value = MONO ? sc<float>(MONO->value(PERCENT)) : PERCENT, .finished = false};
            } else {
                const auto CURVE = getBezier(av.getBezierName());
                STEP             = {.value = CURVE ? CURVE->getYForPoint(PERCENT) : PERCENT, .finished = false};
            }
        } else if (av.m_Context.clampMonotonic) {
            const float PERCENT = std::clamp(av.getPercent(), 0.f, 1.f);
            if (PERCENT >= 1.f)
                STEP = {.value = 1.f, .finished = true};
            else {
                const auto* MONO = getMonotonicBezier(av.getBezierName());
                STEP             = {.value = MONO ? sc<float>(MONO->value(PERCENT)) : PERCENT, .finished = false};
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
    tickAt(pMonitor, std::chrono::steady_clock::now());
}

void CHyprAnimationManager::tickAt(PHLMONITOR pMonitor, Time::steady_tp NOW) {
    static std::chrono::time_point lastTick = std::chrono::steady_clock::now();
    m_lastTickTimeMs                        = std::chrono::duration_cast<std::chrono::microseconds>(NOW - lastTick).count() / 1000.0;
    lastTick                                = NOW;
    m_lastLeadMs                            = computePresentationLeadMs(pMonitor, NOW);

    bool animEnabled = true;
    if (Config::mgr()) {
        static auto PANIMENABLED = CConfigValue<Config::BOOL>("animations:enabled");
        animEnabled              = *PANIMENABLED;
    }

    if (m_vActiveAnimatedVariables.empty()) {
        tickDone();
        pruneSpringTracks();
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

        bool warp = !animEnabled || !PAV->enabled();

        switch (PAV->m_Type) {
            case AVARTYPE_FLOAT: {
                auto pTypedAV = dc<CAnimatedVariable<float>*>(PAV.get());
                RASSERT(pTypedAV, "Failed to upcast animated float");
                handleUpdate(*pTypedAV, PAV, warp, pMonitor, NOW);
            } break;
            case AVARTYPE_VECTOR: {
                auto pTypedAV = dc<CAnimatedVariable<Vector2D>*>(PAV.get());
                RASSERT(pTypedAV, "Failed to upcast animated Vector2D");
                handleUpdate(*pTypedAV, PAV, warp, pMonitor, NOW);
            } break;
            case AVARTYPE_COLOR: {
                auto pTypedAV = dc<CAnimatedVariable<CHyprColor>*>(PAV.get());
                RASSERT(pTypedAV, "Failed to upcast animated CHyprColor");
                handleUpdate(*pTypedAV, PAV, warp, pMonitor, NOW);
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
    pruneSpringTracks();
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
    pruneSpringTracks();
}

std::string CHyprAnimationManager::styleValidInConfigVar(const std::string& config, const std::string& style) {
    if (config.starts_with("window")) {
        if (style.starts_with("slide") || style == "gnome" || style == "gnomed")
            return "";
        else if (style.starts_with("popin")) {
            if (style.find('%') != std::string::npos) {
                try {
                    const auto percstr = style.substr(style.find_last_of(' '));
                    (void)std::stoi(percstr.substr(0, percstr.length() - 1));
                } catch (std::exception& e) { return "invalid minperc"; }
            }

            return "";
        }

        return "unknown style";
    } else if (config.starts_with("workspaces") || config.starts_with("specialWorkspace")) {
        if (style == "slide" || style == "slidevert" || style == "fade" || style == "slidefade" || style == "slidefadevert")
            return "";
        else if (style.starts_with("slidefadevert ") || style.starts_with("slidefade ") || style.starts_with("slidevert ") || style.starts_with("slide ")) {
            if (style.find('%') != std::string::npos) {
                try {
                    const auto percstr = style.substr(style.find_last_of(' ') + 1);
                    (void)std::stoi(percstr.substr(0, percstr.length() - 1));
                } catch (std::exception& e) { return "invalid movePerc"; }
            }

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
            if (style.find('%') != std::string::npos) {
                try {
                    const auto percstr = style.substr(style.find_last_of(' '));
                    (void)std::stoi(percstr.substr(0, percstr.length() - 1));
                } catch (std::exception& e) { return "invalid minperc"; }
            }

            return "";
        }
        return "unknown style";
    } else {
        return "animation has no styles";
    }

    return "";
}
