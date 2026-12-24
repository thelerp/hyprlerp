#include <render/gl/SelfFramedProbe.hpp>

#include <gtest/gtest.h>

using namespace Render::GL::SelfFramedProbe;

namespace {
    std::vector<uint8_t> makeStrip(int total, int leadMargin, int trailMargin, uint8_t marginAlpha = 0, uint8_t contentAlpha = 255) {
        std::vector<uint8_t> v(total, marginAlpha);
        for (int i = leadMargin; i < total - trailMargin; ++i)
            v[i] = contentAlpha;
        return v;
    }
}

TEST(RenderSelfFramedProbe, measuresSymmetricRectangularInsetPastShadowTail) {
    // 400x300 surface with 40px transparent/shadow margin on all 4 sides (like Flutter VirtualWindowFrame).
    auto h1 = makeStrip(400, 40, 40, 0, 255);
    auto h2 = makeStrip(400, 40, 40, 0, 255);
    auto v1 = makeStrip(300, 40, 40, 0, 255);
    auto v2 = makeStrip(300, 40, 40, 0, 255);

    // Add a soft shadow gradient right outside the solid card (alpha < CONTENT_EDGE_MIN_ALPHA).
    for (int i = 28; i < 40; ++i) {
        const uint8_t shadowA = static_cast<uint8_t>((i - 28) * 6);
        h1[i]                 = shadowA;
        h2[i]                 = shadowA;
        h1[399 - i]           = shadowA;
        h2[399 - i]           = shadowA;
        v1[i]                 = shadowA;
        v2[i]                 = shadowA;
        v1[299 - i]           = shadowA;
        v2[299 - i]           = shadowA;
    }

    const SScanStrips strips{
        .topEdgeMaxAlpha    = 6,
        .bottomEdgeMaxAlpha = 10,
        .leftEdgeMaxAlpha   = 4,
        .rightEdgeMaxAlpha  = 8,
        .hScan1             = std::move(h1),
        .hScan2             = std::move(h2),
        .vScan1             = std::move(v1),
        .vScan2             = std::move(v2),
    };

    const auto res = analyzeStrips(strips);
    EXPECT_EQ(res.verdict, eSelfFramedVerdict::RECT_INSET);
    EXPECT_DOUBLE_EQ(res.insetsPx.left, 40.0);
    EXPECT_DOUBLE_EQ(res.insetsPx.right, 40.0);
    EXPECT_DOUBLE_EQ(res.insetsPx.top, 40.0);
    EXPECT_DOUBLE_EQ(res.insetsPx.bottom, 40.0);
}

TEST(RenderSelfFramedProbe, measuresAsymmetricTopMarginLikeHiddenGtkHeaderBar) {
    // 1000x700 surface with 20px left/right/bottom margins and 64px top margin.
    const SScanStrips strips{
        .topEdgeMaxAlpha    = 0,
        .bottomEdgeMaxAlpha = 0,
        .leftEdgeMaxAlpha   = 0,
        .rightEdgeMaxAlpha  = 0,
        .hScan1             = makeStrip(1000, 20, 20),
        .hScan2             = makeStrip(1000, 20, 20),
        .vScan1             = makeStrip(700, 64, 20),
        .vScan2             = makeStrip(700, 64, 20),
    };

    const auto res = analyzeStrips(strips);
    EXPECT_EQ(res.verdict, eSelfFramedVerdict::RECT_INSET);
    EXPECT_DOUBLE_EQ(res.insetsPx.left, 20.0);
    EXPECT_DOUBLE_EQ(res.insetsPx.right, 20.0);
    EXPECT_DOUBLE_EQ(res.insetsPx.top, 64.0);
    EXPECT_DOUBLE_EQ(res.insetsPx.bottom, 20.0);
}

TEST(RenderSelfFramedProbe, nonRectangularShapeFallsBackToShapedInsteadOfCropping) {
    // Trapezoid / diamond / irregular silhouette where y=H/3 and y=2H/3 have different horizontal widths.
    const SScanStrips strips{
        .topEdgeMaxAlpha    = 0,
        .bottomEdgeMaxAlpha = 0,
        .leftEdgeMaxAlpha   = 0,
        .rightEdgeMaxAlpha  = 0,
        .hScan1             = makeStrip(400, 30, 30),
        .hScan2             = makeStrip(400, 75, 75),
        .vScan1             = makeStrip(300, 30, 30),
        .vScan2             = makeStrip(300, 30, 30),
    };

    const auto res = analyzeStrips(strips);
    EXPECT_EQ(res.verdict, eSelfFramedVerdict::SHAPED);
}

TEST(RenderSelfFramedProbe, classifiesEdgeToEdgeOpaqueWindowNormally) {
    const SScanStrips strips{
        .topEdgeMaxAlpha    = 255,
        .bottomEdgeMaxAlpha = 255,
        .leftEdgeMaxAlpha   = 255,
        .rightEdgeMaxAlpha  = 255,
        .hScan1             = makeStrip(400, 0, 0),
        .hScan2             = makeStrip(400, 0, 0),
        .vScan1             = makeStrip(300, 0, 0),
        .vScan2             = makeStrip(300, 0, 0),
    };
    EXPECT_EQ(analyzeStrips(strips).verdict, eSelfFramedVerdict::EDGE_TO_EDGE);
}

TEST(RenderSelfFramedProbe, classifiesTranslucentGlassWindowAsEdgeToEdge) {
    const SScanStrips strips{
        .topEdgeMaxAlpha    = 140,
        .bottomEdgeMaxAlpha = 140,
        .leftEdgeMaxAlpha   = 140,
        .rightEdgeMaxAlpha  = 255,
        .hScan1             = makeStrip(400, 0, 0, 0, 140),
        .hScan2             = makeStrip(400, 0, 0, 0, 255),
        .vScan1             = makeStrip(300, 0, 0, 0, 140),
        .vScan2             = makeStrip(300, 0, 0, 0, 255),
    };
    EXPECT_EQ(analyzeStrips(strips).verdict, eSelfFramedVerdict::EDGE_TO_EDGE);
}

TEST(RenderSelfFramedProbe, blankInitialFrameIsInconclusive) {
    const SScanStrips strips{
        .topEdgeMaxAlpha    = 0,
        .bottomEdgeMaxAlpha = 0,
        .leftEdgeMaxAlpha   = 0,
        .rightEdgeMaxAlpha  = 0,
        .hScan1             = std::vector<uint8_t>(400, 0),
        .hScan2             = std::vector<uint8_t>(400, 0),
        .vScan1             = std::vector<uint8_t>(300, 0),
        .vScan2             = std::vector<uint8_t>(300, 0),
    };
    EXPECT_EQ(analyzeStrips(strips).verdict, eSelfFramedVerdict::INCONCLUSIVE);
}

TEST(RenderSelfFramedProbe, shapedVerdictRequiresFloatingAndConfirmation) {
    // Transient single-frame SHAPED verdicts must not immediately strip borders/corners.
    EXPECT_FALSE(shouldApplyShapedVerdict(true, 0));
    EXPECT_FALSE(shouldApplyShapedVerdict(true, 1));
    EXPECT_TRUE(shouldApplyShapedVerdict(true, 2));

    // Tiled windows occupy rectangular slots and never suppress compositor frame as shaped CSD.
    EXPECT_FALSE(shouldApplyShapedVerdict(false, 1));
    EXPECT_FALSE(shouldApplyShapedVerdict(false, 2));
}
