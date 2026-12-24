#include <includes.hpp>
#include <gtest/gtest.h>

#define private   public
#define protected public
#include <desktop/view/window/Window.hpp>
#include <layout/algorithm/Algorithm.hpp>
#include <layout/algorithm/floating/default/DefaultFloatingAlgorithm.hpp>
#include <layout/space/Space.hpp>
#include <state/MonitorState.hpp>
#undef protected
#undef private
#include "../helpers/TestMocks.hpp"

#include <Compositor.hpp>
#include <animation/AnimationManager.hpp>
#include <config/ConfigValue.hpp>
#include <config/lua/ConfigManager.hpp>
#include <config/shared/animation/AnimationTree.hpp>
#include <config/shared/inotify/ConfigWatcher.hpp>
#include <config/shared/workspace/WorkspaceRuleManager.hpp>
#include <desktop/state/WindowState.hpp>
#include <desktop/view/window/WindowBackend.hpp>
#include <event/EventBus.hpp>
#include <layout/LayoutManager.hpp>
#include <layout/algorithm/TiledAlgorithm.hpp>
#include <layout/target/WindowTarget.hpp>
#include <eventLoop/EventLoopManager.hpp>
#include <ipc/s2/S2.hpp>
#include <output/Monitor.hpp>
#include <protocols/PresentationTime.hpp>
#include <protocols/XDGShell.hpp>
#include <protocols/core/Compositor.hpp>
#include <render/ElementRenderer.hpp>
#include <render/Renderer.hpp>
#include <render/decorations/DecorationPositioner.hpp>
#include <workspace/RegularWorkspace.hpp>

#include <vector>

using namespace Desktop::View;
using namespace Hyprutils::OS;
using namespace Layout;
using namespace Layout::Floating;
using namespace Render;

namespace {
    class CConstraintTestOutput : public Aquamarine::IOutput {
      public:
        bool commit() override {
            return false;
        }
        bool test() override {
            return false;
        }
        SP<Aquamarine::IBackendImplementation> getBackend() override {
            return nullptr;
        }
        std::vector<SDRMFormat> getRenderFormats() override {
            return {};
        }
        bool pendingPageFlip() override {
            return false;
        }
        bool pendingIdleFrame() override {
            return false;
        }
    };

    class CConstraintStubBackend : public TestMocks::CStubWindowBackend {
      public:
        pid_t pid() const override {
            return 3000;
        }
        SGeometryHints geometryHints(eBackendState) const override {
            return m_hints;
        }

        SGeometryHints m_hints;
    };

    class CNullTiledAlgorithm : public ITiledAlgorithm {
      public:
        void        newTarget(SP<ITarget>) override {}
        void        movedTarget(SP<ITarget>, std::optional<Vector2D>) override {}
        void        removeTarget(SP<ITarget>) override {}
        void        resizeTarget(const Vector2D&, SP<ITarget>, eRectCorner) override {}
        void        recalculate(eRecalculateReason) override {}
        void        swapTargets(SP<ITarget>, SP<ITarget>) override {}
        void        moveTargetInDirection(SP<ITarget>, Math::eDirection, bool) override {}
        SP<ITarget> getNextCandidate(SP<ITarget>) override {
            return nullptr;
        }
    };

    using CNullRenderer = TestMocks::CNullRenderer;

    class FloatingConstraintsUnit : public ::testing::Test {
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
            m_previousMonitorState   = std::move(State::monitorState());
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
            State::monitorState()                  = makeUnique<State::CMonitorStateTracker>();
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

            PROTO::presentation = makeUnique<CPresentationProtocol>(&wp_presentation_interface, 2, "constraints-test-presentation");
            PROTO::compositor   = makeUnique<CWLCompositorProtocol>(&wl_compositor_interface, 6, "constraints-test-compositor");
            PROTO::xdgShell     = makeUnique<CXDGShellProtocol>(&xdg_wm_base_interface, 6, "constraints-test-shell");

            m_monitor1 = makeMonitor("mon-1", {0, 0}, {1920, 1080});
            m_monitor2 = makeMonitor("mon-2", {1920, 0}, {1920, 1080});
            State::monitorState()->m_monitors.push_back(m_monitor1);
            State::monitorState()->m_monitors.push_back(m_monitor2);

