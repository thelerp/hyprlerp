#include <includes.hpp>
#include <gtest/gtest.h>

#define private   public
#define protected public
#include <desktop/view/LayerSurface.hpp>
#include <desktop/view/window/Window.hpp>
#include <layout/algorithm/Algorithm.hpp>
#include <layout/algorithm/ModeAlgorithm.hpp>
#include <layout/space/Space.hpp>
#include <fullscreen/FullscreenController.hpp>
#include <fullscreen/handler/FullscreenHandler.hpp>
#include <overview/MissionControl.hpp>
#include <state/MonitorState.hpp>
#undef protected
#undef private
#include "helpers/TestMocks.hpp"

#include <Compositor.hpp>
#include <animation/AnimationManager.hpp>
#include <config/ConfigValue.hpp>
#include <config/lua/ConfigManager.hpp>
#include <config/shared/animation/AnimationTree.hpp>
#include <config/shared/inotify/ConfigWatcher.hpp>
#include <config/shared/monitor/MonitorRuleManager.hpp>
#include <config/shared/workspace/WorkspaceRuleManager.hpp>
#include <desktop/state/FocusState.hpp>
#include <desktop/state/LayerState.hpp>
#include <desktop/state/WindowState.hpp>
#include <desktop/view/window/WindowBackend.hpp>
#include <desktop/view/window/WindowFullscreenPolicy.hpp>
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
#include <protocols/LayerShell.hpp>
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
#include <workspace/filter/WorkspaceFilter.hpp>

#include <sys/socket.h>
#include <unistd.h>
#include <vector>

using namespace Desktop::View;
using namespace Fullscreen;
using namespace Hyprutils::OS;
using namespace Layout;
using namespace Layout::Floating;
using namespace Render;

namespace {
    class CPolicyTestOutput : public Aquamarine::IOutput {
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

