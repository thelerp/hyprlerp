#include <includes.hpp>
#include <gtest/gtest.h>

#define private   public
#define protected public
#include <desktop/state/FocusState.hpp>
#include <desktop/view/window/Window.hpp>
#include <layout/algorithm/Algorithm.hpp>
#include <layout/algorithm/ModeAlgorithm.hpp>
#include <layout/space/Space.hpp>
#include <fullscreen/FullscreenController.hpp>
#include <fullscreen/handler/FullscreenHandler.hpp>
#include <state/MonitorState.hpp>
#undef protected
#undef private
#include "../../helpers/TestMocks.hpp"

#include <Compositor.hpp>
#include <animation/AnimationManager.hpp>
#include <config/ConfigValue.hpp>
#include <config/lua/ConfigManager.hpp>
#include <config/shared/animation/AnimationTree.hpp>
#include <config/shared/inotify/ConfigWatcher.hpp>
#include <config/shared/monitor/MonitorRuleManager.hpp>
#include <config/shared/workspace/WorkspaceRuleManager.hpp>
#include <desktop/state/ViewHitTester.hpp>
#include <desktop/state/ViewStateTracker.hpp>
#include <desktop/state/WindowState.hpp>
#include <desktop/view/window/WindowBackend.hpp>
#include <event/EventBus.hpp>
#include <layout/LayoutManager.hpp>
#include <layout/algorithm/TiledAlgorithm.hpp>
#include <layout/algorithm/floating/default/DefaultFloatingAlgorithm.hpp>
#include <layout/target/WindowTarget.hpp>
#include <seat/SeatManager.hpp>
#include <sessionLock/SessionLockManager.hpp>
#include <eventLoop/EventLoopManager.hpp>
#include <ipc/s2/S2.hpp>
#include <input/InputManager.hpp>
#include <output/Monitor.hpp>
#include <pointer/PointerManager.hpp>
#include <protocols/CursorShape.hpp>
#include <protocols/IdleInhibit.hpp>
#include <protocols/IdleNotify.hpp>
#include <protocols/InputMethodV2.hpp>
#include <protocols/PresentationTime.hpp>
#include <protocols/SessionLock.hpp>
#include <protocols/TextInputV1.hpp>
#include <protocols/TextInputV3.hpp>
#include <protocols/VirtualKeyboard.hpp>
#include <protocols/VirtualPointer.hpp>
#include <protocols/XDGShell.hpp>
#include <protocols/core/Compositor.hpp>
#include <protocols/core/Seat.hpp>
#include <render/ElementRenderer.hpp>
#include <render/Renderer.hpp>
#include <render/decorations/DecorationPositioner.hpp>
#include <workspace/RegularWorkspace.hpp>

#include <vector>

using namespace Desktop;
using namespace Desktop::View;
using namespace Fullscreen;
using namespace Layout;
using namespace Layout::Floating;
using namespace Render;

namespace {
    class CStackingTestOutput : public Aquamarine::IOutput {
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

    class CStackingStubBackend : public TestMocks::CStubWindowBackend {
      public:
        pid_t pid() const override {
            return 5000;
        }
        PHLWINDOW parent() const override {
            return m_parent.lock();
        }
        SBackendTraits traits() const override {
            return m_traits;
        }

        PHLWINDOWREF   m_parent;
        SBackendTraits m_traits;
    };

    class CStackingNullTiledAlgorithm : public ITiledAlgorithm {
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

    using CStackingNullRenderer = TestMocks::CNullRenderer;

    class CMockViewStateTracker : public IViewStateTracker {
      public:
        const std::vector<PHLWINDOW>& windows() const override {
            return m_windows;
        }
        const std::vector<PHLLS>& layers() const override {
            return m_layers;
        }
        const std::vector<PHLVIEWREF>& otherViews() const override {
            return m_otherViews;
        }

        std::vector<PHLWINDOW>  m_windows;
        std::vector<PHLLS>      m_layers;
        std::vector<PHLVIEWREF> m_otherViews;
    };