            m_workspace = Workspace::CRegularWorkspace::create(Workspace::SWorkspaceNumberedID{1}, m_monitor1, "1");
            ASSERT_TRUE(m_workspace);
            m_space = m_workspace->space();
            ASSERT_TRUE(m_space);
            m_space->m_workArea         = {0, 0, 1920, 1080};
            m_space->m_floatingWorkArea = {0, 0, 1920, 1080};

            auto tiled    = makeUnique<CNullTiledAlgorithm>();
            auto floating = makeUnique<CDefaultFloatingAlgorithm>();
            m_floating    = floating.get();
            m_algo        = CAlgorithm::create(std::move(tiled), std::move(floating), m_space);
            m_space->setAlgorithmProvider(m_algo);
        }

        void TearDown() override {
            m_windows.clear();
            m_algo.reset();
            m_space.reset();
            m_workspace.reset();
            m_monitor2.reset();
            m_monitor1.reset();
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
            Event::bus()           = std::move(m_previousEventBus);
            State::monitorState()  = std::move(m_previousMonitorState);
            Desktop::windowState() = std::move(m_previousWindows);
        }

        PHLMONITOR makeMonitor(const std::string& name, const Vector2D& pos, const Vector2D& size) {
            auto output      = makeShared<CConstraintTestOutput>();
            output->name     = name;
            auto mon         = makeShared<Monitor::CMonitor>(output);
            mon->m_self      = mon;
            mon->m_enabled   = true;
            mon->m_position  = pos;
            mon->m_size      = size;
            mon->m_pixelSize = mon->m_transformedSize = size;
            return mon;
        }

        PHLWINDOW makeWindow(bool floating = true, bool inSpace = true, CConstraintStubBackend** outBackend = nullptr) {
            auto  backendPtr = makeUnique<CConstraintStubBackend>();
            auto* raw        = backendPtr.get();
            auto  w          = CWindow::create(std::move(backendPtr));
            Desktop::windowState()->removeSafe(w);
            w->m_isMapped  = true;
            w->m_workspace = m_workspace;
            w->m_monitor   = m_monitor1;
            w->layoutTarget()->setFloating(floating);
            if (inSpace) {
                w->layoutTarget()->m_space = m_space;
                m_space->m_targets.emplace_back(w->layoutTarget());
                if (floating)
                    m_algo->m_floatingTargets.emplace_back(w->layoutTarget());
            }
            m_windows.emplace_back(w);
            if (outBackend)
                *outBackend = raw;
            return w;
        }

        std::unique_ptr<wl_display, decltype(&wl_display_destroy)> m_display{nullptr, wl_display_destroy};
        PHLMONITOR                                                 m_monitor1;
        PHLMONITOR                                                 m_monitor2;
        PHLWORKSPACE                                               m_workspace;
        SP<CSpace>                                                 m_space;
        SP<CAlgorithm>                                             m_algo;
        CDefaultFloatingAlgorithm*                                 m_floating = nullptr;
        std::vector<PHLWINDOW>                                     m_windows;

