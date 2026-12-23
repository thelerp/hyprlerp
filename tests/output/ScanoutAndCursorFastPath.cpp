#include <output/Monitor.hpp>
#include <protocols/SinglePixel.hpp>
#include <render/Renderer.hpp>

#include <aquamarine/output/Output.hpp>
#include <drm_fourcc.h>
#include <gtest/gtest.h>
#include <limits>
#include <vector>

namespace {
    constexpr uint32_t U32_MAX = std::numeric_limits<uint32_t>::max();
    constexpr uint32_t U32_MID = 0x80000000u;
}

TEST(SinglePixelBuffer, IdentifiesBlackOpaqueAndTransparent) {
    const CSinglePixelBuffer blackOpaque{0u, 0u, 0u, U32_MAX};
    EXPECT_TRUE(blackOpaque.isBlackOpaque());
    EXPECT_FALSE(blackOpaque.isTransparent());
    EXPECT_TRUE(blackOpaque.m_opaque);
    EXPECT_FLOAT_EQ(blackOpaque.color().r, 0.F);
    EXPECT_FLOAT_EQ(blackOpaque.color().g, 0.F);
    EXPECT_FLOAT_EQ(blackOpaque.color().b, 0.F);
    EXPECT_FLOAT_EQ(blackOpaque.color().a, 1.F);

    const CSinglePixelBuffer clearBlack{0u, 0u, 0u, 0u};
    EXPECT_FALSE(clearBlack.isBlackOpaque());
    EXPECT_TRUE(clearBlack.isTransparent());
    EXPECT_FALSE(clearBlack.m_opaque);
    EXPECT_FLOAT_EQ(clearBlack.color().a, 0.F);

    const CSinglePixelBuffer clearWithRgb{U32_MAX, U32_MID, 1u, 0u};
    EXPECT_FALSE(clearWithRgb.isBlackOpaque());
    EXPECT_TRUE(clearWithRgb.isTransparent());
    EXPECT_FALSE(clearWithRgb.m_opaque);

    const CSinglePixelBuffer nonBlackOpaque{1u, 0u, 0u, U32_MAX};
    EXPECT_FALSE(nonBlackOpaque.isBlackOpaque());
    EXPECT_FALSE(nonBlackOpaque.isTransparent());
    EXPECT_TRUE(nonBlackOpaque.m_opaque);

    const CSinglePixelBuffer whiteOpaque{U32_MAX, U32_MAX, U32_MAX, U32_MAX};
    EXPECT_FALSE(whiteOpaque.isBlackOpaque());
    EXPECT_FALSE(whiteOpaque.isTransparent());
    EXPECT_TRUE(whiteOpaque.m_opaque);
    EXPECT_FLOAT_EQ(whiteOpaque.color().r, 1.F);
    EXPECT_FLOAT_EQ(whiteOpaque.color().g, 1.F);
    EXPECT_FLOAT_EQ(whiteOpaque.color().b, 1.F);
    EXPECT_FLOAT_EQ(whiteOpaque.color().a, 1.F);

    const CSinglePixelBuffer nearlyOpaqueBlack{0u, 0u, 0u, U32_MAX - 1u};
    EXPECT_FALSE(nearlyOpaqueBlack.isBlackOpaque());
    EXPECT_FALSE(nearlyOpaqueBlack.isTransparent());
    EXPECT_FALSE(nearlyOpaqueBlack.m_opaque);

    const CSinglePixelBuffer translucentBlue{0u, 0u, U32_MAX, U32_MID};
    EXPECT_FALSE(translucentBlue.isBlackOpaque());
    EXPECT_FALSE(translucentBlue.isTransparent());
    EXPECT_FALSE(translucentBlue.m_opaque);
    EXPECT_NEAR(translucentBlue.color().a, 0.5F, 1e-4F);
    EXPECT_FLOAT_EQ(translucentBlue.color().b, 1.F);
}

TEST(ScanoutFormatPrecheck, MatchesFormatAndModifierOrImplicitFallback) {
    const std::vector<Aquamarine::SDRMFormat> formats = {
        {
            .drmFormat = DRM_FORMAT_XRGB8888,
            .modifiers = {DRM_FORMAT_MOD_LINEAR, I915_FORMAT_MOD_X_TILED},
        },
        {
            .drmFormat = DRM_FORMAT_NV12,
            .modifiers = {I915_FORMAT_MOD_Y_TILED},
        },
    };

    EXPECT_TRUE(Monitor::isScanoutFormatModifierSupported(formats, DRM_FORMAT_XRGB8888, DRM_FORMAT_MOD_LINEAR));
    EXPECT_TRUE(Monitor::isScanoutFormatModifierSupported(formats, DRM_FORMAT_XRGB8888, I915_FORMAT_MOD_X_TILED));
    EXPECT_TRUE(Monitor::isScanoutFormatModifierSupported(formats, DRM_FORMAT_XRGB8888, DRM_FORMAT_MOD_INVALID));

    EXPECT_FALSE(Monitor::isScanoutFormatModifierSupported(formats, DRM_FORMAT_XRGB8888, I915_FORMAT_MOD_Y_TILED));
    EXPECT_FALSE(Monitor::isScanoutFormatModifierSupported(formats, DRM_FORMAT_ARGB8888, DRM_FORMAT_MOD_LINEAR));
    EXPECT_FALSE(Monitor::isScanoutFormatModifierSupported(formats, DRM_FORMAT_ARGB8888, DRM_FORMAT_MOD_INVALID));

    EXPECT_TRUE(Monitor::isScanoutFormatModifierSupported(formats, DRM_FORMAT_NV12, I915_FORMAT_MOD_Y_TILED));
    EXPECT_TRUE(Monitor::isScanoutFormatModifierSupported(formats, DRM_FORMAT_NV12, DRM_FORMAT_MOD_INVALID));
    EXPECT_FALSE(Monitor::isScanoutFormatModifierSupported(formats, DRM_FORMAT_NV12, DRM_FORMAT_MOD_LINEAR));

    const std::vector<Aquamarine::SDRMFormat> emptyFormats;
    EXPECT_FALSE(Monitor::isScanoutFormatModifierSupported(emptyFormats, DRM_FORMAT_XRGB8888, DRM_FORMAT_MOD_LINEAR));
    EXPECT_FALSE(Monitor::isScanoutFormatModifierSupported(emptyFormats, DRM_FORMAT_XRGB8888, DRM_FORMAT_MOD_INVALID));
}

