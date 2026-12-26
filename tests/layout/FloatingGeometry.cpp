#include <desktop/view/window/WindowGeometry.hpp>
#include <layout/algorithm/Algorithm.hpp>
#include <layout/algorithm/floating/default/DefaultFloatingAlgorithm.hpp>
#include <layout/algorithm/tiled/dwindle/DwindleAlgorithm.hpp>
#include <layout/space/Space.hpp>
#include <layout/target/Target.hpp>

#include <gtest/gtest.h>

using namespace Layout;

class CGeometryTarget : public ITarget {
  public:
    static SP<CGeometryTarget> create(SP<CSpace> space) {
        auto target     = makeShared<CGeometryTarget>();
        target->m_self  = target;
        target->m_space = space;
        return target;
    }

    eTargetType type() override {
        return TARGET_TYPE_WINDOW;
    }
    PHLWINDOW window() const override {
        return nullptr;
    }
    bool floating() override {
        return m_floating;
    }
    void setFloating(bool value) override {
        m_floating = value;
    }
    std::expected<SGeometryRequested, eGeometryFailure> desiredGeometry() override {
        return std::unexpected(GEOMETRY_NO_DESIRED);
    }
    std::optional<Vector2D> minSize() override {
        return std::nullopt;
    }
    std::optional<Vector2D> maxSize() override {
        return std::nullopt;
    }
    void damageEntire() override {
        ;
    }
    void warpPositionSize() override {
        ;
    }
    void onUpdateSpace() override {
        ;
    }
    void setGhost(bool value) {
        m_ghostSpace = value;
    }
    void setSpace(SP<CSpace> space) {
        m_space = space;
    }

  private:
    bool m_floating = true;
};

class FloatingGeometry : public ::testing::Test {
  protected:
    FloatingGeometry() {
        m_space->setAlgorithmProvider(m_algorithm);
    }

    Floating::CDefaultFloatingAlgorithm& floating() {
        return dynamic_cast<Floating::CDefaultFloatingAlgorithm&>(*m_algorithm->floatingAlgo());
    }

    SP<CSpace>          m_space     = CSpace::create(nullptr);
    SP<CAlgorithm>      m_algorithm = CAlgorithm::create(makeUnique<Tiled::CDwindleAlgorithm>(), makeUnique<Floating::CDefaultFloatingAlgorithm>(), m_space);
    SP<CGeometryTarget> m_target    = CGeometryTarget::create(m_space);
};

TEST_F(FloatingGeometry, DirectClientGeometryChangesUpdateTheRestoreBox) {
    m_target->setPositionGlobal(CBox{150, 160, 600, 400});
    floating().updateTarget(m_target); // Seed the cache as newTarget does.

    // X11 configure requests and Wayland size clamping use this shared path, not setTargetGeom.
    const CBox CLIENT_BOX{170, 180, 800, 500};
    m_target->setPositionGlobal(CLIENT_BOX, TARGET_UPDATE_NO_CLIENT_CONFIGURE);

    // Simulate the explicitly suppressed geometry writes made by fullscreen/maximize handlers.
    for (const auto& FULLSCREEN_BOX : {CBox{0, 0, 1920, 1080}, CBox{20, 20, 1880, 1040}}) {
        m_target->setPositionGlobal(FULLSCREEN_BOX, TARGET_UPDATE_NO_UPDATE_RESTORE_CACHE);

        // Fullscreen exit can recalculate the existing target before restoring it.
        m_target->recalc();
        floating().recenter(m_target);
        EXPECT_EQ(m_target->position(), CLIENT_BOX);
    }
}

TEST_F(FloatingGeometry, TiledAndGhostChangesDoNotOverwriteTheRestoreBox) {
    const CBox FLOATING_BOX{150, 160, 600, 400};
    m_target->setPositionGlobal(FLOATING_BOX);

    m_target->setFloating(false);
    m_target->setPositionGlobal(CBox{10, 20, 300, 200});
    m_target->setFloating(true);
    floating().recenter(m_target);
    EXPECT_EQ(m_target->position(), FLOATING_BOX);

    m_target->setGhost(true);
    m_target->setPositionGlobal(CBox{20, 30, 400, 300});
    m_target->setGhost(false);
    floating().recenter(m_target);
    EXPECT_EQ(m_target->position(), FLOATING_BOX);
}