        bool                                                       m_installedGlobals = false;
        UP<Core::CCompositor>                                      m_previousCompositor;
        UP<EventLoop::CEventLoopManager>                           m_previousEventLoop;
        UP<IPC::Socket2::CSocket2>                                 m_previousSocket2;
        UP<IHyprRenderer>                                          m_previousRenderer;
        UP<Render::CDecorationPositioner>                          m_previousDecoPositioner;
        UP<Desktop::CWindowState>                                  m_previousWindows;
        UP<State::CMonitorStateTracker>                            m_previousMonitorState;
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

TEST_F(FloatingConstraintsUnit, SetPositionGlobalClampsSizeHintsAndRecenters) {
    CConstraintStubBackend* backend = nullptr;
    auto                    w       = makeWindow(true, true, &backend);
    backend->m_hints.minSize        = Vector2D{300, 200};
    backend->m_hints.maxSize        = Vector2D{600, 400};

    // Below minSize: expands to {300, 200} around original middle (200, 150) -> pos {50, 50}.
    const CBox SMALL = m_floating->setPositionGlobal(w->layoutTarget(), CBox{100, 100, 200, 100});
    EXPECT_EQ(SMALL, CBox(50, 50, 300, 200));

    // Above maxSize: shrinks to {600, 400} around original middle (900, 800) -> pos {600, 600}.
    const CBox LARGE = m_floating->setPositionGlobal(w->layoutTarget(), CBox{500, 500, 800, 600});
    EXPECT_EQ(LARGE, CBox(600, 600, 600, 400));
}

TEST_F(FloatingConstraintsUnit, KeepOnScreenMultiMonitorReachabilityAndClamping) {
    auto w = makeWindow(true, true);

    // Partially off-screen on M2 (x = 3700 is within M2 [1920..3840 - 48 = 3792]): untouched.
    const CBox ON_M2 = m_floating->setPositionGlobal(w->layoutTarget(), CBox{3700, 100, 400, 300});
    EXPECT_EQ(ON_M2, CBox(3700, 100, 400, 300));

    // Completely off-screen left/top across all monitors: clamped into space workArea {0,0,1920,1080} with KEEP_X=48, KEEP_Y=32.
    const CBox FAR_LEFT_TOP = m_floating->setPositionGlobal(w->layoutTarget(), CBox{-2000, -500, 400, 300});
    EXPECT_EQ(FAR_LEFT_TOP, CBox(48 - 400, 0, 400, 300));

    // Completely off-screen right/bottom across all monitors.
    const CBox FAR_RIGHT_BOT = m_floating->setPositionGlobal(w->layoutTarget(), CBox{9000, 9000, 400, 300});
    EXPECT_EQ(FAR_RIGHT_BOT, CBox(1920 - 48, 1080 - 32, 400, 300));
}

TEST_F(FloatingConstraintsUnit, PinnedWindowExemptFromKeepOnScreen) {
    auto w = makeWindow(true, true);
    w->m_state |= WINDOW_STATE_PINNED;

    const CBox OFF = m_floating->setPositionGlobal(w->layoutTarget(), CBox{-2000, -500, 400, 300});
    EXPECT_EQ(OFF, CBox(-2000, -500, 400, 300));
}

TEST_F(FloatingConstraintsUnit, LayoutManagerSetClientGeomFloatingVsNonFloating) {
    EXPECT_FALSE(Layout::mgr()->setClientGeom(CBox{100, 100, 400, 300}, nullptr));

    auto tiled = makeWindow(false, true);
    EXPECT_FALSE(Layout::mgr()->setClientGeom(CBox{100, 100, 400, 300}, tiled->layoutTarget()));

    auto floatingNoSpace = makeWindow(true, false);
    EXPECT_FALSE(Layout::mgr()->setClientGeom(CBox{100, 100, 400, 300}, floatingNoSpace->layoutTarget()));

    CConstraintStubBackend* backend = nullptr;
    auto                    flt     = makeWindow(true, true, &backend);
    backend->m_hints.maxSize        = Vector2D{500, 350};
    EXPECT_TRUE(Layout::mgr()->setClientGeom(CBox{-2000, -500, 800, 600}, flt->layoutTarget()));
    EXPECT_EQ(flt->layoutTarget()->position(), CBox(48 - 500, 0, 500, 350));
}

TEST_F(FloatingConstraintsUnit, RecenterAndRecalculateWorkAreaRefit) {
    CConstraintStubBackend* backend = nullptr;
    auto                    w       = makeWindow(true, true, &backend);

    m_floating->setTargetGeom(CBox{100, 100, 900, 700}, w->layoutTarget());
    EXPECT_EQ(w->layoutTarget()->position(), CBox(100, 100, 900, 700));

    // Recenter after acquiring a tighter maxSize routes lastBox through setPositionGlobal.
    backend->m_hints.maxSize = Vector2D{500, 400};
    m_floating->recenter(w->layoutTarget());
    EXPECT_EQ(w->layoutTarget()->position(), CBox(300, 250, 500, 400));

    // First recalculate initializes m_area; second with shrunken workArea refits floating targets inside new AREA.
    backend->m_hints.maxSize.reset();
    m_floating->setTargetGeom(CBox{1500, 700, 500, 400}, w->layoutTarget());
    m_floating->recalculate();
    m_space->m_floatingWorkArea = {0, 60, 1200, 800};
    m_floating->recalculate();
    EXPECT_EQ(w->layoutTarget()->position(), CBox(700, 460, 500, 400));
}
