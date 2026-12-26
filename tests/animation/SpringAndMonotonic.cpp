#include <includes.hpp>
#include <gtest/gtest.h>

#include <animation/AnimationManager.hpp>
#include <animation/MonotonicCurve.hpp>
#include <animation/SpringPhysics.hpp>
#include <config/shared/animation/AnimationTree.hpp>
#include <helpers/AnimatedVariable.hpp>
#include <state/workspace/LifecyclePolicy.hpp>

#include <hyprutils/animation/BezierCurve.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <string>
#include <vector>

using namespace Animation;
using namespace Animation::SpringPhysics;
using namespace State::Workspace;

namespace {
    class CSimpleLifecycleContext final : public IPolicyContext {
      public:
        std::vector<SMonitorSnapshot> monitors() const override {
            return m_monitors;
        }
        std::vector<SWorkspaceSnapshot> workspaces() const override {
            return m_workspaces;
        }
        std::optional<SWorkspaceIdentity> configuredDefaultWorkspace(std::string_view) const override {
            return std::nullopt;
        }
        std::vector<SDefaultWorkspaceCandidate> defaultWorkspaceCandidates(std::string_view) const override {
            return m_candidates;
        }
        void createWorkspace(const SWorkspaceIdentity& identity, std::string_view monitorAddress) override {
            m_workspaces.push_back({identity, std::string{monitorAddress}});
        }
        void moveWorkspace(const SWorkspaceIdentity& identity, std::string_view monitorAddress, bool) override {
            for (auto& ws : m_workspaces) {
                if (ws.identity == identity)
                    ws.monitorAddress = std::string{monitorAddress};
            }
        }
        void activateWorkspace(const SWorkspaceIdentity& identity, std::string_view monitorAddress) override {
            for (auto& mon : m_monitors) {
                if (mon.address == monitorAddress)
                    mon.activeWorkspace = identity;
            }
        }

        std::vector<SMonitorSnapshot>           m_monitors;
        std::vector<SWorkspaceSnapshot>         m_workspaces;
        std::vector<SDefaultWorkspaceCandidate> m_candidates;
    };
}

TEST(SpringPhysicsUnit, ConvergesAcrossAllThreeDampingRegimesWithAccurateVelocity) {
    const std::array<SSpringParams, 3> CASES = {
        SSpringParams::fromDampingRatio(200.0, 0.5, 1.0), // underdamped
        SSpringParams::fromDampingRatio(200.0, 1.0, 1.0), // critically damped
        SSpringParams::fromDampingRatio(200.0, 1.8, 1.0), // overdamped
    };

    constexpr double X0 = -300.0;
    constexpr double V0 = 0.0;

    for (size_t idx = 0; idx < CASES.size(); ++idx) {
        const auto& params = CASES[idx];

        // Exact initial state at t = 0
        const auto s0 = solveSpringPhysics(X0, V0, 0.0, params);
        EXPECT_DOUBLE_EQ(s0.displacement, X0);
        EXPECT_DOUBLE_EQ(s0.velocity, V0);

        // Verify analytical velocity matches central finite difference
        constexpr double T     = 0.08;
        constexpr double H     = 1e-6;
        const auto       sMid  = solveSpringPhysics(X0, V0, T, params);
        const auto       sPrev = solveSpringPhysics(X0, V0, T - H, params);
        const auto       sNext = solveSpringPhysics(X0, V0, T + H, params);
        const double     numV  = (sNext.displacement - sPrev.displacement) / (2.0 * H);
        EXPECT_NEAR(sMid.velocity, numV, 1e-3);

        // Check overshoot characteristic by regime
        bool sawPositive = false;
        for (int ms = 1; ms <= 1500; ms += 5) {
            const auto sample = solveSpringPhysics(X0, V0, ms / 1000.0, params);
            ASSERT_TRUE(std::isfinite(sample.displacement));
            ASSERT_TRUE(std::isfinite(sample.velocity));
            if (sample.displacement > 1e-3)
                sawPositive = true;
        }
        if (idx == 0)
            EXPECT_TRUE(sawPositive);
        else
            EXPECT_FALSE(sawPositive);

        // Long-time convergence without overflow/NaN
        const auto sLong = solveSpringPhysics(X0, V0, 1000.0, params);
        EXPECT_TRUE(std::isfinite(sLong.displacement));
        EXPECT_TRUE(std::isfinite(sLong.velocity));
        EXPECT_NEAR(sLong.displacement, 0.0, 1e-6);
        EXPECT_NEAR(sLong.velocity, 0.0, 1e-6);
    }
}

