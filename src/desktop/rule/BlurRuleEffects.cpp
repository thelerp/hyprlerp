#include "BlurRuleEffects.hpp"

#include "layerRule/LayerRuleApplicator.hpp"
#include "windowRule/WindowRuleApplicator.hpp"
#include "../../config/values/types/BoolValue.hpp"
#include "../../config/values/types/FloatValue.hpp"
#include "../../config/values/types/StringValue.hpp"

using namespace Config::Values;

namespace Desktop::Rule::BlurEffects {
    namespace {
        CWindowRuleEffectContainer::storageType g_winBlurVariant = 0;
        CWindowRuleEffectContainer::storageType g_winBlurMask    = 0;

        CLayerRuleEffectContainer::storageType  g_layerLiquid          = 0;
        CLayerRuleEffectContainer::storageType  g_layerBlurMask        = 0;
        CLayerRuleEffectContainer::storageType  g_layerBlurVariant     = 0;
        CLayerRuleEffectContainer::storageType  g_layerBlurInputRegion = 0;

        template <typename TApplicator, typename TKey>
        SP<Config::Lua::ILuaConfigValue> findProp(const TApplicator* applicator, TKey id) {
            if (!applicator || id == 0)
                return nullptr;

            const auto it = applicator->m_otherProps.props.find(id);
            if (it == applicator->m_otherProps.props.end() || !it->second)
                return nullptr;

            return it->second->value.parsed;
        }
    }

    void registerWindowEffects(CWindowRuleEffectContainer& container) {
        g_winBlurVariant = container.registerEffect("blur_variant", makeShared<CStringValue>("blur_variant", "", Config::STRING{}));
        g_winBlurMask    = container.registerEffect("blur_mask", makeShared<CFloatValue>("blur_mask", "", 0.F, SFloatValueOptions{.min = 0.F, .max = 1.F}));
    }

    void registerLayerEffects(CLayerRuleEffectContainer& container) {
        g_layerLiquid          = container.registerEffect("liquid", makeShared<CBoolValue>("liquid", "", false));
        g_layerBlurMask        = container.registerEffect("blur_mask", makeShared<CFloatValue>("blur_mask", "", 0.F, SFloatValueOptions{.min = 0.F, .max = 1.F}));
        g_layerBlurVariant     = container.registerEffect("blur_variant", makeShared<CStringValue>("blur_variant", "", Config::STRING{}));
        g_layerBlurInputRegion = container.registerEffect("blur_input_region", makeShared<CBoolValue>("blur_input_region", "", false));
    }

    std::string windowBlurVariant(const CWindowRuleApplicator* applicator) {
        const auto val = findProp(applicator, g_winBlurVariant);
        return val ? val->asString() : std::string{};
    }

    float windowBlurMask(const CWindowRuleApplicator* applicator) {
        const auto val = findProp(applicator, g_winBlurMask);
        return val ? val->asFloat() : 0.F;
    }

    bool layerLiquid(const CLayerRuleApplicator* applicator) {
        const auto val = findProp(applicator, g_layerLiquid);
        return val && val->asInt() != 0;
    }

    float layerBlurMask(const CLayerRuleApplicator* applicator) {
        const auto val = findProp(applicator, g_layerBlurMask);
        return val ? val->asFloat() : 0.F;
    }

    std::string layerBlurVariant(const CLayerRuleApplicator* applicator) {
        const auto val = findProp(applicator, g_layerBlurVariant);
        return val ? val->asString() : std::string{};
    }

    bool layerBlurInputRegion(const CLayerRuleApplicator* applicator) {
        const auto val = findProp(applicator, g_layerBlurInputRegion);
        return val && val->asInt() != 0;
    }
}
