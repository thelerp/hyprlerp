#pragma once

#include "Rule.hpp"

namespace Desktop::Rule {
    class CRuleEngine {
      public:
        CRuleEngine()  = default;
        ~CRuleEngine() = default;

        void                          registerRule(SP<IRule>&& rule);
        void                          unregisterRule(const std::string& name);
        void                          unregisterRule(const SP<IRule>& rule);
        void                          updateAllRules();
        void                          cleanExecRules();
        void                          clearAllRules();
        void                          removePluginWindowEffect(uint16_t effect);
        void                          removePluginLayerEffect(uint16_t effect);
        bool                          hasWindowRuleWithProperty(eRuleProperty prop) const;
        const std::vector<SP<IRule>>& rules();

      private:
        std::vector<SP<IRule>> m_rules;
    };

    SP<CRuleEngine> ruleEngine();
}
