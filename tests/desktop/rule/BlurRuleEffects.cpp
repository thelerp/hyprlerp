#include <gtest/gtest.h>

#define private public
#include <desktop/rule/layerRule/LayerRuleApplicator.hpp>
#include <desktop/rule/windowRule/WindowRuleApplicator.hpp>
#undef private

#include <Compositor.hpp>
#include <config/ConfigManager.hpp>
#include <config/ConfigValue.hpp>
#include <config/lua/ConfigManager.hpp>
#include <config/lua/types/LuaConfigBool.hpp>
#include <config/lua/types/LuaConfigFloat.hpp>
#include <config/lua/types/LuaConfigString.hpp>
#include <config/shared/inotify/ConfigWatcher.hpp>
#include <desktop/rule/BlurRuleEffects.hpp>
#include <desktop/rule/layerRule/LayerRule.hpp>
#include <desktop/rule/windowRule/WindowRule.hpp>

using namespace Desktop::Rule;

TEST(BlurRuleEffects, RegistersWindowAndLayerEffectsDynamically) {
    auto winEffects = windowEffects();
    auto layerFx    = layerEffects();

    const auto winVar  = winEffects->get("blur_variant");
    const auto winMask = winEffects->get("blur_mask");
    ASSERT_TRUE(winVar.has_value());
    ASSERT_TRUE(winMask.has_value());
    EXPECT_TRUE(winEffects->isEffectDynamic(*winVar));
    EXPECT_TRUE(winEffects->isEffectDynamic(*winMask));
    EXPECT_NE(winEffects->getLuaValue(*winVar), nullptr);
    EXPECT_NE(winEffects->getLuaValue(*winMask), nullptr);

    const auto layLiq  = layerFx->get("liquid");
    const auto layMask = layerFx->get("blur_mask");
    const auto layVar  = layerFx->get("blur_variant");
    const auto layIn   = layerFx->get("blur_input_region");
    ASSERT_TRUE(layLiq.has_value());
    ASSERT_TRUE(layMask.has_value());
    ASSERT_TRUE(layVar.has_value());
    ASSERT_TRUE(layIn.has_value());
    EXPECT_TRUE(layerFx->isEffectDynamic(*layLiq));
    EXPECT_TRUE(layerFx->isEffectDynamic(*layMask));
    EXPECT_TRUE(layerFx->isEffectDynamic(*layVar));
    EXPECT_TRUE(layerFx->isEffectDynamic(*layIn));
    EXPECT_NE(layerFx->getLuaValue(*layLiq), nullptr);
    EXPECT_NE(layerFx->getLuaValue(*layMask), nullptr);
    EXPECT_NE(layerFx->getLuaValue(*layVar), nullptr);
    EXPECT_NE(layerFx->getLuaValue(*layIn), nullptr);
}

TEST(BlurRuleEffects, ReadsTypedValuesFromApplicators) {
    auto prevCompositor = std::move(g_pCompositor);
    g_pCompositor       = makeUnique<CCompositor>(true);
    auto prevWatcher    = std::move(Config::watcher());
    auto prevMgr        = std::move(Config::mgr());
    Config::watcher()   = makeUnique<Config::CConfigWatcher>();
    Config::mgr()       = makeUnique<Config::Lua::CConfigManager>();
    CConfigValueBase::flushCaches();

    {
        CWindowRuleApplicator winApp(nullptr);
        EXPECT_EQ(BlurEffects::windowBlurVariant(&winApp), "");
        EXPECT_FLOAT_EQ(BlurEffects::windowBlurMask(&winApp), 0.F);

        auto winRule = makeShared<CWindowRule>("lerp-win");
        ASSERT_TRUE(winRule->addEffect(*windowEffects()->get("blur_variant"),
                                       STypedRuleValue{
                                           .type   = windowEffects()->getLuaValue(*windowEffects()->get("blur_variant")),
                                           .parsed = makeShared<Config::Lua::CLuaConfigString>("liquid"),
                                       })
                        .has_value());
        ASSERT_TRUE(winRule->addEffect(*windowEffects()->get("blur_mask"),
                                       STypedRuleValue{
                                           .type   = windowEffects()->getLuaValue(*windowEffects()->get("blur_mask")),
                                           .parsed = makeShared<Config::Lua::CLuaConfigFloat>(0.75F, 0.F, 1.F),
                                       })
                        .has_value());
        winApp.applyDynamicRule(winRule);
        EXPECT_EQ(BlurEffects::windowBlurVariant(&winApp), "liquid");
        EXPECT_FLOAT_EQ(BlurEffects::windowBlurMask(&winApp), 0.75F);

        CLayerRuleApplicator layApp(nullptr);
        EXPECT_FALSE(BlurEffects::layerLiquid(&layApp));
        EXPECT_FLOAT_EQ(BlurEffects::layerBlurMask(&layApp), 0.F);
        EXPECT_EQ(BlurEffects::layerBlurVariant(&layApp), "");
        EXPECT_FALSE(BlurEffects::layerBlurInputRegion(&layApp));

        auto layRule = makeShared<CLayerRule>("lerp-layer");
        ASSERT_TRUE(layRule->addEffect(*layerEffects()->get("liquid"),
                                       STypedRuleValue{
                                           .type   = layerEffects()->getLuaValue(*layerEffects()->get("liquid")),
                                           .parsed = makeShared<Config::Lua::CLuaConfigBool>(true),
                                       })
                        .has_value());
        ASSERT_TRUE(layRule->addEffect(*layerEffects()->get("blur_mask"),
                                       STypedRuleValue{
                                           .type   = layerEffects()->getLuaValue(*layerEffects()->get("blur_mask")),
                                           .parsed = makeShared<Config::Lua::CLuaConfigFloat>(0.4F, 0.F, 1.F),
                                       })
                        .has_value());
        ASSERT_TRUE(layRule->addEffect(*layerEffects()->get("blur_variant"),
                                       STypedRuleValue{
                                           .type   = layerEffects()->getLuaValue(*layerEffects()->get("blur_variant")),
                                           .parsed = makeShared<Config::Lua::CLuaConfigString>("acrylic"),
                                       })
                        .has_value());
        ASSERT_TRUE(layRule->addEffect(*layerEffects()->get("blur_input_region"),
                                       STypedRuleValue{
                                           .type   = layerEffects()->getLuaValue(*layerEffects()->get("blur_input_region")),
                                           .parsed = makeShared<Config::Lua::CLuaConfigBool>(true),
                                       })
                        .has_value());
        layApp.applyDynamicRule(layRule);
        EXPECT_TRUE(BlurEffects::layerLiquid(&layApp));
        EXPECT_FLOAT_EQ(BlurEffects::layerBlurMask(&layApp), 0.4F);
        EXPECT_EQ(BlurEffects::layerBlurVariant(&layApp), "acrylic");
        EXPECT_TRUE(BlurEffects::layerBlurInputRegion(&layApp));
    }

    Config::mgr()     = std::move(prevMgr);
    Config::watcher() = std::move(prevWatcher);
    g_pCompositor     = std::move(prevCompositor);
    CConfigValueBase::flushCaches();
}