    class WindowStackingUnit : public ::testing::Test {
      protected:
        void SetUp() override {
            m_display.reset(wl_display_create());
            ASSERT_TRUE(m_display);

            m_previousCompositor      = std::move(Core::compositor());
            m_previousEventLoop       = std::move(EventLoop::mgr());
            m_previousSocket2         = std::move(IPC::Socket2::sock());
            m_previousRenderer        = std::move(Render::renderer());
            m_previousDecoPositioner  = std::move(Render::decorationPositioner());
            m_previousMonitors        = std::move(State::monitorState());
            m_previousWindows         = std::move(Desktop::windowState());
            m_previousFocus           = std::move(Desktop::focusState());
            m_previousFullscreen      = std::move(Fullscreen::controller());
            m_previousWatcher         = std::move(Config::watcher());
            m_previousConfig          = std::move(Config::mgr());
            m_previousAnimations      = std::move(Animation::mgr());
            m_previousTree            = std::move(Config::animationTree());
            m_previousLayout          = std::move(Layout::mgr());
            m_previousSeat            = std::move(PROTO::seat);
            m_previousCursorShape     = std::move(PROTO::cursorShape);
            m_previousIdleInhibit     = std::move(PROTO::idleInhibit);
            m_previousIdle            = std::move(PROTO::idle);
            m_previousSessionLock     = std::move(PROTO::sessionLock);
            m_previousVirtualKeyboard = std::move(PROTO::virtualKeyboard);
            m_previousVirtualPointer  = std::move(PROTO::virtualPointer);
            m_previousTextInputV1     = std::move(PROTO::textInputV1);
            m_previousTextInputV3     = std::move(PROTO::textInputV3);
            m_previousIme             = std::move(PROTO::ime);
            m_previousPresentation    = std::move(PROTO::presentation);
            m_previousCoreCompositor  = std::move(PROTO::compositor);
            m_previousXdgShell        = std::move(PROTO::xdgShell);
            m_previousMonitorRules    = std::move(Config::monitorRuleMgr());
            m_previousWorkspaceRules  = std::move(Config::workspaceRuleMgr());
            m_previousSeatMgr         = std::move(Seat::mgr());
            m_previousInputMgr        = std::move(Input::mgr());
            m_previousSessionLockMgr  = std::move(SessionLock::mgr());
            m_previousPointerMgr      = std::move(Pointer::mgr());
            m_previousEventBus        = std::move(Event::bus());
            m_installedGlobals        = true;

            Event::bus()                           = makeUnique<Event::CEventBus>();
            State::monitorState()                  = makeUnique<State::CMonitorStateTracker>();
            Desktop::windowState()                 = makeUnique<Desktop::CWindowState>();
            Desktop::focusState()                  = makeUnique<Desktop::CFocusState>();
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
            Animation::mgr()               = makeUnique<Animation::CHyprAnimationManager>();
            Config::animationTree()        = makeUnique<Config::CAnimationTreeController>();
            Config::monitorRuleMgr()       = makeUnique<Config::CMonitorRuleManager>();
            Config::workspaceRuleMgr()     = makeUnique<Config::CWorkspaceRuleManager>();
            Layout::mgr()                  = makeUnique<Layout::CLayoutManager>();
            Render::decorationPositioner() = makeUnique<Render::CDecorationPositioner>();
            Render::renderer()             = makeUnique<CStackingNullRenderer>();

            PROTO::presentation    = makeUnique<CPresentationProtocol>(&wp_presentation_interface, 2, "stacking-test-presentation");
            PROTO::compositor      = makeUnique<CWLCompositorProtocol>(&wl_compositor_interface, 6, "stacking-test-compositor");
            PROTO::xdgShell        = makeUnique<CXDGShellProtocol>(&xdg_wm_base_interface, 6, "stacking-test-shell");
            PROTO::seat            = makeUnique<CWLSeatProtocol>(&wl_seat_interface, 9, "stacking-test-seat");
            PROTO::cursorShape     = makeUnique<CCursorShapeProtocol>(&wp_cursor_shape_manager_v1_interface, 2, "stacking-test-cursor-shape");
            PROTO::idleInhibit     = makeUnique<CIdleInhibitProtocol>(&zwp_idle_inhibit_manager_v1_interface, 1, "stacking-test-idle-inhibit");
            PROTO::idle            = makeUnique<CIdleNotifyProtocol>(&ext_idle_notifier_v1_interface, 2, "stacking-test-idle");
            PROTO::sessionLock     = makeUnique<CSessionLockProtocol>(&ext_session_lock_manager_v1_interface, 1, "stacking-test-session-lock");
            PROTO::virtualKeyboard = makeUnique<CVirtualKeyboardProtocol>(&zwp_virtual_keyboard_manager_v1_interface, 1, "stacking-test-vkb");
            PROTO::virtualPointer  = makeUnique<CVirtualPointerProtocol>(&zwlr_virtual_pointer_manager_v1_interface, 2, "stacking-test-vp");
            PROTO::textInputV1     = makeUnique<CTextInputV1Protocol>(&zwp_text_input_manager_v1_interface, 1, "stacking-test-ti1");
            PROTO::textInputV3     = makeUnique<CTextInputV3Protocol>(&zwp_text_input_manager_v3_interface, 1, "stacking-test-ti3");
            PROTO::ime             = makeUnique<CInputMethodV2Protocol>(&zwp_input_method_manager_v2_interface, 1, "stacking-test-ime");

            Seat::mgr()        = makeUnique<Seat::CSeatManager>();
            Input::mgr()       = makeUnique<Input::CInputManager>();
            SessionLock::mgr() = makeUnique<SessionLock::CSessionLockManager>();
            Pointer::mgr()     = makeUnique<Pointer::CPointerManager>();

            auto output            = makeShared<CStackingTestOutput>();
            output->name           = "stacking-mon";
            m_monitor              = makeShared<Monitor::CMonitor>(output);
            m_monitor->m_self      = m_monitor;
            m_monitor->m_enabled   = true;
            m_monitor->m_position  = {0, 0};
            m_monitor->m_size      = {1920, 1080};
            m_monitor->m_pixelSize = m_monitor->m_transformedSize = {1920, 1080};
            State::monitorState()->m_monitors.emplace_back(m_monitor);

            m_workspace = Workspace::CRegularWorkspace::create(Workspace::SWorkspaceNumberedID{1}, m_monitor, "1");
            ASSERT_TRUE(m_workspace);
            m_monitor->m_activeWorkspace = m_workspace;
            m_workspace->setVisible(true);
            m_space = m_workspace->space();
            ASSERT_TRUE(m_space);
            m_space->m_workArea         = {0, 0, 1920, 1080};
            m_space->m_floatingWorkArea = {0, 0, 1920, 1080};

            auto tiled    = makeUnique<CStackingNullTiledAlgorithm>();
            auto floating = makeUnique<CDefaultFloatingAlgorithm>();
            m_tiled       = tiled.get();
            m_floating    = floating.get();
            m_algo        = CAlgorithm::create(std::move(tiled), std::move(floating), m_space);
            m_space->setAlgorithmProvider(m_algo);

            m_otherWorkspace = Workspace::CRegularWorkspace::create(Workspace::SWorkspaceNumberedID{2}, m_monitor, "2");
            ASSERT_TRUE(m_otherWorkspace);
            m_otherSpace = m_otherWorkspace->space();
            ASSERT_TRUE(m_otherSpace);
            m_otherSpace->m_workArea         = {0, 0, 1920, 1080};
            m_otherSpace->m_floatingWorkArea = {0, 0, 1920, 1080};
            auto otherAlgo                   = CAlgorithm::create(makeUnique<CStackingNullTiledAlgorithm>(), makeUnique<CDefaultFloatingAlgorithm>(), m_otherSpace);
            m_otherSpace->setAlgorithmProvider(otherAlgo);
            m_otherAlgo = otherAlgo;
        }