TEST(SpringPhysicsUnit, EnergyBoundDecaysMonotonicallyAndSettlesEarly) {
    const std::array<SSpringParams, 3> CASES = {
        SSpringParams::fromDampingRatio(250.0, 0.6, 1.0),
        SSpringParams::fromDampingRatio(250.0, 1.0, 1.0),
        SSpringParams::fromDampingRatio(250.0, 1.6, 1.0),
    };

    for (const auto& params : CASES) {
        double prevBound     = springDisplacementBound(-500.0, 0.0, params);
        double firstSettleT  = -1.0;
        double boundAtSettle = 0.0;

        for (int ms = 4; ms <= 3000; ms += 4) {
            const double t      = ms / 1000.0;
            const auto   sample = solveSpringPhysics(-500.0, 0.0, t, params);
            const double bound  = springDisplacementBound(sample.displacement, sample.velocity, params);

            EXPECT_LE(bound, prevBound + 1e-9);
            EXPECT_GE(bound + 1e-9, std::abs(sample.displacement));
            prevBound = bound;

            if (firstSettleT < 0.0 && isSpringTailSettled(sample.displacement, sample.velocity, params, 0.5)) {
                firstSettleT  = t;
                boundAtSettle = bound;
            }
        }

        ASSERT_GT(firstSettleT, 0.0);
        EXPECT_LT(boundAtSettle, 0.5);

        // After settling, future displacement can never exceed epsilon.
        for (int ms = 1; ms <= 500; ms += 5) {
            const auto future = solveSpringPhysics(-500.0, 0.0, firstSettleT + ms / 1000.0, params);
            EXPECT_LT(std::abs(future.displacement), 0.5);
        }
    }
}

TEST(SpringPhysicsUnit, PreservesC1ContinuityAcross1DAnd2DRetargets) {
    const auto params = SSpringParams::fromDampingRatio(240.0, 0.78, 1.0);

    // Split a single 1D trajectory into two legs and verify exact C1 handoff.
    const auto leg1     = solveSpringPhysics(-400.0, 0.0, 0.12, params);
    const auto leg2     = solveSpringPhysics(leg1.displacement, leg1.velocity, 0.08, params);
    const auto combined = solveSpringPhysics(-400.0, 0.0, 0.20, params);
    EXPECT_NEAR(leg2.displacement, combined.displacement, 1e-9);
    EXPECT_NEAR(leg2.velocity, combined.velocity, 1e-9);

    // Drive a real CHyprAnimationManager with a 2D spring variable across 90-degree and 180-degree retargets.
    CHyprAnimationManager              animMgr;
    Config::CAnimationTreeController   tree;
    Hyprutils::Animation::SSpringCurve springCfg;
    springCfg.stiffness = 240.f;
    springCfg.damping   = static_cast<float>(2.0 * 0.78 * std::sqrt(240.0));
    springCfg.mass      = 1.f;
    animMgr.addSpringWithName("unit", springCfg);
    tree.setConfigForNode("windowsMove", true, 5.f, "spring:unit");

    PHLANIMVAR<Vector2D> pos;
    animMgr.createAnimation(Vector2D{0.0, 0.0}, pos, tree.getAnimationPropertyConfig("windowsMove"), AVARDAMAGE_NONE);

    const auto T0 = std::chrono::steady_clock::now();
    *pos          = Vector2D{400.0, 0.0};
    animMgr.tickAt(nullptr, T0);
    animMgr.tickAt(nullptr, T0 + std::chrono::milliseconds(64));

    const Vector2D MID_POS = pos->value();
    const auto     MID_VEL = animMgr.springVelocityFor(pos.get());
    ASSERT_TRUE(MID_VEL.has_value());
    EXPECT_GT(MID_POS.x, 10.0);
    EXPECT_GT(MID_VEL->x, 500.0);
    EXPECT_DOUBLE_EQ(MID_VEL->y, 0.0);

    // 90-degree turn: target changes to (400, 400). X momentum must remain positive while Y starts accelerating.
    *pos = Vector2D{400.0, 400.0};
    animMgr.tickAt(nullptr, T0 + std::chrono::milliseconds(80));
    animMgr.tickAt(nullptr, T0 + std::chrono::milliseconds(96));

    const auto TURN_VEL = animMgr.springVelocityFor(pos.get());
    ASSERT_TRUE(TURN_VEL.has_value());
    EXPECT_GT(pos->value().x, MID_POS.x);
    EXPECT_GT(TURN_VEL->x, 0.0);
    EXPECT_GT(pos->value().y, 0.0);
    EXPECT_GT(TURN_VEL->y, 0.0);

    // 180-degree reversal with a tiny remaining delta must stay bounded and smooth without velocity blowup.
    const Vector2D BEFORE_REV = pos->value();
    *pos                      = Vector2D{BEFORE_REV.x - 0.01, BEFORE_REV.y - 400.0};
    animMgr.tickAt(nullptr, T0 + std::chrono::milliseconds(112));
    animMgr.tickAt(nullptr, T0 + std::chrono::milliseconds(128));

    const auto REV_VEL = animMgr.springVelocityFor(pos.get());
    ASSERT_TRUE(REV_VEL.has_value());
    EXPECT_TRUE(std::isfinite(REV_VEL->x));
    EXPECT_TRUE(std::isfinite(REV_VEL->y));
    EXPECT_LT(std::abs(REV_VEL->x), 50000.0);
    EXPECT_LT(std::abs(REV_VEL->y), 50000.0);

    // Advance until settled via early quantized tail snap.
    for (int step = 1; step <= 200 && pos->isBeingAnimated(); ++step)
        animMgr.tickAt(nullptr, T0 + std::chrono::milliseconds(128 + step * 16));

    EXPECT_FALSE(pos->isBeingAnimated());
    EXPECT_EQ(pos->value(), pos->goal());

    // Scalar float alpha spring also settles cleanly once remaining energy drops below 0.5 / 255.0.
    PHLANIMVAR<float> alpha;
    animMgr.createAnimation(0.f, alpha, tree.getAnimationPropertyConfig("windowsMove"), AVARDAMAGE_NONE);
    *alpha = 1.f;
    animMgr.tickAt(nullptr, T0);
    for (int step = 1; step <= 200 && alpha->isBeingAnimated(); ++step)
        animMgr.tickAt(nullptr, T0 + std::chrono::milliseconds(step * 16));

    EXPECT_FALSE(alpha->isBeingAnimated());
    EXPECT_FLOAT_EQ(alpha->value(), 1.f);
}

