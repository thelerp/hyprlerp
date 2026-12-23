#pragma once

#include <vector>
#include <optional>

#include "MonitorRule.hpp"
#include "../../../desktop/DesktopTypes.hpp"
#include "../../../helpers/memory/Memory.hpp"
#include "../../../helpers/signal/Signal.hpp"
#include "../../../helpers/memory/ManagerRegistry.hpp"

namespace Event {
    class CEventBus;
}

namespace EventLoop {
    struct SEventLoopDoLaterLock;
}

namespace Config {
    class CMonitorRuleManager : public Core::Manager<Event::CEventBus> {
      public:
        CMonitorRuleManager();
        ~CMonitorRuleManager();

        void                             clear();
        void                             add(CMonitorRule&&);

        void                             scheduleReload();
        void                             cancelScheduledReload();
        bool                             reloadScheduled() const {
            return m_reloadScheduled;
        }

        void                             ensureMonitorStatus();
        void                             ensureVRR(PHLMONITOR pMonitor = nullptr);

        CMonitorRule                     get(const PHLMONITOR);
        const std::vector<CMonitorRule>& all();
        std::vector<CMonitorRule>&       allMut();

        struct {
            CSignalT<> stateReloaded;
        } m_events;

      private:
        void                                enqueueDeferredReload();

        std::vector<CMonitorRule>           m_rules;
        bool                                m_reloadScheduled = false;
        UP<EventLoop::SEventLoopDoLaterLock> m_reloadIdle;
    };

    UP<CMonitorRuleManager>& monitorRuleMgr();
};