    class CPolicyStubBackend : public TestMocks::CStubWindowBackend {
      public:
        pid_t pid() const override {
            return 4000;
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

    class FloatingMaximizePolicyUnit : public ::testing::Test {
      protected:
        void SetUp() override {
            m_display.reset(wl_display_create());
            ASSERT_TRUE(m_display);

            m_previousCompositor      = std::move(Core::compositor());
            m_previousEventLoop       = std::move(EventLoop::mgr());
            m_previousSocket2         = std::move(IPC::Socket2::sock());
            m_previousRenderer        = std::move(Render::renderer());
            m_previousDecoPositioner  = std::move(Render::decorationPositioner());
            m_previousWindows         = std::move(Desktop::windowState());
            m_previousFocus           = std::move(Desktop::focusState());
            m_previousFullscreen      = std::move(Fullscreen::controller());
            m_previousEventBus        = std::move(Event::bus());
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
            m_installedGlobals        = true;

            Event::bus()                           = makeUnique<Event::CEventBus>();
            m_previousMonitorRules                 = std::move(Config::monitorRuleMgr());
            m_previousWorkspaceRules               = std::move(Config::workspaceRuleMgr());
            m_previousSeatMgr                      = std::move(Seat::mgr());
            m_previousInputMgr                     = std::move(Input::mgr());
            m_previousSessionLockMgr               = std::move(SessionLock::mgr());
            m_previousPointerMgr                   = std::move(Pointer::mgr());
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
            Render::renderer()             = makeUnique<CNullRenderer>();

            PROTO::presentation    = makeUnique<CPresentationProtocol>(&wp_presentation_interface, 2, "fs-policy-test-presentation");
            PROTO::compositor      = makeUnique<CWLCompositorProtocol>(&wl_compositor_interface, 6, "fs-policy-test-compositor");
            PROTO::xdgShell        = makeUnique<CXDGShellProtocol>(&xdg_wm_base_interface, 6, "fs-policy-test-shell");
            PROTO::seat            = makeUnique<CWLSeatProtocol>(&wl_seat_interface, 9, "fs-policy-test-seat");
            PROTO::cursorShape     = makeUnique<CCursorShapeProtocol>(&wp_cursor_shape_manager_v1_interface, 2, "fs-policy-test-cursor-shape");
            PROTO::idleInhibit     = makeUnique<CIdleInhibitProtocol>(&zwp_idle_inhibit_manager_v1_interface, 1, "fs-policy-test-idle-inhibit");
            PROTO::idle            = makeUnique<CIdleNotifyProtocol>(&ext_idle_notifier_v1_interface, 2, "fs-policy-test-idle");
            PROTO::sessionLock     = makeUnique<CSessionLockProtocol>(&ext_session_lock_manager_v1_interface, 1, "fs-policy-test-session-lock");
            PROTO::virtualKeyboard = makeUnique<CVirtualKeyboardProtocol>(&zwp_virtual_keyboard_manager_v1_interface, 1, "fs-policy-test-vkb");
            PROTO::virtualPointer  = makeUnique<CVirtualPointerProtocol>(&zwlr_virtual_pointer_manager_v1_interface, 2, "fs-policy-test-vp");
            PROTO::textInputV1     = makeUnique<CTextInputV1Protocol>(&zwp_text_input_manager_v1_interface, 1, "fs-policy-test-ti1");
            PROTO::textInputV3     = makeUnique<CTextInputV3Protocol>(&zwp_text_input_manager_v3_interface, 1, "fs-policy-test-ti3");
            PROTO::ime             = makeUnique<CInputMethodV2Protocol>(&zwp_input_method_manager_v2_interface, 1, "fs-policy-test-ime");

            Seat::mgr()        = makeUnique<Seat::CSeatManager>();
            Input::mgr()       = makeUnique<Input::CInputManager>();
            SessionLock::mgr() = makeUnique<SessionLock::CSessionLockManager>();
            Pointer::mgr()     = makeUnique<Pointer::CPointerManager>();

            auto output            = makeShared<CPolicyTestOutput>();
            output->name           = "fs-policy-mon";
            m_monitor              = makeShared<Monitor::CMonitor>(output);
            m_monitor->m_self      = m_monitor;
            m_monitor->m_enabled   = true;
            m_monitor->m_position  = {0, 0};
            m_monitor->m_size      = {1920, 1080};
            m_monitor->m_pixelSize = m_monitor->m_transformedSize = {1920, 1080};

            m_workspace = Workspace::CRegularWorkspace::create(Workspace::SWorkspaceNumberedID{1}, m_monitor, "1");
            ASSERT_TRUE(m_workspace);
            m_monitor->m_activeWorkspace = m_workspace;
            m_workspace->setVisible(true);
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
        }

        PHLWINDOW makeWindow(bool floating = true, CPolicyStubBackend** outBackend = nullptr) {
            auto  backendPtr = makeUnique<CPolicyStubBackend>();
            auto* raw        = backendPtr.get();
            auto  w          = CWindow::create(std::move(backendPtr));
            w->m_isMapped    = true;
            w->m_workspace   = m_workspace;
            w->m_monitor     = m_monitor;
            w->layoutTarget()->setFloating(floating);
            w->layoutTarget()->setSpaceGhost(m_space);
            m_space->m_targets.emplace_back(w->layoutTarget());
            if (floating)
                m_algo->m_floatingTargets.emplace_back(w->layoutTarget());
            m_windows.emplace_back(w);
            if (outBackend)
                *outBackend = raw;
            return w;
        }

        std::unique_ptr<wl_display, decltype(&wl_display_destroy)> m_display{nullptr, wl_display_destroy};
        PHLMONITOR                                                 m_monitor;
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

TEST_F(FloatingMaximizePolicyUnit, RefusesMaximizeWhenMaxSizeSmallerThanWorkArea) {
    CPolicyStubBackend* backend = nullptr;
    auto                w       = makeWindow(true, &backend);

    // Strictly smaller than 1920x1080 work area minus 1px tolerance: refused.
    backend->m_hints.maxSize = Vector2D{700, 500};
    Fullscreen::controller()->setFullscreenMode(w, FSMODE_MAXIMIZED);
    EXPECT_FALSE(Fullscreen::controller()->isFullscreen(w));
    EXPECT_EQ(Fullscreen::controller()->getFullscreenModes(w).internal, FSMODE_NONE);

    // 1px below workArea width on X (1918 < 1919): refused.
    backend->m_hints.maxSize = Vector2D{1918, 1080};
    Fullscreen::controller()->setFullscreenMode(w, FSMODE_MAXIMIZED);
    EXPECT_FALSE(Fullscreen::controller()->isFullscreen(w));

    // Within 1px rounding tolerance (1919 >= 1920 - 1): accepted.
    backend->m_hints.maxSize = Vector2D{1919, 1080};
    Fullscreen::controller()->setFullscreenMode(w, FSMODE_MAXIMIZED);
    EXPECT_TRUE(Fullscreen::controller()->isFullscreen(w, FSMODE_MAXIMIZED));
}

TEST_F(FloatingMaximizePolicyUnit, FullscreenHandlerExcludesFloatingMaximizedAndMinimized) {
    auto  w1      = makeWindow(true);
    auto  w2      = makeWindow(true);
    auto  w3      = makeWindow(true);
    auto& handler = m_floating->m_defaultFullscreenHandler;
    ASSERT_TRUE(handler);

    // Multiple floating windows can hold FSMODE_MAXIMIZED simultaneously without claiming workspace fullscreen.
    handler->setTargetFullscreenModeInternal(w1->layoutTarget(), FSMODE_MAXIMIZED);
    handler->setTargetFullscreenModeInternal(w2->layoutTarget(), FSMODE_MAXIMIZED);
    EXPECT_TRUE(handler->isFullscreen(w1->layoutTarget(), FSMODE_MAXIMIZED));
    EXPECT_TRUE(handler->isFullscreen(w2->layoutTarget(), FSMODE_MAXIMIZED));
    EXPECT_FALSE(handler->hasFullscreen());
    EXPECT_EQ(handler->getFullscreen(), nullptr);
    EXPECT_FALSE(Fullscreen::controller()->hasFullscreen(m_workspace));

    // A floating FSMODE_FULLSCREEN target counts as workspace fullscreen while unminimized.
    handler->setTargetFullscreenModeInternal(w3->layoutTarget(), FSMODE_FULLSCREEN);
    EXPECT_TRUE(handler->hasFullscreen());
    EXPECT_EQ(handler->getFullscreen(), w3->layoutTarget());
    EXPECT_TRUE(Fullscreen::controller()->hasFullscreen(m_workspace));

    // Minimizing the fullscreen window excludes it from workspace fullscreen.
    w3->m_minimized = true;
    EXPECT_FALSE(handler->hasFullscreen());
    EXPECT_EQ(handler->getFullscreen(), nullptr);
}

TEST_F(FloatingMaximizePolicyUnit, FloatingMaximizedNotAllowedOverFloatingTrueFullscreen) {
    auto  wMax    = makeWindow(true);
    auto  wFull   = makeWindow(true);
    auto& handler = m_floating->m_defaultFullscreenHandler;
    ASSERT_TRUE(handler);

    handler->setTargetFullscreenModeInternal(wMax->layoutTarget(), FSMODE_MAXIMIZED);
    handler->setTargetFullscreenModeInternal(wFull->layoutTarget(), FSMODE_FULLSCREEN);
    wMax->fullscreenPolicy().setAllowedOverFullscreen(true);

    EXPECT_TRUE(wFull->isAllowedOverFullscreen());
    EXPECT_FALSE(wMax->isAllowedOverFullscreen());

    // Pinned windows are exempt and allowed over fullscreen.
    wMax->m_state |= WINDOW_STATE_PINNED;
    EXPECT_TRUE(wMax->isAllowedOverFullscreen());
}

TEST_F(FloatingMaximizePolicyUnit, WorkspaceFilterHLFullscreenStateRespectsFloatingMaximizedAndMinimized) {
    const auto& dataSource = Workspace::Filter::hlDataSource();
    EXPECT_EQ(dataSource.fullscreenState(*m_workspace), -1);

    auto  wMax    = makeWindow(true);
    auto& handler = m_floating->m_defaultFullscreenHandler;
    ASSERT_TRUE(handler);

    handler->setTargetFullscreenModeInternal(wMax->layoutTarget(), FSMODE_MAXIMIZED);
    EXPECT_EQ(dataSource.fullscreenState(*m_workspace), 1);

    wMax->m_minimized = true;
    EXPECT_EQ(dataSource.fullscreenState(*m_workspace), -1);
}

TEST_F(FloatingMaximizePolicyUnit, ExitingFullscreenToFloatingMaximizedRestoresTopLayers) {
    int fds[2] = {-1, -1};
    ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, fds), 0);
    wl_client* client = wl_client_create(m_display.get(), fds[0]);
    if (!client) {
        close(fds[0]);
        close(fds[1]);
        FAIL() << "wl_client_create failed";
    }

    auto prevLayerState   = std::move(Desktop::layerState());
    auto prevMonitorState = std::move(State::monitorState());
    Desktop::layerState() = makeUnique<Desktop::CLayerState>();
    State::monitorState() = makeUnique<State::CMonitorStateTracker>();
    m_monitor->m_name     = "fs-policy-mon";
    State::monitorState()->m_realMonitors.emplace_back(m_monitor);
    State::monitorState()->m_monitors.emplace_back(m_monitor);
    Desktop::focusState()->rawMonitorFocus(m_monitor);

    auto surfWire = makeShared<CWlSurface>(client, 6, 0);
    auto surf     = makeShared<CWLSurfaceResource>(surfWire);
    surf->m_self  = surf;
    surfWire->setOnDestroy([](CWlSurface*) {});

    auto layerWire = makeShared<CZwlrLayerSurfaceV1>(client, 4, 0);
    layerWire->setOnDestroy([](CZwlrLayerSurfaceV1*) {});
    auto layerRes             = makeShared<CLayerShellResource>(layerWire, surf, "lerp-bar-strip", m_monitor, ZWLR_LAYER_SHELL_V1_LAYER_TOP);
    layerRes->m_current.layer = ZWLR_LAYER_SHELL_V1_LAYER_TOP;
    auto layer                = CLayerSurface::create(layerRes);
    layer->m_mapped           = true;
    layerRes->m_mapped        = true;
    layer->alpha()[LS_ALPHA_FADE]->setValueAndWarp(1.F);

    EXPECT_EQ(layer->m_monitor.lock(), m_monitor);
    EXPECT_EQ(layer->m_layer, ZWLR_LAYER_SHELL_V1_LAYER_TOP);

    auto w = makeWindow(true);
    Fullscreen::controller()->setFullscreenMode(w, FSMODE_MAXIMIZED);
    EXPECT_EQ(Fullscreen::controller()->getFullscreenModes(w).internal, FSMODE_MAXIMIZED);
    EXPECT_FLOAT_EQ(layer->alpha()[LS_ALPHA_FADE]->goal(), 1.F);

    Fullscreen::controller()->setFullscreenMode(w, std::nullopt, FSMODE_FULLSCREEN);
    EXPECT_EQ(Fullscreen::controller()->getFullscreenModes(w).internal, FSMODE_FULLSCREEN);
    EXPECT_FLOAT_EQ(layer->alpha()[LS_ALPHA_FADE]->goal(), 0.F);

    Fullscreen::controller()->setFullscreenMode(w, std::nullopt, FSMODE_NONE);
    EXPECT_EQ(Fullscreen::controller()->getFullscreenModes(w).internal, FSMODE_MAXIMIZED);
    EXPECT_FLOAT_EQ(layer->alpha()[LS_ALPHA_FADE]->goal(), 1.F);

    layer->m_mapped    = false;
    layerRes->m_mapped = false;
    m_monitor->m_layerSurfaceLayers[ZWLR_LAYER_SHELL_V1_LAYER_TOP].clear();
    Desktop::layerState()->clear();
    layer.reset();
    layerRes.reset();
    surf.reset();
    layerWire.reset();
    surfWire.reset();
    wl_client_destroy(client);
    close(fds[1]);

    State::monitorState() = std::move(prevMonitorState);
    Desktop::layerState() = std::move(prevLayerState);
}

TEST_F(FloatingMaximizePolicyUnit, MissionControlCardPaintOrderMatchesCompositorStacking) {
    auto            wTiled     = makeWindow(false);
    auto            wFloatLow  = makeWindow(true);
    auto            wFloatHigh = makeWindow(true);

    CMissionControl mc;
    mc.m_workspace = m_workspace;
    mc.m_mode      = CMissionControl::eMode::MISSION;

    mc.m_cards.push_back({.window = wFloatHigh});
    mc.m_cards.push_back({.window = wTiled});
    mc.m_cards.push_back({.window = wFloatLow});

    EXPECT_EQ(mc.cardPaintOrder(), (std::vector<size_t>{1, 2, 0}));

    Desktop::windowState()->raise(wTiled);
    EXPECT_EQ(mc.cardPaintOrder(), (std::vector<size_t>{2, 0, 1}));

    wFloatLow->m_state |= WINDOW_STATE_PINNED;
    EXPECT_EQ(mc.cardPaintOrder(), (std::vector<size_t>{0, 1, 2}));
}
