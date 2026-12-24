#include <includes.hpp>
#include <gtest/gtest.h>

#define private public
#include <desktop/view/window/Window.hpp>
#undef private
#include "../helpers/TestMocks.hpp"

#include <Compositor.hpp>
#include <animation/AnimationManager.hpp>
#include <config/ConfigValue.hpp>
#include <config/lua/ConfigManager.hpp>
#include <config/shared/animation/AnimationTree.hpp>
#include <config/shared/inotify/ConfigWatcher.hpp>
#include <config/shared/workspace/WorkspaceRuleManager.hpp>
#include <desktop/history/WindowHistoryTracker.hpp>
#include <desktop/state/FocusState.hpp>
#include <desktop/state/GlobalWindowController.hpp>
#include <desktop/state/WindowState.hpp>
#include <desktop/view/window/WindowBackend.hpp>
#include <event/EventBus.hpp>
#include <layout/LayoutManager.hpp>
#include <layout/algorithm/Algorithm.hpp>
#include <layout/algorithm/FloatingAlgorithm.hpp>
#include <layout/algorithm/TiledAlgorithm.hpp>
#include <layout/space/Space.hpp>
#include <layout/supplementary/WorkspaceAlgoMatcher.hpp>
#include <layout/target/WindowTarget.hpp>
#include <eventLoop/EventLoopManager.hpp>
#include <ipc/s2/S2.hpp>
#include <protocols/PresentationTime.hpp>
#include <protocols/XDGShell.hpp>
#include <protocols/core/Compositor.hpp>
#include <render/ElementRenderer.hpp>
#include <render/Renderer.hpp>
#include <render/decorations/DecorationPositioner.hpp>
#include <workspace/RegularWorkspace.hpp>

using namespace Desktop::View;
using namespace Hyprutils::OS;
using namespace Layout;
using namespace Render;

namespace {
    using CStubWindowBackend = TestMocks::CStubWindowBackend;

    class CMockTiledAlgorithm : public ITiledAlgorithm {
      public:
        void newTarget(SP<ITarget> target) override {
            m_newCalls.emplace_back(target);
            m_targets.emplace_back(target);
        }
        void movedTarget(SP<ITarget> target, std::optional<Vector2D>) override {
            m_movedCalls.emplace_back(target);
            m_targets.emplace_back(target);
        }
        void removeTarget(SP<ITarget> target) override {
            m_removeCalls.emplace_back(target);
            std::erase(m_targets, target);
        }
        void resizeTarget(const Vector2D&, SP<ITarget>, eRectCorner) override {}
        void recalculate(eRecalculateReason) override {}
        void swapTargets(SP<ITarget>, SP<ITarget>) override {
            ++m_swapCount;
        }
        void        moveTargetInDirection(SP<ITarget>, Math::eDirection, bool) override {}
        SP<ITarget> getNextCandidate(SP<ITarget>) override {
            return m_nextCandidate.lock();
        }

        std::vector<WP<ITarget>> m_targets;
        std::vector<WP<ITarget>> m_newCalls;
        std::vector<WP<ITarget>> m_movedCalls;
        std::vector<WP<ITarget>> m_removeCalls;
        WP<ITarget>              m_nextCandidate;
        size_t                   m_swapCount = 0;
    };

    class CMockFloatingAlgorithm : public IFloatingAlgorithm {
      public:
        void newTarget(SP<ITarget> target) override {
            m_newCalls.emplace_back(target);
        }
        void movedTarget(SP<ITarget> target, std::optional<Vector2D>) override {
            m_movedCalls.emplace_back(target);
        }
        void removeTarget(SP<ITarget> target) override {
            m_removeCalls.emplace_back(target);
        }
        void                     resizeTarget(const Vector2D&, SP<ITarget>, eRectCorner) override {}
        void                     swapTargets(SP<ITarget>, SP<ITarget>) override {}
        void                     moveTargetInDirection(SP<ITarget>, Math::eDirection, bool) override {}
        void                     moveTarget(const Vector2D&, SP<ITarget>) override {}
        void                     setTargetGeom(const CBox&, SP<ITarget>) override {}