TEST_F(FloatingGeometry, ExplicitCacheUpdatesRemainAvailableWhenAutomaticUpdatesAreSuppressed) {
    const CBox TRANSFERRED_BOX{170, 180, 800, 500};
    m_target->setPositionGlobal(CBox{150, 160, 600, 400});
    m_target->setPositionGlobal(TRANSFERRED_BOX, TARGET_UPDATE_NO_UPDATE_RESTORE_CACHE | TARGET_UPDATE_NO_CLIENT_CONFIGURE);

    // Initialization and transfers still explicitly seed the owning algorithm's cache.
    floating().updateTarget(m_target);
    m_target->setPositionGlobal(CBox{0, 0, 1920, 1080}, TARGET_UPDATE_NO_UPDATE_RESTORE_CACHE);
    floating().recenter(m_target);
    EXPECT_EQ(m_target->position(), TRANSFERRED_BOX);
}

TEST_F(FloatingGeometry, GeometryChangesNotifyTheCurrentSpace) {
    const CBox ORIGINAL_BOX{150, 160, 600, 400};
    const CBox TRANSFERRED_BOX{170, 180, 800, 500};
    m_target->setPositionGlobal(ORIGINAL_BOX);

    const auto OTHER_SPACE     = CSpace::create(nullptr);
    const auto OTHER_ALGORITHM = CAlgorithm::create(makeUnique<Tiled::CDwindleAlgorithm>(), makeUnique<Floating::CDefaultFloatingAlgorithm>(), OTHER_SPACE);
    OTHER_SPACE->setAlgorithmProvider(OTHER_ALGORITHM);
    auto& otherFloating = dynamic_cast<Floating::CDefaultFloatingAlgorithm&>(*OTHER_ALGORITHM->floatingAlgo());

    m_target->setSpace(OTHER_SPACE);
    m_target->setPositionGlobal(TRANSFERRED_BOX);
    m_target->setPositionGlobal(CBox{20, 20, 1880, 1040}, TARGET_UPDATE_NO_UPDATE_RESTORE_CACHE);
    otherFloating.recenter(m_target);
    EXPECT_EQ(m_target->position(), TRANSFERRED_BOX);

    m_target->setSpace(m_space);
    floating().recenter(m_target);
    EXPECT_EQ(m_target->position(), ORIGINAL_BOX);
}