        void TearDown() override {
            if (Desktop::windowState())
                Desktop::windowState()->clear();
            m_windows.clear();
            m_otherAlgo.reset();
            m_otherSpace.reset();
            m_otherWorkspace.reset();
            m_algo.reset();
            m_space.reset();
            m_workspace.reset();
            m_monitor.reset();
            if (!m_installedGlobals)
                return;

            Pointer::mgr()                 = std::move(m_previousPointerMgr);
            SessionLock::mgr()             = std::move(m_previousSessionLockMgr);
            Input::mgr()                   = std::move(m_previousInputMgr);
            Seat::mgr()                    = std::move(m_previousSeatMgr);
            PROTO::ime                     = std::move(m_previousIme);
            PROTO::textInputV3             = std::move(m_previousTextInputV3);
            PROTO::textInputV1             = std::move(m_previousTextInputV1);
            PROTO::virtualPointer          = std::move(m_previousVirtualPointer);
            PROTO::virtualKeyboard         = std::move(m_previousVirtualKeyboard);
            PROTO::sessionLock             = std::move(m_previousSessionLock);
            PROTO::idle                    = std::move(m_previousIdle);
            PROTO::idleInhibit             = std::move(m_previousIdleInhibit);
            PROTO::cursorShape             = std::move(m_previousCursorShape);
            PROTO::seat                    = std::move(m_previousSeat);
            PROTO::xdgShell                = std::move(m_previousXdgShell);
            PROTO::compositor              = std::move(m_previousCoreCompositor);
            PROTO::presentation            = std::move(m_previousPresentation);
            Layout::mgr()                  = std::move(m_previousLayout);
            Config::workspaceRuleMgr()     = std::move(m_previousWorkspaceRules);
            Config::monitorRuleMgr()       = std::move(m_previousMonitorRules);
            Render::decorationPositioner() = std::move(m_previousDecoPositioner);
            Render::renderer()             = std::move(m_previousRenderer);
            Animation::mgr()               = std::move(m_previousAnimations);
            Config::animationTree()        = std::move(m_previousTree);
            Config::mgr()                  = std::move(m_previousConfig);
            Config::watcher()              = std::move(m_previousWatcher);
            if (Config::mgr())
                CConfigValueBase::flushCaches();
            IPC::Socket2::sock()     = std::move(m_previousSocket2);
            EventLoop::mgr()         = std::move(m_previousEventLoop);
            Core::compositor()       = std::move(m_previousCompositor);
            Event::bus()             = std::move(m_previousEventBus);
            Fullscreen::controller() = std::move(m_previousFullscreen);
            Desktop::focusState()    = std::move(m_previousFocus);
            Desktop::windowState()   = std::move(m_previousWindows);
            State::monitorState()    = std::move(m_previousMonitors);
        }