        std::vector<WP<ITarget>> m_newCalls;
        std::vector<WP<ITarget>> m_movedCalls;
        std::vector<WP<ITarget>> m_removeCalls;
    };

    using CNullRenderer = TestMocks::CNullRenderer;

    class CAlgorithmMinimizeTest : public ::testing::Test {
      protected:
        void SetUp() override {
            m_display.reset(wl_display_create());
            ASSERT_TRUE(m_display);

            m_previousCompositor     = std::move(Core::compositor());
            m_previousEventLoop      = std::move(EventLoop::mgr());
            m_previousSocket2        = std::move(IPC::Socket2::sock());
            m_previousRenderer       = std::move(Render::renderer());
            m_previousDecoPositioner = std::move(Render::decorationPositioner());
            m_previousWindows        = std::move(Desktop::windowState());
            m_previousEventBus       = std::move(Event::bus());
            m_previousWatcher        = std::move(Config::watcher());
            m_previousConfig         = std::move(Config::mgr());
            m_previousAnimations     = std::move(Animation::mgr());
            m_previousTree           = std::move(Config::animationTree());
            m_previousWorkspaceRules = std::move(Config::workspaceRuleMgr());
            m_previousLayout         = std::move(Layout::mgr());
            m_previousPresentation   = std::move(PROTO::presentation);
            m_previousCoreCompositor = std::move(PROTO::compositor);
            m_previousXdgShell       = std::move(PROTO::xdgShell);
            m_installedGlobals       = true;

            Event::bus()                           = makeUnique<Event::CEventBus>();
            Desktop::windowState()                 = makeUnique<Desktop::CWindowState>();
            Core::compositor()                     = makeUnique<Core::CCompositor>(true);
            Core::compositor()->m_wlDisplay        = m_display.get();
            Core::compositor()->m_wlEventLoop      = wl_display_get_event_loop(m_display.get());
            Core::compositor()->m_drm.fd           = -1;
            Core::compositor()->m_drmRenderNode.fd = -1;
            Core::compositor()->m_instancePath     = std::string(128, 'x');
            Aquamarine::SBackendImplementationOptions backendOpts;
            backendOpts.backendType         = Aquamarine::AQ_BACKEND_NULL;
            Core::compositor()->m_aqBackend = Aquamarine::CBackend::create({backendOpts}, Aquamarine::SBackendOptions{});
            ASSERT_TRUE(Core::compositor()->m_aqBackend);
            EventLoop::mgr()     = makeUnique<EventLoop::CEventLoopManager>(m_display.get(), Core::compositor()->m_wlEventLoop);
            IPC::Socket2::sock() = makeUnique<IPC::Socket2::CSocket2>();
            Config::watcher()    = makeUnique<Config::CConfigWatcher>();
            Config::mgr()        = makeUnique<Config::Lua::CConfigManager>();
            CConfigValueBase::flushCaches();
            Animation::mgr()               = makeUnique<Animation::CHyprAnimationManager>();
            Config::animationTree()        = makeUnique<Config::CAnimationTreeController>();
            Config::workspaceRuleMgr()     = makeUnique<Config::CWorkspaceRuleManager>();
            Layout::mgr()                  = makeUnique<Layout::CLayoutManager>();
            Render::decorationPositioner() = makeUnique<Render::CDecorationPositioner>();
            Render::renderer()             = makeUnique<CNullRenderer>();

            PROTO::presentation = makeUnique<CPresentationProtocol>(&wp_presentation_interface, 2, "algo-test-presentation");
            PROTO::compositor   = makeUnique<CWLCompositorProtocol>(&wl_compositor_interface, 6, "algo-test-compositor");
            PROTO::xdgShell     = makeUnique<CXDGShellProtocol>(&xdg_wm_base_interface, 6, "algo-test-shell");

            m_workspace = Workspace::CRegularWorkspace::create(Workspace::SWorkspaceNumberedID{1}, nullptr, "1");
            ASSERT_TRUE(m_workspace);
            m_space = m_workspace->space();
            ASSERT_TRUE(m_space);

            auto tiled    = makeUnique<CMockTiledAlgorithm>();
            auto floating = makeUnique<CMockFloatingAlgorithm>();
            m_tiled       = tiled.get();
            m_floating    = floating.get();
            m_algo        = CAlgorithm::create(std::move(tiled), std::move(floating), m_space);
            m_space->setAlgorithmProvider(m_algo);
        }