TEST(MonotonicCurveUnit, DirectFastPathAndOvershootProjection) {
    // Already monotonic curve takes direct fast path.
    auto easeOut = makeShared<Hyprutils::Animation::CBezierCurve>();
    easeOut->setup({Vector2D{0.25, 0.1}, Vector2D{0.25, 1.0}});
    CMonotonicCurve directCurve(easeOut);
    EXPECT_TRUE(directCurve.isDirect());
    EXPECT_DOUBLE_EQ(directCurve.value(0.0), 0.0);
    EXPECT_DOUBLE_EQ(directCurve.value(1.0), 1.0);
    EXPECT_NEAR(directCurve.value(0.5), static_cast<double>(easeOut->getYForPoint(0.5f)), 1e-6);

    // Overshooting Bezier (0.05, 0.9, 0.1, 1.05) is projected monotonically onto [0, 1].
    auto overshoot = makeShared<Hyprutils::Animation::CBezierCurve>();
    overshoot->setup({Vector2D{0.05, 0.9}, Vector2D{0.1, 1.05}});
    CMonotonicCurve projected(overshoot);
    EXPECT_FALSE(projected.isDirect());
    EXPECT_DOUBLE_EQ(projected.value(0.0), 0.0);
    EXPECT_DOUBLE_EQ(projected.value(1.0), 1.0);

    double prev = 0.0;
    for (int i = 1; i <= 1000; ++i) {
        const double t = static_cast<double>(i) / 1000.0;
        const double v = projected.value(t);
        ASSERT_GE(v, 0.0);
        ASSERT_LE(v, 1.0);
        ASSERT_GE(v + 1e-12, prev);
        prev = v;
    }

    // Underdamped spring curve projected monotonically onto [0, 1].
    const auto      underdampedParams = SSpringParams::fromDampingRatio(180.0, 0.5, 1.0);
    CMonotonicCurve springMono([&underdampedParams](double t) {
        const auto s = solveSpringPhysics(-1.0, 0.0, t * 1.5, underdampedParams);
        return 1.0 + s.displacement;
    });
    EXPECT_FALSE(springMono.isDirect());
    EXPECT_DOUBLE_EQ(springMono.value(0.0), 0.0);
    EXPECT_DOUBLE_EQ(springMono.value(1.0), 1.0);
    double prevSpring = 0.0;
    for (int i = 1; i <= 500; ++i) {
        const double v = springMono.value(static_cast<double>(i) / 500.0);
        ASSERT_GE(v, 0.0);
        ASSERT_LE(v, 1.0);
        ASSERT_GE(v + 1e-12, prevSpring);
        prevSpring = v;
    }

    // Manager caching builds and invalidates monotonic curves across reloads.
    CHyprAnimationManager animMgr;
    animMgr.addBezierWithName("snappy", Vector2D{0.05, 0.9}, Vector2D{0.1, 1.05});
    const auto* cached = animMgr.getMonotonicBezier("snappy");
    ASSERT_NE(cached, nullptr);
    EXPECT_FALSE(cached->isDirect());
    EXPECT_DOUBLE_EQ(cached->value(0.0), 0.0);
    EXPECT_DOUBLE_EQ(cached->value(1.0), 1.0);

    animMgr.addBezierWithName("snappy", Vector2D{0.0, 0.0}, Vector2D{1.0, 1.0});
    const auto* replaced = animMgr.getMonotonicBezier("snappy");
    ASSERT_NE(replaced, nullptr);
    EXPECT_TRUE(replaced->isDirect());

    animMgr.removeAllBeziers();
    EXPECT_EQ(animMgr.getMonotonicBezier("snappy"), nullptr);

    // Verify explicit workspace style validation for slidefade variants.
    EXPECT_EQ(animMgr.styleValidInConfigVar("workspaces", "slidefade"), "");
    EXPECT_EQ(animMgr.styleValidInConfigVar("workspaces", "slidefadevert"), "");
    EXPECT_EQ(animMgr.styleValidInConfigVar("workspaces", "slidefade 20%"), "");
    EXPECT_EQ(animMgr.styleValidInConfigVar("specialWorkspace", "slidefadevert 15%"), "");
    EXPECT_NE(animMgr.styleValidInConfigVar("workspaces", "slidebogus"), "");
}

