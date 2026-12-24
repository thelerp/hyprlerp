#include <desktop/view/window/WindowFullscreenPolicy.hpp>

#include <gtest/gtest.h>

using namespace Desktop::View;
using namespace Fullscreen;

TEST(WindowFullscreenPolicy, DefaultAndEffectiveStacking) {
    CWindowFullscreenPolicy policy;

    EXPECT_TRUE(policy.allowedOverFullscreen());
    EXPECT_TRUE(policy.effectiveAllowedOverFullscreen({}));

    policy.setAllowedOverFullscreen(false);
    EXPECT_FALSE(policy.effectiveAllowedOverFullscreen({}));
    EXPECT_TRUE(policy.effectiveAllowedOverFullscreen({.isFullscreenWindow = true}));
    EXPECT_TRUE(policy.effectiveAllowedOverFullscreen({.pinned = true}));
    EXPECT_TRUE(policy.effectiveAllowedOverFullscreen({.groupedWithFullscreen = true}));
}

TEST(WindowFullscreenPolicy, SuppressionDomainsAreIndependentAndReplaceable) {
    CWindowFullscreenPolicy policy;

    policy.setRequestSuppression({.fullscreen = true, .fullscreenOutput = true});
    EXPECT_TRUE(policy.requestSuppression().fullscreen);
    EXPECT_FALSE(policy.requestSuppression().maximize);
    EXPECT_TRUE(policy.requestSuppression().fullscreenOutput);

    policy.setRequestSuppression({.maximize = true});
    EXPECT_FALSE(policy.requestSuppression().fullscreen);
    EXPECT_TRUE(policy.requestSuppression().maximize);
    EXPECT_FALSE(policy.requestSuppression().fullscreenOutput);
}

TEST(WindowFullscreenPolicy, PendingRequestsDistinguishModesAndConsume) {
    CWindowFullscreenPolicy policy;

    policy.setPendingClientRequest(FSMODE_MAXIMIZED);
    EXPECT_EQ(policy.pendingClientRequest().mode, FSMODE_MAXIMIZED);
    EXPECT_EQ(policy.pendingClientRequest().monitor, std::nullopt);

    policy.clearPendingClientMode(FSMODE_FULLSCREEN);
    EXPECT_EQ(policy.pendingClientRequest().mode, FSMODE_MAXIMIZED);

    policy.setPendingClientRequest(FSMODE_FULLSCREEN, 3);
    EXPECT_EQ(policy.pendingClientRequest().mode, FSMODE_FULLSCREEN);
    EXPECT_EQ(policy.pendingClientRequest().monitor, 3);

    const auto request = policy.consumePendingClientRequest();
    EXPECT_EQ(request.mode, FSMODE_FULLSCREEN);
    EXPECT_EQ(request.monitor, 3);
    EXPECT_EQ(policy.pendingClientRequest().mode, std::nullopt);
    EXPECT_EQ(policy.pendingClientRequest().monitor, std::nullopt);

    policy.setPendingClientRequest(FSMODE_MAXIMIZED);
    policy.clearPendingClientMode(FSMODE_MAXIMIZED);
    EXPECT_EQ(policy.pendingClientRequest().mode, std::nullopt);

    policy.setPendingClientRequest(FSMODE_MAXIMIZED);
    policy.setPendingClientRequest(FSMODE_NONE);
    EXPECT_EQ(policy.consumePendingClientRequest().mode, FSMODE_NONE);
}

TEST(WindowFullscreenPolicy, PinAndMaximizedRestorationAreIndependent) {
    CWindowFullscreenPolicy policy;

    policy.setPinFullscreened(true);
    EXPECT_TRUE(policy.pinFullscreened());
    EXPECT_FALSE(policy.restoreClientMaximized());

    policy.setRestoreClientMaximized(true);
    EXPECT_TRUE(policy.pinFullscreened());
    EXPECT_TRUE(policy.restoreClientMaximized());

    policy.setPinFullscreened(false);
    policy.setRestoreClientMaximized(false);
    EXPECT_FALSE(policy.pinFullscreened());
    EXPECT_FALSE(policy.restoreClientMaximized());
}

TEST(WindowFullscreenPolicy, TiledWindowRejectsStartupClientMaximizeUntilUserInteraction) {
    CWindowFullscreenPolicy policy;

    // Floating windows always accept client maximize unless suppressed.
    EXPECT_TRUE(policy.shouldAcceptClientMaximize(true, false));
    EXPECT_TRUE(policy.shouldAcceptClientMaximize(true, true));

    // Tiled windows reject pre-map and unprompted post-map client maximize.
    EXPECT_FALSE(policy.shouldAcceptClientMaximize(false, false));
    EXPECT_FALSE(policy.shouldAcceptClientMaximize(false, true));

    // Once the user clicks/touches the tiled window, explicit CSD maximize requests work.
    policy.markUserPointerInput();
    EXPECT_TRUE(policy.hadUserPointerInput());
    EXPECT_FALSE(policy.shouldAcceptClientMaximize(false, false));
    EXPECT_TRUE(policy.shouldAcceptClientMaximize(false, true));

    // Explicit suppress_event maximize overrides everything.
    policy.setRequestSuppression({.maximize = true});
    EXPECT_FALSE(policy.shouldAcceptClientMaximize(true, true));
    EXPECT_FALSE(policy.shouldAcceptClientMaximize(false, true));
}

TEST(WindowFullscreenPolicy, SessionRestoreFloatingAndMaximizeSkippedOnFreshLaunchInTiling) {
    EXPECT_TRUE(CWindowFullscreenPolicy::shouldRestoreSessionFloatingAndMaximize(true, false));
    EXPECT_TRUE(CWindowFullscreenPolicy::shouldRestoreSessionFloatingAndMaximize(true, true));
    EXPECT_TRUE(CWindowFullscreenPolicy::shouldRestoreSessionFloatingAndMaximize(false, true));
    EXPECT_FALSE(CWindowFullscreenPolicy::shouldRestoreSessionFloatingAndMaximize(false, false));
}