        void TearDown() override {
            m_windows.clear();
            m_algo.reset();
            m_space.reset();
            m_workspace.reset();
            if (!m_installedGlobals)
                return;

            PROTO::xdgShell                = std::move(m_previousXdgShell);
            PROTO::compositor              = std::move(m_previousCoreCompositor);
            PROTO::presentation            = std::move(m_previousPresentation);
            Layout::mgr()                  = std::move(m_previousLayout);
            Config::workspaceRuleMgr()     = std::move(m_previousWorkspaceRules);
            Render::decorationPositioner() = std::move(m_previousDecoPositioner);
            Render::renderer()             = std::move(m_previousRenderer);
            Animation::mgr()               = std::move(m_previousAnimations);
            Config::animationTree()        = std::move(m_previousTree);
            Config::mgr()                  = std::move(m_previousConfig);
            Config::watcher()              = std::move(m_previousWatcher);
            if (Config::mgr())
                CConfigValueBase::flushCaches();
            IPC::Socket2::sock()   = std::move(m_previousSocket2);
            EventLoop::mgr()       = std::move(m_previousEventLoop);
            Core::compositor()     = std::move(m_previousCompositor);
            Desktop::windowState() = std::move(m_previousWindows);
            Event::bus()           = std::move(m_previousEventBus);
        }

        PHLWINDOW makeWindow(bool floating = false, bool minimized = false) {
            auto w = CWindow::create(makeUnique<CStubWindowBackend>());
            Desktop::windowState()->removeSafe(w);
            w->m_isMapped  = true;
            w->m_workspace = m_workspace;
            w->m_minimized = minimized;
            w->layoutTarget()->setFloating(floating);
            w->layoutTarget()->setSpaceGhost(m_space);
            m_windows.emplace_back(w);
            return w;
        }

        std::unique_ptr<wl_display, decltype(&wl_display_destroy)> m_display{nullptr, wl_display_destroy};
        PHLWORKSPACE                                               m_workspace;
        SP<CSpace>                                                 m_space;
        SP<CAlgorithm>                                             m_algo;
        CMockTiledAlgorithm*                                       m_tiled    = nullptr;
        CMockFloatingAlgorithm*                                    m_floating = nullptr;
        std::vector<PHLWINDOW>                                     m_windows;

        bool                                                       m_installedGlobals = false;
        UP<Core::CCompositor>                                      m_previousCompositor;
        UP<EventLoop::CEventLoopManager>                           m_previousEventLoop;
        UP<IPC::Socket2::CSocket2>                                 m_previousSocket2;
        UP<IHyprRenderer>                                          m_previousRenderer;
        UP<Render::CDecorationPositioner>                          m_previousDecoPositioner;
        UP<Desktop::CWindowState>                                  m_previousWindows;
        UP<Event::CEventBus>                                       m_previousEventBus;
        UP<Config::CConfigWatcher>                                 m_previousWatcher;
        UP<Config::IConfigManager>                                 m_previousConfig;
        UP<Animation::CHyprAnimationManager>                       m_previousAnimations;
        UP<Config::CAnimationTreeController>                       m_previousTree;
        UP<Config::CWorkspaceRuleManager>                          m_previousWorkspaceRules;
        UP<Layout::CLayoutManager>                                 m_previousLayout;
        UP<CPresentationProtocol>                                  m_previousPresentation;
        UP<CWLCompositorProtocol>                                  m_previousCoreCompositor;
        UP<CXDGShellProtocol>                                      m_previousXdgShell;
    };
}

