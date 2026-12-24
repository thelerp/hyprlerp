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
#include <actions/Actions.hpp>
#include <config/shared/animation/AnimationTree.hpp>
#include <config/shared/inotify/ConfigWatcher.hpp>
#include <config/shared/workspace/WorkspaceRuleManager.hpp>
#include <desktop/rule/windowRule/WindowRuleApplicator.hpp>
#include <desktop/state/FocusState.hpp>
#include <desktop/state/WindowState.hpp>
#include <event/EventBus.hpp>
#include <eventLoop/EventLoopManager.hpp>
#include <fullscreen/FullscreenController.hpp>
#include <ipc/s2/S2.hpp>
#include <layout/LayoutManager.hpp>
#include <layout/algorithm/Algorithm.hpp>
#include <layout/algorithm/FloatingAlgorithm.hpp>
#include <layout/algorithm/TiledAlgorithm.hpp>
#include <layout/space/Space.hpp>
#include <layout/supplementary/WorkspaceAlgoMatcher.hpp>
#include <layout/target/WindowTarget.hpp>
#include <protocols/PresentationTime.hpp>
#include <protocols/XDGShell.hpp>
#include <protocols/core/Compositor.hpp>
#include <render/Renderer.hpp>
#include <render/decorations/DecorationPositioner.hpp>
#include <state/MonitorState.hpp>
#include <state/workspace/State.hpp>
#include <workspace/RegularWorkspace.hpp>

using namespace Desktop::View;
using namespace Layout;
using namespace Render;

namespace {
    using CStubWindowBackend = TestMocks::CStubWindowBackend;
    using CNullRenderer      = TestMocks::CNullRenderer;

    class CMockTiledAlgorithm : public ITiledAlgorithm {
      public:
        void newTarget(SP<ITarget> target) override {
            m_targets.emplace_back(target);
        }
        void movedTarget(SP<ITarget> target, std::optional<Vector2D>) override {
            m_targets.emplace_back(target);
        }
        void removeTarget(SP<ITarget> target) override {
            std::erase(m_targets, target);
        }
        void        resizeTarget(const Vector2D&, SP<ITarget>, eRectCorner) override {}
        void        recalculate(eRecalculateReason) override {}
        void        swapTargets(SP<ITarget>, SP<ITarget>) override {}
        void        moveTargetInDirection(SP<ITarget>, Math::eDirection, bool) override {}
        SP<ITarget> getNextCandidate(SP<ITarget>) override {
            return nullptr;
        }

        std::vector<WP<ITarget>> m_targets;
    };

    class CMockFloatingAlgorithm : public IFloatingAlgorithm {
      public:
        void newTarget(SP<ITarget> target) override {
            m_targets.emplace_back(target);
        }
        void movedTarget(SP<ITarget> target, std::optional<Vector2D>) override {
            m_targets.emplace_back(target);
        }
        void removeTarget(SP<ITarget> target) override {
            std::erase(m_targets, target);
        }
        void                     resizeTarget(const Vector2D&, SP<ITarget>, eRectCorner) override {}
        void                     swapTargets(SP<ITarget>, SP<ITarget>) override {}
        void                     moveTargetInDirection(SP<ITarget>, Math::eDirection, bool) override {}
        void                     moveTarget(const Vector2D&, SP<ITarget>) override {}
        void                     setTargetGeom(const CBox&, SP<ITarget>) override {}

        std::vector<WP<ITarget>> m_targets;
    };

    class CFloatingLayoutModeTest : public ::testing::Test {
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
            m_previousFocus          = std::move(Desktop::focusState());
            m_previousEventBus       = std::move(Event::bus());
            m_previousWatcher        = std::move(Config::watcher());
            m_previousConfig         = std::move(Config::mgr());
            m_previousAnimations     = std::move(Animation::mgr());
            m_previousTree           = std::move(Config::animationTree());
            m_previousWorkspaceRules = std::move(Config::workspaceRuleMgr());
            m_previousLayout         = std::move(Layout::mgr());
            m_previousAlgoMatcher    = std::move(Layout::Supplementary::algoMatcher());
            m_previousMonitorState   = std::move(State::monitorState());
            m_previousWsState        = std::move(State::Workspace::state());
            m_previousFullscreen     = std::move(Fullscreen::controller());
            m_previousPresentation   = std::move(PROTO::presentation);
            m_previousCoreCompositor = std::move(PROTO::compositor);
            m_previousXdgShell       = std::move(PROTO::xdgShell);
            m_installedGlobals       = true;