TEST(CursorAndDamageLessFastPath, CursorOnlyEligibility) {
    using Props = Aquamarine::COutputState::eOutputStateProperties;

    Render::SCursorOnlyCommitInput base;
    base.committedProperties = Props::AQ_OUTPUT_STATE_CURSOR_POS;
    EXPECT_TRUE(Render::canUseCursorOnlyFastPath(base));
    EXPECT_FALSE(Render::canUseDamageLessFastPath(base));

    {
        auto shapeOnly                = base;
        shapeOnly.committedProperties = Props::AQ_OUTPUT_STATE_CURSOR_SHAPE;
        EXPECT_TRUE(Render::canUseCursorOnlyFastPath(shapeOnly));
    }

    {
        auto both                = base;
        both.committedProperties = Props::AQ_OUTPUT_STATE_CURSOR_POS | Props::AQ_OUTPUT_STATE_CURSOR_SHAPE;
        EXPECT_TRUE(Render::canUseCursorOnlyFastPath(both));
    }

    {
        auto withBuffer                = base;
        withBuffer.committedProperties = Props::AQ_OUTPUT_STATE_CURSOR_POS | Props::AQ_OUTPUT_STATE_BUFFER;
        EXPECT_FALSE(Render::canUseCursorOnlyFastPath(withBuffer));
    }

    {
        auto withMode                = base;
        withMode.committedProperties = Props::AQ_OUTPUT_STATE_CURSOR_POS | Props::AQ_OUTPUT_STATE_MODE;
        EXPECT_FALSE(Render::canUseCursorOnlyFastPath(withMode));
    }

    {
        auto withNoProps                = base;
        withNoProps.committedProperties = 0;
        EXPECT_FALSE(Render::canUseCursorOnlyFastPath(withNoProps));
    }

    {
        auto damaged      = base;
        damaged.hasDamage = true;
        EXPECT_FALSE(Render::canUseCursorOnlyFastPath(damaged));
    }

    {
        auto swCursor                 = base;
        swCursor.softwareCursorLocked = true;
        EXPECT_FALSE(Render::canUseCursorOnlyFastPath(swCursor));
    }

    {
        auto tearing       = base;
        tearing.shouldTear = true;
        EXPECT_FALSE(Render::canUseCursorOnlyFastPath(tearing));
    }

    {
        auto ds                = base;
        ds.directScanoutActive = true;
        EXPECT_FALSE(Render::canUseCursorOnlyFastPath(ds));
    }

    {
        auto captured           = base;
        captured.outputCaptured = true;
        EXPECT_FALSE(Render::canUseCursorOnlyFastPath(captured));
    }

    {
        auto nonDrm       = base;
        nonDrm.drmBackend = false;
        EXPECT_FALSE(Render::canUseCursorOnlyFastPath(nonDrm));
    }

    {
        auto noBuf            = base;
        noBuf.hasOutputBuffer = false;
        EXPECT_FALSE(Render::canUseCursorOnlyFastPath(noBuf));
    }

    {
        auto staged   = base;
        staged.commit = false;
        EXPECT_FALSE(Render::canUseCursorOnlyFastPath(staged));
    }
}

TEST(CursorAndDamageLessFastPath, DamageLessEligibility) {
    using Props = Aquamarine::COutputState::eOutputStateProperties;

    Render::SCursorOnlyCommitInput idle;
    idle.committedProperties = 0;
    EXPECT_TRUE(Render::canUseDamageLessFastPath(idle));
    EXPECT_FALSE(Render::canUseCursorOnlyFastPath(idle));

    // Damage-less fast path is valid on non-DRM backends and when software cursor is locked without damage.
    {
        auto waylandSw                 = idle;
        waylandSw.drmBackend           = false;
        waylandSw.softwareCursorLocked = true;
        EXPECT_TRUE(Render::canUseDamageLessFastPath(waylandSw));
    }

    {
        auto withCursor                = idle;
        withCursor.committedProperties = Props::AQ_OUTPUT_STATE_CURSOR_POS;
        EXPECT_FALSE(Render::canUseDamageLessFastPath(withCursor));
    }

    {
        auto damaged      = idle;
        damaged.hasDamage = true;
        EXPECT_FALSE(Render::canUseDamageLessFastPath(damaged));
    }

    {
        auto forceFull            = idle;
        forceFull.forceFullFrames = 1;
        EXPECT_FALSE(Render::canUseDamageLessFastPath(forceFull));
    }

    {
        auto animated               = idle;
        animated.hasActiveAnimation = true;
        EXPECT_FALSE(Render::canUseDamageLessFastPath(animated));
    }

    {
        auto mirrored      = idle;
        mirrored.isMirror  = true;
        EXPECT_FALSE(Render::canUseDamageLessFastPath(mirrored));
    }
}
