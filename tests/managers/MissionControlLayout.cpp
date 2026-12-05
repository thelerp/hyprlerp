#include <gtest/gtest.h>
#include <managers/overview/MissionControlLayout.hpp>

using Hyprutils::Math::CBox;
using Overview::computeExposeLayout;
using Overview::lerpBox;
using Overview::SExposeInput;

namespace {
    void expectNonOverlappingAndInside(const std::vector<CBox>& rects, const CBox& area, double gap) {
        for (size_t i = 0; i < rects.size(); ++i) {
            EXPECT_GT(rects[i].w, 0.0);
            EXPECT_GT(rects[i].h, 0.0);
            EXPECT_GE(rects[i].x, area.x - 1.5);
            EXPECT_GE(rects[i].y, area.y - 1.5);
            EXPECT_LE(rects[i].x + rects[i].w, area.x + area.w + 1.5);
            EXPECT_LE(rects[i].y + rects[i].h, area.y + area.h + 1.5);

            for (size_t j = i + 1; j < rects.size(); ++j) {
                const bool separated = (rects[i].x + rects[i].w + gap - 2.0 <= rects[j].x) || (rects[j].x + rects[j].w + gap - 2.0 <= rects[i].x) ||
                    (rects[i].y + rects[i].h + gap - 2.0 <= rects[j].y) || (rects[j].y + rects[j].h + gap - 2.0 <= rects[i].y);
                EXPECT_TRUE(separated) << "Overlap between rect " << i << " and " << j;
            }
        }
    }
}

TEST(MissionControlLayout, EmptyAndInvalidArea) {
    const CBox area{48, 162, 1824, 814};
    EXPECT_TRUE(computeExposeLayout({}, area).empty());
    EXPECT_TRUE(computeExposeLayout({{800, 600}}, CBox{0, 0, 0, 0}).empty());
}

TEST(MissionControlLayout, SingleWindowPreservesAspectAndCenters) {
    const CBox              area{48, 162, 1824, 814};
    const std::vector<CBox> rects = computeExposeLayout({{1600, 900}}, area, 26.0, 0.90);
    ASSERT_EQ(rects.size(), 1U);

    expectNonOverlappingAndInside(rects, area, 26.0);
    const double aspect = rects[0].w / rects[0].h;
    EXPECT_NEAR(aspect, 1600.0 / 900.0, 0.02);
    EXPECT_LE(rects[0].w, 1600.0 * 0.90 + 1.0);
    EXPECT_NEAR(rects[0].x + rects[0].w * 0.5, area.x + area.w * 0.5, 2.0);
    EXPECT_NEAR(rects[0].y + rects[0].h * 0.5, area.y + area.h * 0.5, 2.0);
}

TEST(MissionControlLayout, MixedAspectWindowsPackCleanlyWithoutOverlap) {
    const CBox                area{48, 162, 1824, 814};
    std::vector<SExposeInput> items = {
        {1920, 1080},
        {600, 900},
        {1200, 800},
        {1400, 400},
        {900, 700},
        {800, 800},
        {1100, 650},
    };

    const auto rects = computeExposeLayout(items, area, 24.0, 0.90);
    ASSERT_EQ(rects.size(), items.size());
    expectNonOverlappingAndInside(rects, area, 24.0);

    for (size_t i = 0; i < items.size(); ++i) {
        const double expectedAspect = items[i].width / items[i].height;
        const double actualAspect   = rects[i].w / rects[i].h;
        EXPECT_NEAR(actualAspect, expectedAspect, 0.03);
    }
}

TEST(MissionControlLayout, LerpBoxEndpointsAndMidpoint) {
    const CBox a{100, 200, 800, 600};
    const CBox b{500, 300, 400, 300};
    const CBox mid = lerpBox(a, b, 0.5);
    EXPECT_DOUBLE_EQ(mid.x, 300.0);
    EXPECT_DOUBLE_EQ(mid.y, 250.0);
    EXPECT_DOUBLE_EQ(mid.w, 600.0);
    EXPECT_DOUBLE_EQ(mid.h, 450.0);
}

TEST(MissionControlLayout, OneThroughTwelveWindowsNeverOverlap) {
    const CBox area{48, 162, 1824, 814};
    for (size_t count = 1; count <= 12; ++count) {
        std::vector<SExposeInput> items;
        items.reserve(count);
        for (size_t i = 0; i < count; ++i) {
            const double w = 600.0 + static_cast<double>((i * 211) % 1000);
            const double h = 420.0 + static_cast<double>((i * 157) % 600);
            items.push_back({w, h});
        }
        const auto rects = computeExposeLayout(items, area, 24.0, 0.90);
        ASSERT_EQ(rects.size(), count);
        expectNonOverlappingAndInside(rects, area, 24.0);
    }
}