TEST_F(CAlgorithmMinimizeTest, SetTargetMinimizedMovesTiledBetweenActiveAndMinimizedLists) {
    auto w1 = makeWindow(false, false);
    auto w2 = makeWindow(false, false);
    auto wf = makeWindow(true, false);

    m_algo->addTarget(w1->layoutTarget());
    m_algo->addTarget(w2->layoutTarget());
    m_algo->addTarget(wf->layoutTarget());
    EXPECT_EQ(m_algo->tiledTargets(), 2U);
    EXPECT_EQ(m_algo->floatingTargets(), 1U);
    EXPECT_EQ(m_tiled->m_targets.size(), 2U);

    // Floating target is unaffected by setTargetMinimized.
    m_algo->setTargetMinimized(wf->layoutTarget(), true);
    EXPECT_EQ(m_algo->floatingTargets(), 1U);
    EXPECT_TRUE(m_floating->m_removeCalls.empty());

    // Minimizing a tiled target removes it from active tiled targets and notifies ITiledAlgorithm.
    m_algo->setTargetMinimized(w2->layoutTarget(), true);
    EXPECT_EQ(m_algo->tiledTargets(), 1U);
    ASSERT_EQ(m_tiled->m_removeCalls.size(), 1U);
    EXPECT_EQ(m_tiled->m_removeCalls[0].lock(), w2->layoutTarget());

    // Redundant minimize is a no-op.
    m_algo->setTargetMinimized(w2->layoutTarget(), true);
    EXPECT_EQ(m_algo->tiledTargets(), 1U);
    EXPECT_EQ(m_tiled->m_removeCalls.size(), 1U);

    // Restoring moves it back to active tiled targets and calls ITiledAlgorithm::newTarget.
    m_tiled->m_newCalls.clear();
    m_algo->setTargetMinimized(w2->layoutTarget(), false);
    EXPECT_EQ(m_algo->tiledTargets(), 2U);
    ASSERT_EQ(m_tiled->m_newCalls.size(), 1U);
    EXPECT_EQ(m_tiled->m_newCalls[0].lock(), w2->layoutTarget());

    // Redundant restore is a no-op.
    m_algo->setTargetMinimized(w2->layoutTarget(), false);
    EXPECT_EQ(m_algo->tiledTargets(), 2U);
    EXPECT_EQ(m_tiled->m_newCalls.size(), 1U);
}

TEST_F(CAlgorithmMinimizeTest, AddAndMoveWhileMinimizedKeepTiledOutOfActiveLayout) {
    auto wAdd = makeWindow(false, true);
    m_algo->addTarget(wAdd->layoutTarget());
    EXPECT_EQ(m_algo->tiledTargets(), 0U);
    EXPECT_TRUE(m_tiled->m_newCalls.empty());

    auto wMove = makeWindow(false, true);
    m_algo->moveTarget(wMove->layoutTarget(), std::nullopt, false);
    EXPECT_EQ(m_algo->tiledTargets(), 0U);
    EXPECT_TRUE(m_tiled->m_movedCalls.empty());
    EXPECT_TRUE(m_tiled->m_newCalls.empty());

    // Restoring inserts both deferred tiled targets into the tiled algorithm.
    wAdd->m_minimized = false;
    m_algo->setTargetMinimized(wAdd->layoutTarget(), false);
    wMove->m_minimized = false;
    m_algo->setTargetMinimized(wMove->layoutTarget(), false);
    EXPECT_EQ(m_algo->tiledTargets(), 2U);
    EXPECT_EQ(m_tiled->m_newCalls.size(), 2U);

    // Minimized floating targets still enter m_floatingTargets on add/move.
    auto wfAdd  = makeWindow(true, true);
    auto wfMove = makeWindow(true, true);
    m_algo->addTarget(wfAdd->layoutTarget());
    m_algo->moveTarget(wfMove->layoutTarget(), std::nullopt, false);
    EXPECT_EQ(m_algo->floatingTargets(), 2U);
    EXPECT_EQ(m_floating->m_newCalls.size(), 1U);
    EXPECT_EQ(m_floating->m_movedCalls.size(), 1U);
}