TEST(FloatingCommittedSize, ReconcilesCellSnappedPostConfigureCommitsAndPreservesClientIdleCentering) {
    using namespace Desktop::View::WindowGeometry;

    SFloatingCommittedSizeInput base{
        .committedSize           = {1195.0, 576.0},
        .lastCommittedSize       = {1195.0, 576.0},
        .goalSize                = {1195.0, 595.0},
        .isMapped                = true,
        .isHidden                = false,
        .isX11                   = false,
        .isFloating              = true,
        .isFullscreenOrMaximized = false,
        .isEdgeTiled             = false,
        .sizeChangePending       = false,
        .animatingIn             = false,
        .isBeingDragged          = false,
        .hasPendingResize        = false,
        .wasPendingResize        = true,
    };

    // Case 1: foot acked a 1195x595 configure and snapped down to 1195x576 rows -> reconcile flush with TOP_LEFT.
    auto d = decideFloatingCommittedSize(base);
    EXPECT_TRUE(d.shouldApply);
    EXPECT_TRUE(d.updateLastCommitted);
    EXPECT_EQ(d.anchor, eFloatingSizeAnchor::TOP_LEFT);

    // Also reconcile on initial map while opening animation is still active so foot opens flush from frame 1.
    auto opening        = base;
    opening.animatingIn = true;
    d                   = decideFloatingCommittedSize(opening);
    EXPECT_TRUE(d.shouldApply);
    EXPECT_EQ(d.anchor, eFloatingSizeAnchor::TOP_LEFT);

    // Case 2: post-drag settle when user resized via top-left corner -> anchor bottom-right.
    auto afterDrag             = base;
    afterDrag.wasPendingResize = false;
    d                          = decideFloatingCommittedSize(afterDrag, eFloatingSizeAnchor::BOTTOM_RIGHT);
    EXPECT_TRUE(d.shouldApply);
    EXPECT_EQ(d.anchor, eFloatingSizeAnchor::BOTTOM_RIGHT);

    // Case 3: truly client-initiated idle resize (e.g. Calculator/Settings mode switch) -> horizontally centered.
    auto clientIdle              = base;
    clientIdle.wasPendingResize  = false;
    clientIdle.lastCommittedSize = {400.0, 500.0};
    clientIdle.goalSize          = {400.0, 500.0};
    clientIdle.committedSize     = {680.0, 500.0};
    d                            = decideFloatingCommittedSize(clientIdle);
    EXPECT_TRUE(d.shouldApply);
    EXPECT_EQ(d.anchor, eFloatingSizeAnchor::CENTER_X_TOP);

    // Case 4: already matches goal within 1px -> no-op.
    auto matched          = base;
    matched.committedSize = {1195.0, 595.5};
    d                     = decideFloatingCommittedSize(matched);
    EXPECT_FALSE(d.shouldApply);
    EXPECT_TRUE(d.updateLastCommitted);

    // Case 5: guards (pending resize, fullscreen/maximized, edge-tiled, tiled, dragged, sizeChangePending, X11).
    {
        auto g             = base;
        g.hasPendingResize = true;
        auto r             = decideFloatingCommittedSize(g);
        EXPECT_FALSE(r.shouldApply);
        EXPECT_FALSE(r.updateLastCommitted);
    }
    for (auto mutate : {
             +[](SFloatingCommittedSizeInput& g) { g.isFullscreenOrMaximized = true; },
             +[](SFloatingCommittedSizeInput& g) { g.isEdgeTiled = true; },
             +[](SFloatingCommittedSizeInput& g) { g.isFloating = false; },
             +[](SFloatingCommittedSizeInput& g) { g.isBeingDragged = true; },
             +[](SFloatingCommittedSizeInput& g) { g.sizeChangePending = true; },
             +[](SFloatingCommittedSizeInput& g) { g.isX11 = true; },
         }) {
        auto g = base;
        mutate(g);
        EXPECT_FALSE(decideFloatingCommittedSize(g).shouldApply);
    }
}

TEST(FloatingCommittedSize, AnchoredPositionsPinRequestedEdge) {
    using namespace Desktop::View::WindowGeometry;
    const Vector2D pos{200.0, 100.0};
    const Vector2D goal{1200.0, 600.0};
    const Vector2D next{1180.0, 576.0};

    EXPECT_EQ(anchoredFloatingPosition(pos, goal, next, eFloatingSizeAnchor::TOP_LEFT), (Vector2D{200.0, 100.0}));
    EXPECT_EQ(anchoredFloatingPosition(pos, goal, next, eFloatingSizeAnchor::TOP_RIGHT), (Vector2D{220.0, 100.0}));
    EXPECT_EQ(anchoredFloatingPosition(pos, goal, next, eFloatingSizeAnchor::BOTTOM_LEFT), (Vector2D{200.0, 124.0}));
    EXPECT_EQ(anchoredFloatingPosition(pos, goal, next, eFloatingSizeAnchor::BOTTOM_RIGHT), (Vector2D{220.0, 124.0}));
    EXPECT_EQ(anchoredFloatingPosition(pos, goal, next, eFloatingSizeAnchor::CENTER_X_TOP), (Vector2D{210.0, 100.0}));
}
