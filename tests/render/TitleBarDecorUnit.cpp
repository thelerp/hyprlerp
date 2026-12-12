#include <config/values/ConfigValues.hpp>
#include <config/values/types/BoolValue.hpp>
#include <config/values/types/FloatValue.hpp>
#include <config/values/types/IntValue.hpp>
#include <render/decorations/titlebar/AppColor.hpp>
#include <render/decorations/titlebar/WindowMath.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <string_view>

using namespace TitleBarDecor;
using namespace Config::Values;

TEST(TitleBarDecorUnit, WindowMathBarAndButtons) {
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

TEST(TitleBarDecorUnit, MotifHintsAndWorkspaceModeParser) {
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

TEST(TitleBarDecorUnit, ConfigValues) {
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

TEST(TitleBarDecorUnit, AppColorSampleSpanBoundsUntrustedGeometry) {
    // Normal surface without client geometry.
    const auto normal = AppColor::computeSampleSpan({1000.0, 600.0});
    ASSERT_TRUE(normal.has_value());
    EXPECT_EQ(normal->count, 800u);
    EXPECT_DOUBLE_EQ(normal->step, 1.0);
    EXPECT_DOUBLE_EQ(normal->x0, 100.0);
    EXPECT_DOUBLE_EQ(normal->y, 2.0);

    // Normal surface with CSD shadow margin geometry.
    const auto csd = AppColor::computeSampleSpan({1000.0, 600.0}, CBox{20.0, 20.0, 960.0, 560.0});
    ASSERT_TRUE(csd.has_value());
    EXPECT_EQ(csd->count, 768u);
    EXPECT_DOUBLE_EQ(csd->step, 1.0);
    EXPECT_DOUBLE_EQ(csd->x0, 20.0 + 96.0);
    EXPECT_DOUBLE_EQ(csd->y, 22.0);

    // Untrusted xdg_surface.set_window_geometry with huge width is clamped to root surface bounds.
    const auto hugeGeom = AppColor::computeSampleSpan({1000.0, 600.0}, CBox{0.0, 0.0, 2e9, 2e9});
    ASSERT_TRUE(hugeGeom.has_value());
    EXPECT_EQ(hugeGeom->count, 800u);
    EXPECT_DOUBLE_EQ(hugeGeom->step, 1.0);

    // Disjoint client geometry yields no span.
    EXPECT_FALSE(AppColor::computeSampleSpan({1000.0, 600.0}, CBox{5000.0, 0.0, 1000.0, 500.0}).has_value());

    // Untrusted wp_viewport.set_destination with huge surface width is stride-capped.
    const auto hugeViewport = AppColor::computeSampleSpan({1e8, 600.0});
    ASSERT_TRUE(hugeViewport.has_value());
    EXPECT_EQ(hugeViewport->count, AppColor::MAX_SAMPLE_WIDTH);
    EXPECT_GT(hugeViewport->step, 1.0);
    EXPECT_TRUE(std::isfinite(hugeViewport->step));

    // Non-finite or too-small inputs are rejected cleanly.
    const double inf = std::numeric_limits<double>::infinity();
    const double nan = std::numeric_limits<double>::quiet_NaN();
    EXPECT_FALSE(AppColor::computeSampleSpan({inf, 600.0}).has_value());
    EXPECT_FALSE(AppColor::computeSampleSpan({1000.0, 600.0}, CBox{0.0, 0.0, nan, 100.0}).has_value());
    EXPECT_FALSE(AppColor::computeSampleSpan({9.0, 100.0}).has_value());
    EXPECT_FALSE(AppColor::computeSampleSpan({100.0, 2.0}).has_value());
}

TEST(TitleBarDecorUnit, AppColorDamageTouchesSampleSpan) {
    const auto span = AppColor::computeSampleSpan({1000.0, 600.0});
    ASSERT_TRUE(span.has_value());

    const CBox unitSource{0.0, 0.0, 1000.0, 600.0};

    // Damage strictly below the top sample row does not retrigger sampling.
    EXPECT_FALSE(AppColor::damageTouchesSampleSpan(*span, {0.0, 0.0}, {1000.0, 600.0}, CRegion{0.0, 40.0, 1000.0, 460.0}, CRegion{}, unitSource, 1,
                                                   WL_OUTPUT_TRANSFORM_NORMAL));

    // Damage intersecting the top sample row (y = 2) triggers sampling.
    EXPECT_TRUE(AppColor::damageTouchesSampleSpan(*span, {0.0, 0.0}, {1000.0, 600.0}, CRegion{120.0, 0.0, 40.0, 28.0}, CRegion{}, unitSource, 1,
                                                  WL_OUTPUT_TRANSFORM_NORMAL));

    // Buffer-damage-only commits at 2x buffer scale map surface band -> buffer coords accurately.
    EXPECT_TRUE(AppColor::damageTouchesSampleSpan(*span, {0.0, 0.0}, {1000.0, 600.0}, CRegion{}, CRegion{200.0, 2.0, 80.0, 8.0}, unitSource, 2,
                                                  WL_OUTPUT_TRANSFORM_NORMAL));
    EXPECT_FALSE(AppColor::damageTouchesSampleSpan(*span, {0.0, 0.0}, {1000.0, 600.0}, CRegion{}, CRegion{200.0, 80.0, 80.0, 200.0}, unitSource, 2,
                                                   WL_OUTPUT_TRANSFORM_NORMAL));

    // Subsurfaces below the top row ignore damage; overlapping subsurfaces respect top-band hit.
    EXPECT_FALSE(AppColor::damageTouchesSampleSpan(*span, {0.0, 50.0}, {800.0, 500.0}, CRegion{0.0, 0.0, 800.0, 500.0}, CRegion{}, CBox{0.0, 0.0, 800.0, 500.0}, 1,
                                                   WL_OUTPUT_TRANSFORM_NORMAL));
    EXPECT_TRUE(AppColor::damageTouchesSampleSpan(*span, {0.0, 0.0}, {800.0, 500.0}, CRegion{150.0, 1.0, 50.0, 4.0}, CRegion{}, CBox{0.0, 0.0, 800.0, 500.0}, 1,
                                                  WL_OUTPUT_TRANSFORM_NORMAL));

    // Non-normal transforms conservatively trigger sampling when the surface overlaps the span.
    EXPECT_TRUE(AppColor::damageTouchesSampleSpan(*span, {0.0, 0.0}, {1000.0, 600.0}, CRegion{0.0, 40.0, 1000.0, 460.0}, CRegion{}, unitSource, 1,
                                                  WL_OUTPUT_TRANSFORM_90));
}