TEST_F(CAlgorithmMinimizeTest, GetNextCandidateSkipsMinimizedTiledAndFloating) {
    auto t1 = makeWindow(false, false);
    auto t2 = makeWindow(false, false);
    auto f1 = makeWindow(true, false);
    auto f2 = makeWindow(true, false);

    m_algo->addTarget(t1->layoutTarget());
    m_algo->addTarget(t2->layoutTarget());
    m_algo->addTarget(f1->layoutTarget());
    m_algo->addTarget(f2->layoutTarget());

    // If tiled algo returns a minimized candidate, CAlgorithm skips it and falls back to visible targets.
    t2->m_minimized          = true;
    m_tiled->m_nextCandidate = t2->layoutTarget();
    f2->m_minimized          = true;

    const auto cand = m_algo->getNextCandidate(t1->layoutTarget());
    ASSERT_TRUE(cand);
    EXPECT_FALSE(cand->window()->isMinimized());
    EXPECT_EQ(cand, t1->layoutTarget());

    // If all tiled targets are minimized and f2 is minimized, fallback picks f1.
    t1->m_minimized = true;
    EXPECT_EQ(m_algo->getNextCandidate(t2->layoutTarget()), f1->layoutTarget());

    // If all targets are minimized, getNextCandidate returns nullptr.
    f1->m_minimized = true;
    EXPECT_EQ(m_algo->getNextCandidate(f2->layoutTarget()), nullptr);
}

TEST_F(CAlgorithmMinimizeTest, RemoveTargetCleansUpMinimizedTiledTarget) {
    auto w = makeWindow(false, false);
    m_algo->addTarget(w->layoutTarget());
    m_algo->setTargetMinimized(w->layoutTarget(), true);
    EXPECT_EQ(m_algo->tiledTargets(), 0U);

    m_tiled->m_removeCalls.clear();
    m_algo->removeTarget(w->layoutTarget());
    EXPECT_TRUE(m_tiled->m_removeCalls.empty());

    // Restoring after removal must not re-insert into active tiled targets.
    m_tiled->m_newCalls.clear();
    m_algo->setTargetMinimized(w->layoutTarget(), false);
    EXPECT_EQ(m_algo->tiledTargets(), 0U);
    EXPECT_TRUE(m_tiled->m_newCalls.empty());
}

TEST_F(CAlgorithmMinimizeTest, SwapTargetsOnMinimizedTiledTarget) {
    auto w1 = makeWindow(false, false);
    auto w2 = makeWindow(false, false);
    m_algo->addTarget(w1->layoutTarget());
    m_algo->addTarget(w2->layoutTarget());
    m_algo->setTargetMinimized(w1->layoutTarget(), true);
    m_algo->setTargetMinimized(w2->layoutTarget(), true);
    EXPECT_EQ(m_algo->tiledTargets(), 0U);

    m_algo->swapTargets(w1->layoutTarget(), w2->layoutTarget());
    EXPECT_EQ(m_tiled->m_swapCount, 0U);
    EXPECT_EQ(m_algo->tiledTargets(), 0U);

    m_algo->setTargetMinimized(w1->layoutTarget(), false);
    m_algo->setTargetMinimized(w2->layoutTarget(), false);
    EXPECT_EQ(m_algo->tiledTargets(), 2U);
}