            Event::bus()                           = makeUnique<Event::CEventBus>();
            Desktop::windowState()                 = makeUnique<Desktop::CWindowState>();
            Desktop::focusState()                  = makeUnique<Desktop::CFocusState>();
            State::monitorState()                  = makeUnique<State::CMonitorStateTracker>();
            State::Workspace::state()              = makeUnique<State::Workspace::CState>();
            Fullscreen::controller()               = makeUnique<Fullscreen::CFullscreenController>();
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
            Animation::mgr()                     = makeUnique<Animation::CHyprAnimationManager>();
            Config::animationTree()              = makeUnique<Config::CAnimationTreeController>();
            Config::workspaceRuleMgr()           = makeUnique<Config::CWorkspaceRuleManager>();
            Layout::mgr()                        = makeUnique<Layout::CLayoutManager>();
            Layout::Supplementary::algoMatcher() = makeUnique<Layout::Supplementary::CWorkspaceAlgoMatcher>();
            Render::decorationPositioner()       = makeUnique<Render::CDecorationPositioner>();
            Render::renderer()                   = makeUnique<CNullRenderer>();

            PROTO::presentation = makeUnique<CPresentationProtocol>(&wp_presentation_interface, 2, "float-layout-presentation");
            PROTO::compositor   = makeUnique<CWLCompositorProtocol>(&wl_compositor_interface, 6, "float-layout-compositor");
            PROTO::xdgShell     = makeUnique<CXDGShellProtocol>(&xdg_wm_base_interface, 6, "float-layout-shell");
        }

        void TearDown() override {
            m_windows.clear();
            m_workspaces.clear();
            if (!m_installedGlobals)
                return;

            PROTO::xdgShell                      = std::move(m_previousXdgShell);
            PROTO::compositor                    = std::move(m_previousCoreCompositor);
            PROTO::presentation                  = std::move(m_previousPresentation);
            Fullscreen::controller()             = std::move(m_previousFullscreen);
            State::Workspace::state()            = std::move(m_previousWsState);
            State::monitorState()                = std::move(m_previousMonitorState);
            Layout::Supplementary::algoMatcher() = std::move(m_previousAlgoMatcher);
            Layout::mgr()                        = std::move(m_previousLayout);
            Config::workspaceRuleMgr()           = std::move(m_previousWorkspaceRules);
            Render::decorationPositioner()       = std::move(m_previousDecoPositioner);
            Render::renderer()                   = std::move(m_previousRenderer);
            Animation::mgr()                     = std::move(m_previousAnimations);
            Config::animationTree()              = std::move(m_previousTree);
            Config::mgr()                        = std::move(m_previousConfig);
            Config::watcher()                    = std::move(m_previousWatcher);
            if (Config::mgr())
                CConfigValueBase::flushCaches();
            IPC::Socket2::sock()   = std::move(m_previousSocket2);
            EventLoop::mgr()       = std::move(m_previousEventLoop);
            Core::compositor()     = std::move(m_previousCompositor);
            Desktop::focusState()  = std::move(m_previousFocus);
            Desktop::windowState() = std::move(m_previousWindows);
            Event::bus()           = std::move(m_previousEventBus);
        }

        PHLWORKSPACE makeWorkspace(int id, bool floatingMode) {
            auto ws = Workspace::CRegularWorkspace::create(Workspace::SWorkspaceNumberedID{id}, nullptr, std::to_string(id));
            EXPECT_TRUE(ws);
            auto algo = CAlgorithm::create(makeUnique<CMockTiledAlgorithm>(), makeUnique<CMockFloatingAlgorithm>(), ws->space(), floatingMode);
            ws->space()->setAlgorithmProvider(algo);
            m_workspaces.emplace_back(ws);
            return ws;
        }

