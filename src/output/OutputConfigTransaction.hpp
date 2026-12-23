#pragma once

#include "../config/shared/monitor/MonitorRule.hpp"
#include "../desktop/DesktopTypes.hpp"
#include "../helpers/math/Math.hpp"
#include "../helpers/memory/Memory.hpp"
#include "../protocols/OutputManagement.hpp"

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace Monitor {
    enum class eOutputConfigSource : uint8_t {
        RULE_MANAGER,
        PREVIEW,
        WLR_OUTPUT_MANAGEMENT,
    };

    struct SOutputConfigMonitorSnapshot {
        std::string          name;
        Config::CMonitorRule activeRule;
        bool                 enabled = true;
        Vector2D             position;
    };

    struct SOutputConfigSnapshot {
        std::vector<Config::CMonitorRule>                                                                        managerRules;
        std::vector<SOutputConfigMonitorSnapshot>                                                                monitors;
        std::optional<std::unordered_map<std::string, SWlrManagerSavedOutputState>>                              wlrOverrides;
        std::vector<std::pair<WP<COutputManager>, std::unordered_map<std::string, SWlrManagerSavedOutputState>>> wlrManagerStates;
        bool                                                                                                     hasWlrSnapshot = false;
    };

    struct SOutputConfigResult {
        bool        ok = false;
        std::string error;
    };

    struct SApplyMonitorRulesResult {
        bool        ok             = true;
        std::string failedMonitor;
        size_t      refreshedCount = 0;
    };

    Config::CMonitorRule     applyWlrOutputStateToRule(Config::CMonitorRule rule, const SWlrManagerSavedOutputState& state, std::string_view monitorName = {});
    SApplyMonitorRulesResult applyResolvedMonitorRules(const std::function<Config::CMonitorRule(const PHLMONITOR&)>& ruleResolver, bool stopOnFailure = false,
                                                       bool forceApply = false);

    class COutputConfigTransaction {
      public:
        explicit COutputConfigTransaction(eOutputConfigSource source);

        void                         stageRuleSet(std::vector<Config::CMonitorRule> rules);
        void                         stageMonitorOverride(const std::string& monitorName, Config::CMonitorRule rule);
        void                         stageWlrOverrides(WP<COutputManager> manager, std::unordered_map<std::string, SWlrManagerSavedOutputState> states);

        SOutputConfigResult          validate() const;
        SOutputConfigResult          testOnly() const;
        SOutputConfigResult          commit(SOutputConfigSnapshot* outSnapshot = nullptr, bool strictTest = true);

        static SOutputConfigSnapshot captureSnapshot();
        static bool                  rollback(const SOutputConfigSnapshot& snapshot);

      private:
        Config::CMonitorRule                                                                                     resolveRuleFor(const PHLMONITOR& monitor) const;
        bool                                                                                                     isMonitorTouched(const PHLMONITOR& monitor, const Config::CMonitorRule& resolvedRule) const;

        eOutputConfigSource                                                                                      m_source;
        bool                                                                                                     m_hasStagedRuleSet = false;
        std::vector<Config::CMonitorRule>                                                                        m_stagedRuleSet;
        std::unordered_map<std::string, Config::CMonitorRule>                                                    m_monitorOverrides;
        std::vector<std::pair<WP<COutputManager>, std::unordered_map<std::string, SWlrManagerSavedOutputState>>> m_stagedWlrOverrides;
    };
}