        PHLWINDOW makeWindow(bool floating, const CBox& box = {100, 100, 400, 400}, PHLWORKSPACE ws = nullptr) {
            auto targetWs    = ws ? ws : m_workspace;
            auto targetSpace = targetWs == m_otherWorkspace ? m_otherSpace : m_space;
            auto targetAlgo  = targetWs == m_otherWorkspace ? m_otherAlgo : m_algo;

            auto w         = CWindow::create(makeUnique<CStackingStubBackend>());
            w->m_isMapped  = true;
            w->m_workspace = targetWs;
            w->m_monitor   = m_monitor;
            w->layoutTarget()->setFloating(floating);
            w->layoutTarget()->setSpaceGhost(targetSpace);
            targetSpace->m_targets.emplace_back(w->layoutTarget());
            if (floating)
                targetAlgo->m_floatingTargets.emplace_back(w->layoutTarget());
            else
                targetAlgo->m_tiledTargets.emplace_back(w->layoutTarget());
            w->layoutTarget()->setPositionGlobal(STargetBox{box, box}, Layout::TARGET_UPDATE_NO_CLIENT_CONFIGURE);
            w->setBox(box);
            w->finishAnimation();
            m_windows.emplace_back(w);
            return w;
        }

        std::unique_ptr<wl_display, decltype(&wl_display_destroy)> m_display{nullptr, wl_display_destroy};
        PHLMONITOR                                                 m_monitor;
        PHLWORKSPACE                                               m_workspace;
        PHLWORKSPACE                                               m_otherWorkspace;
        SP<CSpace>                                                 m_space;
        SP<CSpace>                                                 m_otherSpace;
        SP<CAlgorithm>                                             m_algo;
        SP<CAlgorithm>                                             m_otherAlgo;
        CStackingNullTiledAlgorithm*                               m_tiled    = nullptr;
        CDefaultFloatingAlgorithm*                                 m_floating = nullptr;
        std::vector<PHLWINDOW>                                     m_windows;