TEST(LifecyclePolicyUnit, UserMutationClearsReturnMonitorBinding) {
    CMonitorLifecyclePolicy  policy;
    CSimpleLifecycleContext  context;

    const SWorkspaceIdentity WS_EXT{::Workspace::SWorkspaceNumberedID{2}, "2", ::Workspace::eWorkspaceType::NORMAL};
    const SWorkspaceIdentity WS_INT{::Workspace::SWorkspaceNumberedID{1}, "1", ::Workspace::eWorkspaceType::NORMAL};
    const SWorkspaceIdentity WS_NEW{::Workspace::SWorkspaceNumberedID{3}, "3", ::Workspace::eWorkspaceType::NORMAL};

    context.m_monitors = {
        SMonitorSnapshot{.address = "eDP-1", .activeWorkspace = WS_INT, .fallback = false},
        SMonitorSnapshot{.address = "DP-1", .activeWorkspace = WS_EXT, .fallback = false},
    };
    context.m_workspaces = {
        SWorkspaceSnapshot{.identity = WS_INT, .monitorAddress = "eDP-1"},
        SWorkspaceSnapshot{.identity = WS_EXT, .monitorAddress = "DP-1"},
    };
    context.m_candidates = {
        SDefaultWorkspaceCandidate{.identity = WS_NEW, .boundMonitorAddress = std::nullopt},
    };

    // Disconnect external monitor: WS_EXT moves to eDP-1 and remembers DP-1 as its return monitor.
    policy.monitorDisconnected(context.m_monitors[1], context);
    EXPECT_EQ(policy.returnMonitorAddress(WS_EXT), "DP-1");
    EXPECT_EQ(context.m_workspaces[1].monitorAddress, "eDP-1");

    // User actively works on WS_EXT on the laptop display, clearing its return-monitor binding.
    policy.onWorkspaceUserMutated(WS_EXT);
    EXPECT_FALSE(policy.returnMonitorAddress(WS_EXT).has_value());

    // Reconnecting DP-1 must not yank WS_EXT away from eDP-1.
    context.m_monitors.pop_back();
    context.m_monitors.push_back(SMonitorSnapshot{.address = "DP-1", .activeWorkspace = std::nullopt, .fallback = false});
    policy.monitorConnected(context.m_monitors.back(), context);

    EXPECT_EQ(context.m_workspaces[1].monitorAddress, "eDP-1");
}
