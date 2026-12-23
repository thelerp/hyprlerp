#include <render/pass/BackdropScopePassElement.hpp>
#include <render/Context.hpp>
#include <render/pass/TexPassElement.hpp>
#include <render/pass/TransformedWindowPassElement.hpp>

#include <gtest/gtest.h>

TEST(BackdropScopePassElement, MarkersAreBalancedPassMetadata) {
    const auto                scope = makeShared<SBackdropScope>();
    CBackdropScopePassElement begin{CBackdropScopePassElement::eAction::BEGIN, scope};
    CBackdropScopePassElement end{CBackdropScopePassElement::eAction::END, scope};

    EXPECT_EQ(begin.action(), CBackdropScopePassElement::eAction::BEGIN);
    EXPECT_EQ(end.action(), CBackdropScopePassElement::eAction::END);
    EXPECT_EQ(begin.scope(), scope);
    EXPECT_EQ(end.scope(), scope);
    EXPECT_EQ(begin.type(), EK_BACKDROP_SCOPE);
    EXPECT_EQ(end.type(), EK_BACKDROP_SCOPE);
}

TEST(BackdropScopePassElement, MarkersSurviveSimplificationWithoutRequestingBlur) {
    Render::CRenderContext    ctx;
    const auto                scope = makeShared<SBackdropScope>();
    CBackdropScopePassElement marker{CBackdropScopePassElement::eAction::BEGIN, scope};

    EXPECT_TRUE(marker.undiscardable(ctx));
    EXPECT_FALSE(marker.needsLiveBlur(ctx));
    EXPECT_FALSE(marker.needsPrecomputeBlur(ctx));
    EXPECT_FALSE(marker.disableSimplification(ctx));
    EXPECT_FALSE(marker.boundingBox(ctx).has_value());
    EXPECT_TRUE(marker.opaqueRegion(ctx).empty());
}

TEST(BackdropScopePlanner, ActivatesOnlyInnermostScopeAndClipsDamage) {
    CBackdropScopePlanner planner;
    const auto            outer = makeShared<SBackdropScope>();
    const auto            inner = makeShared<SBackdropScope>();

    planner.begin(outer);
    planner.begin(inner);
    planner.addLiveBlur(CRegion{80, 80, 40, 40});
    planner.end(inner, CBox{0, 0, 100, 100});
    planner.end(outer, CBox{0, 0, 100, 100});

    EXPECT_FALSE(outer->required);
    EXPECT_TRUE(outer->damage.empty());
    EXPECT_TRUE(inner->required);
    EXPECT_EQ(inner->damage.getExtents(), CBox(80, 80, 20, 20));
    EXPECT_TRUE(planner.empty());
}

TEST(BackdropScopePlanner, UnionsLiveBlurDamageWithinScope) {
    CBackdropScopePlanner planner;
    const auto            scope = makeShared<SBackdropScope>();

    planner.begin(scope);
    planner.addLiveBlur(CRegion{10, 20, 30, 40});
    planner.addLiveBlur(CRegion{50, 60, 20, 10});
    planner.end(scope, CBox{0, 0, 100, 100});

    EXPECT_TRUE(scope->required);
    EXPECT_EQ(scope->damage.getExtents(), CBox(10, 20, 60, 50));
    EXPECT_TRUE(scope->usesDefaultBlurVariant);
    EXPECT_EQ(scope->blurVariantMask, 0U);
}

TEST(BackdropScopePlanner, TracksOnlyActiveBlurVariantsInScope) {
    CBackdropScopePlanner planner;
    const auto            scope = makeShared<SBackdropScope>();

    planner.begin(scope);
    planner.addLiveBlur(CRegion{10, 10, 40, 40}, Render::eBlurType::BLUR_LIQUID);
    planner.end(scope, CBox{0, 0, 100, 100});

    EXPECT_TRUE(scope->required);
    EXPECT_FALSE(scope->usesDefaultBlurVariant);
    EXPECT_EQ(scope->blurVariantMask, 1U << sc<uint32_t>(Render::eBlurType::BLUR_LIQUID));

    // Re-beginning the scope resets variant tracking cleanly.
    planner.begin(scope);
    planner.addLiveBlur(CRegion{10, 10, 40, 40}, Render::eBlurType::BLUR_FROST);
    planner.addLiveBlur(CRegion{20, 20, 30, 30}, std::nullopt);
    planner.end(scope, CBox{0, 0, 100, 100});

    EXPECT_TRUE(scope->required);
    EXPECT_TRUE(scope->usesDefaultBlurVariant);
    EXPECT_EQ(scope->blurVariantMask, 1U << sc<uint32_t>(Render::eBlurType::BLUR_FROST));
}

TEST(BackdropScopePlanner, TransformedWindowReportsNestedLiveBlur) {
    Render::CRenderContext ctx;
    auto                   nestedPass = makeUnique<Render::CRenderPass>();
    nestedPass->add(makeUnique<CTexPassElement>(CTexPassElement::SRenderData{
        .blur                  = true,
        .blockBlurOptimization = true,
    }));

    CTransformedWindowPassElement transformed{CTransformedWindowPassElement::SData{.pass = std::move(nestedPass)}};
    EXPECT_TRUE(transformed.needsLiveBlur(ctx));
}

TEST(BackdropScopePlanner, TransformedWindowReportsNestedPrecomputedBlur) {
    Render::CRenderContext ctx;
    auto                   nestedPass = makeUnique<Render::CRenderPass>();
    nestedPass->add(makeUnique<CTexPassElement>(CTexPassElement::SRenderData{
        .blur             = true,
        .liveBlurOverride = false,
    }));

    CTransformedWindowPassElement transformed{CTransformedWindowPassElement::SData{.pass = std::move(nestedPass)}};
    EXPECT_TRUE(transformed.needsPrecomputeBlur(ctx));
}

TEST(BackdropScopePlanner, TransformedWindowPreservesLiveBlurMode) {
    Render::CRenderContext        ctx;
    CTransformedWindowPassElement transformed{CTransformedWindowPassElement::SData{
        .blur         = true,
        .blurUsesLive = true,
    }};

    EXPECT_TRUE(transformed.needsLiveBlur(ctx));
    EXPECT_FALSE(transformed.needsPrecomputeBlur(ctx));
}

TEST(BackdropScopePlanner, TransformedWindowPreservesPrecomputedBlurMode) {
    Render::CRenderContext        ctx;
    CTransformedWindowPassElement transformed{CTransformedWindowPassElement::SData{
        .blur         = true,
        .blurUsesLive = false,
    }};

    EXPECT_FALSE(transformed.needsLiveBlur(ctx));
    EXPECT_TRUE(transformed.needsPrecomputeBlur(ctx));
}

TEST(BackdropScopePlanner, TransformedWindowSimplificationScopedToRenderModif) {
    Render::CRenderContext        ctx;
    CTransformedWindowPassElement transformed{CTransformedWindowPassElement::SData{}};

    EXPECT_FALSE(transformed.disableSimplification(ctx));

    ctx.m_data.renderModif.enabled = true;
    EXPECT_FALSE(transformed.disableSimplification(ctx));

    ctx.m_data.renderModif.modifs.emplace_back(Render::SRenderModifData::RMOD_TYPE_SCALE, 0.5F);
    EXPECT_TRUE(transformed.disableSimplification(ctx));
}
