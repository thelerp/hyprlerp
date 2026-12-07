#include <config/values/ConfigValues.hpp>
#include <config/values/types/BoolValue.hpp>
#include <config/values/types/FloatValue.hpp>
#include <config/values/types/IntValue.hpp>
#include <render/decorations/lerp/LerpWindowMath.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <string_view>

using namespace LerpDecor;
using namespace Config::Values;

TEST(LerpDecorUnit, WindowMathBarAndButtons) {
    const WindowMath::Rect win{100, 200, 800, 600};

    const auto aboveHalf = WindowMath::barBox(win, true, 28.0, 0.5);
    EXPECT_DOUBLE_EQ(aboveHalf.x, 100.0);
    EXPECT_DOUBLE_EQ(aboveHalf.y, 186.0);
    EXPECT_DOUBLE_EQ(aboveHalf.w, 800.0);
    EXPECT_DOUBLE_EQ(aboveHalf.h, 14.0);

    const auto overlay = WindowMath::barBox(win, false, 28.0, 0.0);
    EXPECT_DOUBLE_EQ(overlay.x, 100.0);
    EXPECT_DOUBLE_EQ(overlay.y, 200.0);
    EXPECT_DOUBLE_EQ(overlay.h, 28.0);

    const WindowMath::BarMetrics leftMetrics{28.0, 12.0, 8.0, 12.0, false};
    EXPECT_DOUBLE_EQ(WindowMath::buttonBox(overlay, leftMetrics, 0).x, 112.0);
    EXPECT_DOUBLE_EQ(WindowMath::buttonBox(overlay, leftMetrics, 1).x, 132.0);
    EXPECT_DOUBLE_EQ(WindowMath::buttonBox(overlay, leftMetrics, 2).x, 152.0);

    const WindowMath::BarMetrics rightMetrics{28.0, 12.0, 8.0, 12.0, true};
    // Right layout order: minimize (1), zoom (2), close (0)
    const double closeX = WindowMath::buttonBox(overlay, rightMetrics, 0).x;
    const double minX   = WindowMath::buttonBox(overlay, rightMetrics, 1).x;
    const double zoomX  = WindowMath::buttonBox(overlay, rightMetrics, 2).x;
    EXPECT_LT(minX, zoomX);
    EXPECT_LT(zoomX, closeX);
    EXPECT_DOUBLE_EQ(closeX + 12.0, 900.0 - 12.0);
}

TEST(LerpDecorUnit, MotifHintsAndWorkspaceModeParser) {
    EXPECT_TRUE(WindowMath::motifWantsTitleBar(0, 0));
    EXPECT_FALSE(WindowMath::motifWantsTitleBar(1u << 1, 0));
    EXPECT_TRUE(WindowMath::motifWantsTitleBar(1u << 1, 1u << 0));
    EXPECT_TRUE(WindowMath::motifWantsTitleBar(1u << 1, 1u << 3));
    EXPECT_FALSE(WindowMath::motifWantsTitleBar(1u << 1, 1u << 1));

    const auto parsed = WindowMath::parseWorkspaceMode(R"(1 "2")");
    ASSERT_TRUE(parsed.has_value());
    EXPECT_TRUE(parsed->floating);
    EXPECT_EQ(parsed->workspace, "2");
    EXPECT_FALSE(WindowMath::parseWorkspaceMode("invalid").has_value());
}

TEST(LerpDecorUnit, ConfigValues) {
    const auto findVal = [](std::string_view name) {
        const auto it = std::ranges::find_if(CONFIG_VALUES, [&](const auto& v) { return std::string_view{v->name()} == name; });
        return it == CONFIG_VALUES.end() ? nullptr : *it;
    };

    const auto enabled = dynamicPointerCast<CBoolValue>(findVal("decoration:lerp_titlebars:enabled"));
    ASSERT_TRUE(enabled);
    EXPECT_FALSE(enabled->defaultVal());

    const auto height = dynamicPointerCast<CIntValue>(findVal("decoration:lerp_titlebars:height"));
    ASSERT_TRUE(height);
    EXPECT_EQ(height->defaultVal(), 28);

    const auto glyphScale = dynamicPointerCast<CFloatValue>(findVal("decoration:lerp_titlebars:glyph_scale"));
    ASSERT_TRUE(glyphScale);
    EXPECT_FLOAT_EQ(glyphScale->defaultVal(), 0.65F);
}
