#pragma once

#include "layerRule/LayerRuleEffectContainer.hpp"
#include "windowRule/WindowRuleEffectContainer.hpp"

#include <string>

namespace Desktop::Rule {
    class CWindowRuleApplicator;
    class CLayerRuleApplicator;

    namespace BlurEffects {
        void        registerWindowEffects(CWindowRuleEffectContainer& container);
        void        registerLayerEffects(CLayerRuleEffectContainer& container);

        std::string windowBlurVariant(const CWindowRuleApplicator* applicator);
        float       windowBlurMask(const CWindowRuleApplicator* applicator);

        bool        layerLiquid(const CLayerRuleApplicator* applicator);
        float       layerBlurMask(const CLayerRuleApplicator* applicator);
        std::string layerBlurVariant(const CLayerRuleApplicator* applicator);
        bool        layerBlurInputRegion(const CLayerRuleApplicator* applicator);
    }
}
