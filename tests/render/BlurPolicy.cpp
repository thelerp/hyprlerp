#include <render/BlurPolicy.hpp>
#include <render/types.hpp>

#include <gtest/gtest.h>

using namespace Render;

TEST(BlurPolicy, ResolvesVariantAndStrengthConsistently) {
    EXPECT_EQ(BlurPolicy::resolveVariant(std::nullopt, false), std::nullopt);
    EXPECT_EQ(BlurPolicy::resolveVariant(std::nullopt, true), eBlurType::BLUR_LIQUID);
    EXPECT_EQ(BlurPolicy::resolveVariant(eBlurType::BLUR_FROST, true), eBlurType::BLUR_FROST);

    EXPECT_FLOAT_EQ(BlurPolicy::resolveStrength(0.8F, false, 0.5F, 1.0F), 0.4F);
    EXPECT_FLOAT_EQ(BlurPolicy::resolveStrength(0.8F, true, 0.5F, 1.0F), 0.8F);
    EXPECT_FLOAT_EQ(BlurPolicy::resolveStrength(1.0F, false, 0.0F, 1.5F), 1.0F);
}

TEST(BlurPolicy, LiveBlurPredicateAndInputPadMatchVariant) {
    EXPECT_FALSE(BlurPolicy::requiresLiveBlur(false, false, false, 0.0F, std::nullopt, 1.0F));
    EXPECT_TRUE(BlurPolicy::requiresLiveBlur(true, false, false, 0.0F, std::nullopt, 1.0F));
    EXPECT_TRUE(BlurPolicy::requiresLiveBlur(false, true, false, 0.0F, std::nullopt, 1.0F));
    EXPECT_TRUE(BlurPolicy::requiresLiveBlur(false, false, true, 0.0F, std::nullopt, 1.0F));
    EXPECT_TRUE(BlurPolicy::requiresLiveBlur(false, false, false, 0.25F, std::nullopt, 1.0F));
    EXPECT_TRUE(BlurPolicy::requiresLiveBlur(false, false, false, 0.0F, eBlurType::BLUR_FROST, 1.0F));
    EXPECT_TRUE(BlurPolicy::requiresLiveBlur(false, false, false, 0.0F, std::nullopt, 0.5F));

    EXPECT_FLOAT_EQ(BlurPolicy::inputRoiPad(false), BlurPolicy::INPUT_ROI_PAD_DEFAULT);
    EXPECT_FLOAT_EQ(BlurPolicy::inputRoiPad(true), BlurPolicy::INPUT_ROI_PAD_LIQUID);
    EXPECT_LT(BlurPolicy::inputRoiPad(true), BlurPolicy::inputRoiPad(false));
}

TEST(BlurPolicy, MapBlurShapesScalesAndClipsDeterministically) {
    const std::vector<SBlurShape> src = {
        {.box = {10.0, 20.0, 100.0, 50.0}, .radius = Math::SCornerRadii{8.F}, .roundingPower = 2.F, .alpha = 1.F},
        {.box = {0.0, 0.0, 0.2, 0.2}, .radius = Math::SCornerRadii{0.F}, .roundingPower = 2.F, .alpha = 1.F},
    };
    const CBox              srcBox{0.0, 0.0, 200.0, 100.0};
    const CBox              dstBox{100.0, 50.0, 400.0, 200.0};
    std::vector<SBlurShape> out;
    CRegion                 reg = BlurPolicy::mapBlurShapes(src, srcBox, dstBox, dstBox, nullptr, &out);

    ASSERT_EQ(out.size(), 1U);
    EXPECT_DOUBLE_EQ(out[0].box.x, 120.0);
    EXPECT_DOUBLE_EQ(out[0].box.y, 90.0);
    EXPECT_DOUBLE_EQ(out[0].box.width, 200.0);
    EXPECT_DOUBLE_EQ(out[0].box.height, 100.0);
    EXPECT_FLOAT_EQ(out[0].radius.topLeft, 16.F);

    const CBox ext = reg.getExtents();
    EXPECT_DOUBLE_EQ(ext.x, 118.0);
    EXPECT_DOUBLE_EQ(ext.y, 88.0);
    EXPECT_DOUBLE_EQ(ext.width, 204.0);
    EXPECT_DOUBLE_EQ(ext.height, 104.0);
}