        PHLWINDOW makeWindow(const PHLWORKSPACE& ws, bool floating, bool minimized = false) {
            auto w = CWindow::create(makeUnique<CStubWindowBackend>());
            Desktop::windowState()->removeSafe(w);
            w->m_isMapped  = true;
            w->m_workspace = ws;
            w->m_minimized = minimized;
            w->layoutTarget()->setFloating(floating);
            w->layoutTarget()->assignToSpace(ws->space());
            m_windows.emplace_back(w);
            return w;
        }

        std::unique_ptr<wl_display, decltype(&wl_display_destroy)> m_display{nullptr, wl_display_destroy};
        std::vector<PHLWORKSPACE>                                  m_workspaces;
        std::vector<PHLWINDOW>                                     m_windows;

        bool                                                       m_installedGlobals = false;
        UP<Core::CCompositor>                                      m_previousCompositor;
        UP<EventLoop::CEventLoopManager>                           m_previousEventLoop;
        UP<IPC::Socket2::CSocket2>                                 m_previousSocket2;
        UP<IHyprRenderer>                                          m_previousRenderer;
        UP<Render::CDecorationPositioner>                          m_previousDecoPositioner;
        UP<Desktop::CWindowState>                                  m_previousWindows;
        UP<Desktop::CFocusState>                                   m_previousFocus;
        UP<Event::CEventBus>                                       m_previousEventBus;
        UP<Config::CConfigWatcher>                                 m_previousWatcher;
        UP<Config::IConfigManager>                                 m_previousConfig;
        UP<Animation::CHyprAnimationManager>                       m_previousAnimations;
        UP<Config::CAnimationTreeController>                       m_previousTree;
        UP<Config::CWorkspaceRuleManager>                          m_previousWorkspaceRules;
        UP<Layout::CLayoutManager>                                 m_previousLayout;
        UP<Layout::Supplementary::CWorkspaceAlgoMatcher>           m_previousAlgoMatcher;
        UP<State::CMonitorStateTracker>                            m_previousMonitorState;
        UP<State::Workspace::CState>                               m_previousWsState;
        UP<Fullscreen::CFullscreenController>                      m_previousFullscreen;
        UP<CPresentationProtocol>                                  m_previousPresentation;
        UP<CWLCompositorProtocol>                                  m_previousCoreCompositor;
        UP<CXDGShellProtocol>                                      m_previousXdgShell;
    };
}

TEST_F(CFloatingLayoutModeTest, MatcherRecognizesFloatingAsFirstClassLayout) {
    auto* matcher = Layout::Supplementary::algoMatcher().get();
    EXPECT_TRUE(matcher->isFloatingLayout("floating"));
    EXPECT_FALSE(matcher->isFloatingLayout("dwindle"));
    EXPECT_TRUE(matcher->hasLayout("floating"));
    EXPECT_TRUE(matcher->hasLayout("dwindle"));
    EXPECT_TRUE(matcher->hasLayout("scrolling"));
    EXPECT_FALSE(matcher->hasLayout("nonexistent_layout"));

    Config::CWorkspaceRule rule;
    rule.m_workspaceString = "1";
    rule.m_layout          = "floating";
    Config::workspaceRuleMgr()->replaceOrAdd(std::move(rule));

    auto ws   = Workspace::CRegularWorkspace::create(Workspace::SWorkspaceNumberedID{1}, nullptr, "1");
    auto algo = matcher->createAlgorithmForWorkspace(ws);
    ASSERT_TRUE(algo);
    EXPECT_TRUE(algo->isFloatingMode());
    EXPECT_EQ(matcher->getNameForLayout(algo.get()), "floating");
}