        bool                                                       m_installedGlobals = false;
        UP<Core::CCompositor>                                      m_previousCompositor;
        UP<EventLoop::CEventLoopManager>                           m_previousEventLoop;
        UP<IPC::Socket2::CSocket2>                                 m_previousSocket2;
        UP<IHyprRenderer>                                          m_previousRenderer;
        UP<Render::CDecorationPositioner>                          m_previousDecoPositioner;
        UP<State::CMonitorStateTracker>                            m_previousMonitors;
        UP<Desktop::CWindowState>                                  m_previousWindows;
        UP<Desktop::CFocusState>                                   m_previousFocus;
        UP<Fullscreen::CFullscreenController>                      m_previousFullscreen;
        UP<Event::CEventBus>                                       m_previousEventBus;
        UP<Config::CConfigWatcher>                                 m_previousWatcher;
        UP<Config::IConfigManager>                                 m_previousConfig;
        UP<Animation::CHyprAnimationManager>                       m_previousAnimations;
        UP<Config::CAnimationTreeController>                       m_previousTree;
        UP<Config::CMonitorRuleManager>                            m_previousMonitorRules;
        UP<Config::CWorkspaceRuleManager>                          m_previousWorkspaceRules;
        UP<Layout::CLayoutManager>                                 m_previousLayout;
        UP<Seat::CSeatManager>                                     m_previousSeatMgr;
        UP<Input::CInputManager>                                   m_previousInputMgr;
        UP<SessionLock::CSessionLockManager>                       m_previousSessionLockMgr;
        UP<Pointer::CPointerManager>                               m_previousPointerMgr;
        UP<CWLSeatProtocol>                                        m_previousSeat;
        UP<CCursorShapeProtocol>                                   m_previousCursorShape;
        UP<CIdleInhibitProtocol>                                   m_previousIdleInhibit;
        UP<CIdleNotifyProtocol>                                    m_previousIdle;
        UP<CSessionLockProtocol>                                   m_previousSessionLock;
        UP<CVirtualKeyboardProtocol>                               m_previousVirtualKeyboard;
        UP<CVirtualPointerProtocol>                                m_previousVirtualPointer;
        UP<CTextInputV1Protocol>                                   m_previousTextInputV1;
        UP<CTextInputV3Protocol>                                   m_previousTextInputV3;
        UP<CInputMethodV2Protocol>                                 m_previousIme;
        UP<CPresentationProtocol>                                  m_previousPresentation;
        UP<CWLCompositorProtocol>                                  m_previousCoreCompositor;
        UP<CXDGShellProtocol>                                      m_previousXdgShell;
    };
}

TEST_F(WindowStackingUnit, TiledAboveFloatingDetectsInterleavedOrder) {
    auto tiled1 = makeWindow(false);
    auto tiled2 = makeWindow(false);
    auto float1 = makeWindow(true);
    auto float2 = makeWindow(true);

    EXPECT_FALSE(CWindowState::tiledAboveFloating({}, nullptr));
    EXPECT_FALSE(CWindowState::tiledAboveFloating({}, m_workspace));
    EXPECT_FALSE(CWindowState::tiledAboveFloating({tiled1, tiled2}, nullptr));
    EXPECT_FALSE(CWindowState::tiledAboveFloating({tiled1, tiled2}, m_workspace));
    EXPECT_FALSE(CWindowState::tiledAboveFloating({float1, float2}, m_workspace));
    EXPECT_FALSE(CWindowState::tiledAboveFloating({tiled1, tiled2, float1, float2}, m_workspace));

    EXPECT_TRUE(CWindowState::tiledAboveFloating({float1, tiled1}, m_workspace));
    EXPECT_TRUE(CWindowState::tiledAboveFloating({tiled1, float1, tiled2, float2}, m_workspace));
}

TEST_F(WindowStackingUnit, TiledAboveFloatingIgnoresHiddenPinnedAndOtherWorkspaces) {
    auto floatBelow = makeWindow(true);
    auto tiledAbove = makeWindow(false);
    ASSERT_TRUE(CWindowState::tiledAboveFloating({floatBelow, tiledAbove}, m_workspace));

    // Minimized, hidden, pinned, unmapped, or off-workspace lower floats are ignored.
    floatBelow->m_minimized = true;
    EXPECT_FALSE(CWindowState::tiledAboveFloating({floatBelow, tiledAbove}, m_workspace));
    floatBelow->m_minimized = false;

    floatBelow->m_hidden = true;
    EXPECT_FALSE(CWindowState::tiledAboveFloating({floatBelow, tiledAbove}, m_workspace));
    floatBelow->m_hidden = false;

    floatBelow->m_state |= WINDOW_STATE_PINNED;
    EXPECT_FALSE(CWindowState::tiledAboveFloating({floatBelow, tiledAbove}, m_workspace));
    floatBelow->m_state &= ~WINDOW_STATE_PINNED;

    floatBelow->m_isMapped = false;
    EXPECT_FALSE(CWindowState::tiledAboveFloating({floatBelow, tiledAbove}, m_workspace));
    floatBelow->m_isMapped = true;

    auto otherFloat = makeWindow(true, {100, 100, 400, 400}, m_otherWorkspace);
    EXPECT_FALSE(CWindowState::tiledAboveFloating({otherFloat, tiledAbove}, m_workspace));

    // Minimized, hidden, unmapped, or off-workspace upper tiles are ignored too.
    tiledAbove->m_minimized = true;
    EXPECT_FALSE(CWindowState::tiledAboveFloating({floatBelow, tiledAbove}, m_workspace));
    tiledAbove->m_minimized = false;

    tiledAbove->m_hidden = true;
    EXPECT_FALSE(CWindowState::tiledAboveFloating({floatBelow, tiledAbove}, m_workspace));
    tiledAbove->m_hidden = false;

    tiledAbove->m_isMapped = false;
    EXPECT_FALSE(CWindowState::tiledAboveFloating({floatBelow, tiledAbove}, m_workspace));
    tiledAbove->m_isMapped = true;

    auto otherTiled = makeWindow(false, {100, 100, 400, 400}, m_otherWorkspace);
    EXPECT_FALSE(CWindowState::tiledAboveFloating({floatBelow, otherTiled}, m_workspace));
}

TEST_F(WindowStackingUnit, TiledAboveFloatingDisabledDuringWorkspaceFullscreen) {
    auto floatA = makeWindow(true);
    auto tiledB = makeWindow(false);
    ASSERT_TRUE(CWindowState::tiledAboveFloating({floatA, tiledB}, m_workspace));

    ASSERT_TRUE(m_floating->m_defaultFullscreenHandler);
    ASSERT_TRUE(m_tiled->m_defaultFullscreenHandler);

    // Floating FSMODE_MAXIMIZED does not claim workspace fullscreen; interleaved stacking stays enabled.
    m_floating->m_defaultFullscreenHandler->setTargetFullscreenModeInternal(floatA->layoutTarget(), FSMODE_MAXIMIZED);
    EXPECT_FALSE(Fullscreen::controller()->hasFullscreen(m_workspace));
    EXPECT_TRUE(CWindowState::tiledAboveFloating({floatA, tiledB}, m_workspace));

    // Floating FSMODE_FULLSCREEN claims workspace fullscreen; tiledAboveFloating must return false.
    m_floating->m_defaultFullscreenHandler->setTargetFullscreenModeInternal(floatA->layoutTarget(), FSMODE_FULLSCREEN);
    EXPECT_TRUE(Fullscreen::controller()->hasFullscreen(m_workspace));
    EXPECT_FALSE(CWindowState::tiledAboveFloating({floatA, tiledB}, m_workspace));

    // Tiled workspace fullscreen also disables tiledAboveFloating.
    m_floating->m_defaultFullscreenHandler->setTargetFullscreenModeInternal(floatA->layoutTarget(), FSMODE_NONE);
    ASSERT_TRUE(CWindowState::tiledAboveFloating({floatA, tiledB}, m_workspace));
    m_tiled->m_defaultFullscreenHandler->setTargetFullscreenModeInternal(tiledB->layoutTarget(), FSMODE_MAXIMIZED);
    EXPECT_TRUE(Fullscreen::controller()->hasFullscreen(m_workspace));
    EXPECT_FALSE(CWindowState::tiledAboveFloating({floatA, tiledB}, m_workspace));
}

TEST_F(WindowStackingUnit, ViewHitTesterMatchesReverseStackWhenTiledAboveFloat) {
    *CConfigValue<Config::INTEGER>("general:resize_on_border").ptr()  = 0;
    *CConfigValue<Config::INTEGER>("input:follow_mouse_shrink").ptr() = 0;

    auto                  floatA = makeWindow(true, {100, 100, 400, 400});
    auto                  tiledB = makeWindow(false, {200, 200, 400, 400});

    CMockViewStateTracker tracker;
    CViewHitTester        hitTester{tracker};

    // [floatA, tiledB]: tiledB is on top in the overlap, while floatA is still returned for FLOATING_ONLY and exposed regions.
    tracker.m_windows = {floatA, tiledB};
    EXPECT_EQ(hitTester.windowAt({250, 250}, ALLOW_FLOATING), tiledB);
    EXPECT_EQ(hitTester.windowAt({250, 250}, FLOATING_ONLY), floatA);
    EXPECT_EQ(hitTester.windowAt({150, 150}, ALLOW_FLOATING), floatA);

    // [tiledB, floatA]: floatA is on top in the overlap.
    tracker.m_windows = {tiledB, floatA};
    EXPECT_EQ(hitTester.windowAt({250, 250}, ALLOW_FLOATING), floatA);
    EXPECT_EQ(hitTester.windowAt({250, 250}, FLOATING_ONLY), floatA);

    // FOLLOW_MOUSE_CHECK shrinks unfocused windows: at (210, 210), tiledB (200..600) is shrunk by 20px to (220..580),
    // while floatA (100..500) shrinks to (120..480), so (210, 210) falls through tiledB to floatA.
    tracker.m_windows                                                 = {floatA, tiledB};
    *CConfigValue<Config::INTEGER>("input:follow_mouse_shrink").ptr() = 20;
    Desktop::focusState()->m_focusWindow                              = floatA;
    EXPECT_EQ(hitTester.windowAt({210, 210}, ALLOW_FLOATING | FOLLOW_MOUSE_CHECK), floatA);

    // The currently focused window is exempt from hitbox shrink.
    Desktop::focusState()->m_focusWindow = tiledB;
    EXPECT_EQ(hitTester.windowAt({210, 210}, ALLOW_FLOATING | FOLLOW_MOUSE_CHECK), tiledB);

    *CConfigValue<Config::INTEGER>("input:follow_mouse_shrink").ptr() = 0;
    Desktop::focusState()->m_focusWindow.reset();

    // noFocus skips tiledB in the reverse-stack pass and hits floatA beneath it.
    tiledB->m_ruleApplicator->noFocus().set(true, Desktop::Types::PRIORITY_WINDOW_RULE);
    EXPECT_EQ(hitTester.windowAt({250, 250}, ALLOW_FLOATING), floatA);
}

TEST_F(WindowStackingUnit, ModalShadowedParentBlocksFallthroughAndRedirectsFocus) {
    *CConfigValue<Config::INTEGER>("general:resize_on_border").ptr()      = 0;
    *CConfigValue<Config::INTEGER>("input:follow_mouse_shrink").ptr()     = 0;
    *CConfigValue<Config::INTEGER>("general:modal_parent_blocking").ptr() = 1;

    auto  behind = makeWindow(true, {0, 0, 800, 600});
    auto  parent = makeWindow(true, {100, 100, 500, 400});
    auto  modal  = makeWindow(true, {250, 200, 200, 150});

    auto* parentBackend = sc<CStackingStubBackend*>(parent->m_backend.get());
    auto* modalBackend  = sc<CStackingStubBackend*>(modal->m_backend.get());

    parentBackend->m_traits.hasModalChild = true;
    modalBackend->m_traits.modal          = true;
    modalBackend->m_parent                = parent;

    CMockViewStateTracker tracker;
    CViewHitTester        hitTester{tracker};
    tracker.m_windows = {behind, parent, modal};

    // Clicking on the dimmed parent outside the modal must not fall through to the window behind it.
    EXPECT_EQ(hitTester.windowAt({120, 120}, ALLOW_FLOATING), parent);
    // Clicking on the modal itself hits the modal directly.
    EXPECT_EQ(hitTester.windowAt({300, 250}, ALLOW_FLOATING), modal);

    EXPECT_EQ(parent->activeModalChild(), modal);
    EXPECT_EQ(parent->attachedModalChildren(), std::vector<PHLWINDOW>{modal});

    // Attempting to focus the shadowed parent redirects focus to its active modal child.
    Desktop::focusState()->fullWindowFocus(parent, FOCUS_REASON_CLICK);
    EXPECT_EQ(Desktop::focusState()->window(), modal);

    // Nested modal: focus on root parent resolves all the way to the innermost modal.
    auto  nested                         = makeWindow(true, {280, 220, 140, 100});
    auto* nestedBackend                  = sc<CStackingStubBackend*>(nested->m_backend.get());
    modalBackend->m_traits.hasModalChild = true;
    nestedBackend->m_traits.modal        = true;
    nestedBackend->m_parent              = modal;

    EXPECT_EQ(parent->activeModalChild(), nested);
    Desktop::focusState()->fullWindowFocus(parent, FOCUS_REASON_CLICK);
    EXPECT_EQ(Desktop::focusState()->window(), nested);
}
