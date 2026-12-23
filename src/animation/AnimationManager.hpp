#pragma once

#include <hyprutils/animation/AnimationManager.hpp>
#include <hyprutils/animation/AnimatedVariable.hpp>

#include "MonotonicCurve.hpp"
#include "SpringPhysics.hpp"
#include "../defines.hpp"
#include "../helpers/AnimatedVariable.hpp"
#include "../desktop/DesktopTypes.hpp"
#include "../helpers/signal/Signal.hpp"
#include "../helpers/time/Timer.hpp"
#include "../eventLoop/EventLoopTimer.hpp"
#include "../helpers/memory/ManagerRegistry.hpp"

#include <optional>
#include <unordered_map>

namespace EventLoop {
    class CEventLoopManager;
}

namespace Animation {

    class CHyprAnimationManager : public Hyprutils::Animation::CAnimationManager, public Core::Manager<EventLoop::CEventLoopManager> {
      public:
        CHyprAnimationManager();

        void                    tick(PHLMONITOR pMonitor = nullptr);
        void                    tickAt(PHLMONITOR pMonitor, Time::steady_tp now);
        void                    frameTick(PHLMONITOR pMonitor = nullptr);
        bool                    hasActiveAnimationFor(PHLMONITOR pMonitor, bool ignoreFullscreenSuppression = false) const;
        void                    requestTick();
        virtual void            scheduleTick();
        virtual void            onTicked();
        float                   lastLeadMs() const {
            return m_lastLeadMs;
        }
        float                   presentationLeadMsFor(PHLMONITOR pMonitor) const;

        void                    addBezierWithName(std::string name, const Vector2D& p1, const Vector2D& p2);
        void                    removeAllBeziers();
        const CMonotonicCurve*  getMonotonicBezier(const std::string& name);
        std::optional<Vector2D> springVelocityFor(const Hyprutils::Animation::CBaseAnimatedVariable* var) const;

        // Reset tick state after session changes (suspend/wake, lock/unlock)
        void resetTickState();

        using SAnimationPropertyConfig = Hyprutils::Animation::SAnimationPropertyConfig;
        template <Animable VarType>
        void createAnimation(const VarType& v, PHLANIMVAR<VarType>& pav, SP<SAnimationPropertyConfig> pConfig, eAVarDamagePolicy policy) {
            constexpr const eAnimatedVarType EAVTYPE = typeToeAnimatedVarType<VarType>;
            pav                                      = makeUnique<CAnimatedVariable<VarType>>();

            pav->create2(EAVTYPE, sc<Hyprutils::Animation::CAnimationManager*>(this), pav, v);
            pav->setConfig(pConfig);
            pav->m_Context.eDamagePolicy = policy;
        }

        template <Animable VarType>
        void createAnimation(const VarType& v, PHLANIMVAR<VarType>& pav, SP<SAnimationPropertyConfig> pConfig, PHLWINDOW pWindow, eAVarDamagePolicy policy) {
            createAnimation(v, pav, pConfig, policy);
            pav->m_Context.pWindow = pWindow;
        }
        template <Animable VarType>
        void createAnimation(const VarType& v, PHLANIMVAR<VarType>& pav, SP<SAnimationPropertyConfig> pConfig, PHLWINDOW pWindow, SP<IHyprWindowDecoration> pDecoration,
                             eAVarDamagePolicy policy) {
            createAnimation(v, pav, pConfig, pWindow, policy);
            pav->m_Context.pDecoration = pDecoration;
        }
        template <Animable VarType>
        void createAnimation(const VarType& v, PHLANIMVAR<VarType>& pav, SP<SAnimationPropertyConfig> pConfig, PHLWORKSPACE pWorkspace, eAVarDamagePolicy policy) {
            createAnimation(v, pav, pConfig, policy);
            pav->m_Context.pWorkspace = pWorkspace;
        }
        template <Animable VarType>
        void createAnimation(const VarType& v, PHLANIMVAR<VarType>& pav, SP<SAnimationPropertyConfig> pConfig, PHLLS pLayer, eAVarDamagePolicy policy) {
            createAnimation(v, pav, pConfig, policy);
            pav->m_Context.pLayer = pLayer;
        }

        std::string                    styleValidInConfigVar(const std::string&, const std::string&);

        SP<EventLoop::CEventLoopTimer> m_animationTimer;

        float                          m_lastTickTimeMs;

      private:
        struct SSpringTrack {
            WP<Hyprutils::Animation::CBaseAnimatedVariable> var;
            Vector2D                                        from{0.0, 0.0};
            Vector2D                                        goal{0.0, 0.0};
            Vector2D                                        lastBegun{0.0, 0.0};
            Vector2D                                        lastValue{0.0, 0.0};
            Vector2D                                        initialVelocity{0.0, 0.0};
            Vector2D                                        currentVelocity{0.0, 0.0};
            Time::steady_tp                                 startTp{};
            Time::steady_tp                                 lastEvalTp{};
            bool                                            initialized = false;
        };

        struct SMonotonicCacheEntry {
            SP<Hyprutils::Animation::CBezierCurve> bezier;
            CMonotonicCurve                        monotonic;
        };

        template <Animable VarType>
        void                                               handleUpdate(CAnimatedVariable<VarType>& av, const WP<Hyprutils::Animation::CBaseAnimatedVariable>& weakAV, bool warp,
                                                                        const PHLMONITOR& frameMonitor, Time::steady_tp now);
        void                                               pruneSpringTracks();
        void                                               scheduleTickWithDelay(std::chrono::milliseconds delay);

        bool                                               m_tickScheduled       = false;
        bool                                               m_manualTickRequested = false;
        bool                                               m_lastTickValid       = false;
        bool                                               m_inFrameTick         = false;
        float                                              m_lastLeadMs          = 0.f;
        std::chrono::milliseconds                          m_scheduledDelay{0};
        PHLMONITORREF                                      m_lastTickMonitor;
        CTimer                                             m_lastTickTimer;
        std::unordered_map<const void*, SSpringTrack>      m_springTracks;
        std::unordered_map<std::string, SMonotonicCacheEntry> m_monotonicBeziers;
        CHyprSignalListener                                m_disconnectListener;
    };

    UP<CHyprAnimationManager>& mgr();
}