TEST_F(CFloatingLayoutModeTest, SetFloatingModeTransitionsEligibleWindowsAndRespectsRules) {
    auto ws   = makeWorkspace(1, true);
    auto algo = ws->space()->algorithm();

    auto normal   = makeWindow(ws, true);
    auto pinned   = makeWindow(ws, true);
    auto ruledFlt = makeWindow(ws, true);
    auto minWin   = makeWindow(ws, true, /*minimized=*/true);

    pinned->m_state |= WINDOW_STATE_PINNED;
    ruledFlt->m_ruleApplicator->static_.floating = true;

    algo->setFloatingMode(false);

    EXPECT_FALSE(algo->isFloatingMode());
    EXPECT_FALSE(normal->layoutTarget()->floating());
    EXPECT_TRUE(pinned->layoutTarget()->floating());
    EXPECT_TRUE(ruledFlt->layoutTarget()->floating());
    EXPECT_FALSE(minWin->layoutTarget()->floating());
    EXPECT_TRUE(minWin->isMinimized());
    EXPECT_TRUE(algo->hasMinimizedTarget(minWin->layoutTarget()));

    // Simulate a monocle-hidden tiled window and switch back to floating: it must unhide.
    normal->setHidden(true);
    auto ruledTiled                                = makeWindow(ws, false);
    ruledTiled->m_ruleApplicator->static_.floating = false;

    algo->setFloatingMode(true);

    EXPECT_TRUE(algo->isFloatingMode());
    EXPECT_TRUE(normal->layoutTarget()->floating());
    EXPECT_FALSE(normal->isHidden());
    EXPECT_FALSE(ruledTiled->layoutTarget()->floating());
    EXPECT_TRUE(minWin->layoutTarget()->floating());
    EXPECT_TRUE(minWin->isMinimized());
}

TEST_F(CFloatingLayoutModeTest, MovingAcrossFloatingAndTiledWorkspacesAdaptsAutomatically) {
    auto wsFloat = makeWorkspace(1, true);
    auto wsTiled = makeWorkspace(2, false);
    auto wsTile2 = makeWorkspace(3, false);

    auto w = makeWindow(wsFloat, true);
    EXPECT_TRUE(w->layoutTarget()->floating());

    // Moving from floating workspace -> tiled workspace tiles the window automatically.
    w->layoutTarget()->assignToSpace(wsTiled->space());
    EXPECT_FALSE(w->layoutTarget()->floating());

    // Manually floating a window on a tiled workspace stays floating when moved to another tiled workspace.
    wsTiled->space()->toggleTargetFloating(w->layoutTarget());
    EXPECT_TRUE(w->layoutTarget()->floating());
    w->layoutTarget()->assignToSpace(wsTile2->space());
    EXPECT_TRUE(w->layoutTarget()->floating());

    // Moving a tiled window -> floating workspace floats it automatically.
    wsTile2->space()->toggleTargetFloating(w->layoutTarget());
    EXPECT_FALSE(w->layoutTarget()->floating());
    w->layoutTarget()->assignToSpace(wsFloat->space());
    EXPECT_TRUE(w->layoutTarget()->floating());
}

TEST_F(CFloatingLayoutModeTest, WorkspaceLayoutActionsRejectUnknownAndRememberLastTiled) {
    auto ws = makeWorkspace(1, false);
    ASSERT_TRUE(ws->space() && ws->space()->algorithm());
    ws->space()->algorithm()->setLastTiledLayout("scrolling");

    const auto bad = Actions::setWorkspaceLayout("does_not_exist", ws);
    EXPECT_FALSE(bad.has_value());

    // Toggling from tiled stores rule "floating"; when floating, toggling picks lastTiledLayout ("scrolling").
    ws->space()->algorithm()->setFloatingMode(true);
    const auto ok = Actions::toggleWorkspaceLayout("dwindle", ws);
    EXPECT_TRUE(ok.has_value());

    const auto rule = Config::workspaceRuleMgr()->getWorkspaceRuleFor(ws);
    ASSERT_TRUE(rule.has_value());
    ASSERT_TRUE(rule->m_layout.has_value());
    EXPECT_EQ(*rule->m_layout, "scrolling");

    // Cycling floating -> dwindle -> scrolling -> floating (and reverse).
    const std::vector<std::string> cycle = {"floating", "dwindle", "scrolling"};
    EXPECT_TRUE(Actions::cycleWorkspaceLayout(cycle, false, ws).has_value());
    EXPECT_EQ(*Config::workspaceRuleMgr()->getWorkspaceRuleFor(ws)->m_layout, "dwindle");

    EXPECT_TRUE(Actions::cycleWorkspaceLayout(cycle, true, ws).has_value());
    EXPECT_EQ(*Config::workspaceRuleMgr()->getWorkspaceRuleFor(ws)->m_layout, "scrolling");
}
