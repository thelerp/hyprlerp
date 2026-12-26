#include <includes.hpp>
#include <gtest/gtest.h>
#include <sys/socket.h>

#define private public
#include <desktop/state/WindowFadeout.hpp>
#include <desktop/view/window/Window.hpp>
#undef private
#include "../../helpers/TestMocks.hpp"

#include <Compositor.hpp>
#include <animation/AnimationManager.hpp>
#include <config/ConfigValue.hpp>
#include <config/lua/ConfigManager.hpp>
#include <config/shared/animation/AnimationTree.hpp>
#include <config/shared/inotify/ConfigWatcher.hpp>
#include <config/shared/workspace/WorkspaceRuleManager.hpp>
#include <desktop/state/FadingOutState.hpp>
#include <desktop/state/WindowState.hpp>
#include <desktop/view/window/WindowBackend.hpp>
#include <desktop/view/window/WindowPresentation.hpp>
#include <event/EventBus.hpp>
#include <output/Damage.hpp>
#include <layout/LayoutManager.hpp>
#include <seat/SeatManager.hpp>
#include <sessionLock/SessionLockManager.hpp>
#include <eventLoop/EventLoopManager.hpp>
#include <ipc/s2/S2.hpp>
#include <fullscreen/FullscreenController.hpp>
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
#include <protocols/types/Buffer.hpp>
#include <render/ElementRenderer.hpp>
#include <render/Framebuffer.hpp>
#include <render/Renderer.hpp>
#include <render/decorations/DecorationPositioner.hpp>
#include <render/decorations/IHyprWindowDecoration.hpp>
#include <render/scene/SceneSelection.hpp>
#include <render/transformer/Transformer.hpp>
#include <state/MonitorState.hpp>
#include <workspace/RegularWorkspace.hpp>

using namespace Desktop;
using namespace Desktop::View;
using namespace Hyprutils::OS;
using namespace Render;

namespace {
    class CSizeChangeFadeoutOutput : public Aquamarine::IOutput {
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

    class CSizeChangeFadeoutFB : public IFramebuffer {
      public:
        void release() override {}
        bool readPixels(CHLBufferReference, uint32_t, uint32_t, uint32_t, uint32_t) override {
            return false;
        }
        void bind() override {}
        void addStencil(SP<ITexture>) override {}

      private:
        bool internalAlloc(int, int, DRMFormat) override {
            return true;
        }
    };

    class CSizeChangeFadeoutBackend : public TestMocks::CStubWindowBackend {
      public:
        pid_t pid() const override {
            return 1001;
        }
        SBackendClientID clientID() const override {
            return {.type = eBackendType::WINDOW_BACKEND_WAYLAND, .id = 1};
        }
    };

    class CSizeChangeFadeoutRenderer : public TestMocks::CNullRenderer {
      public:
        SP<IFramebuffer> createFB(const std::string&) override {
            return makeShared<CSizeChangeFadeoutFB>();
        }
    };

    class CTestStubDecoration : public IHyprWindowDecoration {
      public:
        CTestStubDecoration(PHLWINDOW window, SDecorationPositioningInfo info, uint64_t flags) : IHyprWindowDecoration(window), m_info(info), m_flags(flags) {}

        SDecorationPositioningInfo getPositioningInfo() override {
            return m_info;
        }
        void            onPositioningReply(const SDecorationPositioningReply&) override {}
        void            draw(Render::CRenderContext&, PHLMONITOR, float const&, const Render::SWindowRenderPresentation&) override {}
        eDecorationType getDecorationType() override {
            return DECORATION_CUSTOM;
        }
        void             updateWindow(PHLWINDOW) override {}
        void             damageEntire() override {}
        eDecorationLayer getDecorationLayer() override {
            return DECORATION_LAYER_UNDER;
        }
        uint64_t getDecorationFlags() override {
            return m_flags;
        }
        std::string getDisplayName() override {
            return "TestStubDecoration";
        }

      private:
        SDecorationPositioningInfo m_info;
        uint64_t                   m_flags = 0;
    };

    class WindowFadeoutSizeChangeUnit : public ::testing::Test {
      protected:
        void SetUp() override {
            m_display.reset(wl_display_create());
            ASSERT_TRUE(m_display);
            std::array<int, 2> sockets = {-1, -1};
            ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sockets.data()), 0);
            CFileDescriptor server{sockets[0]};
            m_socket = CFileDescriptor{sockets[1]};
            m_client = wl_client_create(m_display.get(), server.get());
            ASSERT_NE(m_client, nullptr);
            server.take();

            m_previousWindows         = std::move(Desktop::windowState());
            m_previousFadingOut       = std::move(Desktop::fadingOutState());
            m_previousFullscreen      = std::move(Fullscreen::controller());
            m_previousEventBus        = std::move(Event::bus());
            Event::bus()              = makeUnique<Event::CEventBus>();
            m_previousMonitors        = std::move(State::monitorState());
            State::monitorState()     = makeUnique<State::CMonitorStateTracker>();
            m_previousCompositor      = std::move(Core::compositor());
            m_previousEventLoop       = std::move(EventLoop::mgr());
            m_previousSocket2         = std::move(IPC::Socket2::sock());
            m_previousRenderer        = std::move(Render::renderer());
            m_previousDecoPositioner  = std::move(Render::decorationPositioner());
            m_previousWatcher         = std::move(Config::watcher());
            m_previousConfig          = std::move(Config::mgr());
            m_previousAnimations      = std::move(Animation::mgr());
            m_previousTree            = std::move(Config::animationTree());
            m_previousWorkspaceRules  = std::move(Config::workspaceRuleMgr());
            m_previousLayout          = std::move(Layout::mgr());
            m_previousSeatMgr         = std::move(Seat::mgr());
            m_previousInputMgr        = std::move(Input::mgr());
            m_previousSessionLockMgr  = std::move(SessionLock::mgr());
            m_previousPointerMgr      = std::move(Pointer::mgr());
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

            Desktop::windowState()                 = makeUnique<Desktop::CWindowState>();
            Desktop::fadingOutState()              = makeUnique<Desktop::CFadingOutState>();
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
            Config::workspaceRuleMgr()     = makeUnique<Config::CWorkspaceRuleManager>();
            Layout::mgr()                  = makeUnique<Layout::CLayoutManager>();
            Render::decorationPositioner() = makeUnique<Render::CDecorationPositioner>();
            Render::renderer()             = makeUnique<CSizeChangeFadeoutRenderer>();

            PROTO::presentation    = makeUnique<CPresentationProtocol>(&wp_presentation_interface, 2, "sc-fadeout-pres");
            PROTO::compositor      = makeUnique<CWLCompositorProtocol>(&wl_compositor_interface, 6, "sc-fadeout-comp");
            PROTO::xdgShell        = makeUnique<CXDGShellProtocol>(&xdg_wm_base_interface, 6, "sc-fadeout-xdg");
            PROTO::seat            = makeUnique<CWLSeatProtocol>(&wl_seat_interface, 9, "sc-fadeout-seat");
            PROTO::cursorShape     = makeUnique<CCursorShapeProtocol>(&wp_cursor_shape_manager_v1_interface, 2, "sc-fadeout-cs");
            PROTO::idleInhibit     = makeUnique<CIdleInhibitProtocol>(&zwp_idle_inhibit_manager_v1_interface, 1, "sc-fadeout-ii");
            PROTO::idle            = makeUnique<CIdleNotifyProtocol>(&ext_idle_notifier_v1_interface, 2, "sc-fadeout-idle");
            PROTO::sessionLock     = makeUnique<CSessionLockProtocol>(&ext_session_lock_manager_v1_interface, 1, "sc-fadeout-sl");
            PROTO::virtualKeyboard = makeUnique<CVirtualKeyboardProtocol>(&zwp_virtual_keyboard_manager_v1_interface, 1, "sc-fadeout-vkb");
            PROTO::virtualPointer  = makeUnique<CVirtualPointerProtocol>(&zwlr_virtual_pointer_manager_v1_interface, 2, "sc-fadeout-vp");
            PROTO::textInputV1     = makeUnique<CTextInputV1Protocol>(&zwp_text_input_manager_v1_interface, 1, "sc-fadeout-ti1");
            PROTO::textInputV3     = makeUnique<CTextInputV3Protocol>(&zwp_text_input_manager_v3_interface, 1, "sc-fadeout-ti3");
            PROTO::ime             = makeUnique<CInputMethodV2Protocol>(&zwp_input_method_manager_v2_interface, 1, "sc-fadeout-ime");

            Seat::mgr()        = makeUnique<Seat::CSeatManager>();
            Input::mgr()       = makeUnique<Input::CInputManager>();
            SessionLock::mgr() = makeUnique<SessionLock::CSessionLockManager>();
            Pointer::mgr()     = makeUnique<Pointer::CPointerManager>();

            auto output            = makeShared<CSizeChangeFadeoutOutput>();
            output->name           = "sc-fadeout-mon";
            m_monitor              = makeShared<Monitor::CMonitor>(output);
            m_monitor->m_self      = m_monitor;
            m_monitor->m_position  = {100, 50};
            m_monitor->m_scale     = 2.0F;
            m_monitor->m_size      = {1920, 1080};
            m_monitor->m_pixelSize = m_monitor->m_transformedSize = {3840, 2160};

            m_workspace = Workspace::CRegularWorkspace::create(Workspace::SWorkspaceNumberedID{1}, m_monitor, "1");
            ASSERT_TRUE(m_workspace);
            m_workspace->setVisible(true);
        }

        void TearDown() override {
            if (Desktop::fadingOutState())
                Desktop::fadingOutState()->clear();
            if (Desktop::windowState())
                Desktop::windowState()->clear();
            m_windows.clear();
            m_workspace.reset();
            m_monitor.reset();
            if (m_display)
                wl_display_destroy_clients(m_display.get());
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
            Render::decorationPositioner() = std::move(m_previousDecoPositioner);
            Render::renderer()             = std::move(m_previousRenderer);
            Animation::mgr()               = std::move(m_previousAnimations);
            Config::animationTree()        = std::move(m_previousTree);
            Config::mgr()                  = std::move(m_previousConfig);
            Config::watcher()              = std::move(m_previousWatcher);
            if (Config::mgr())
                CConfigValueBase::flushCaches();
            IPC::Socket2::sock()      = std::move(m_previousSocket2);
            EventLoop::mgr()          = std::move(m_previousEventLoop);
            Core::compositor()        = std::move(m_previousCompositor);
            Fullscreen::controller()  = std::move(m_previousFullscreen);
            Desktop::fadingOutState() = std::move(m_previousFadingOut);
            Desktop::windowState()    = std::move(m_previousWindows);
            State::monitorState()     = std::move(m_previousMonitors);
            Event::bus()              = std::move(m_previousEventBus);
        }

        PHLWINDOW createWindow(const CBox& box) {
            auto win         = CWindow::create(makeUnique<CSizeChangeFadeoutBackend>());
            win->m_isMapped  = true;
            win->m_workspace = m_workspace;
            win->m_monitor   = m_monitor;
            win->positionAnimation()->setValueAndWarp(box.pos());
            win->sizeAnimation()->setValueAndWarp(box.size());
            m_windows.emplace_back(win);
            return win;
        }

        std::unique_ptr<wl_display, decltype(&wl_display_destroy)> m_display{nullptr, wl_display_destroy};
        CFileDescriptor                                            m_socket;
        wl_client*                                                 m_client = nullptr;
        PHLMONITOR                                                 m_monitor;
        PHLWORKSPACE                                               m_workspace;
        std::vector<PHLWINDOW>                                     m_windows;

        bool                                                       m_installedGlobals = false;
        UP<Core::CCompositor>                                      m_previousCompositor;
        UP<EventLoop::CEventLoopManager>                           m_previousEventLoop;
        UP<IPC::Socket2::CSocket2>                                 m_previousSocket2;
        UP<IHyprRenderer>                                          m_previousRenderer;
        UP<Render::CDecorationPositioner>                          m_previousDecoPositioner;
        UP<Desktop::CWindowState>                                  m_previousWindows;
        UP<Desktop::CFadingOutState>                               m_previousFadingOut;
        UP<State::CMonitorStateTracker>                            m_previousMonitors;
        UP<Fullscreen::CFullscreenController>                      m_previousFullscreen;
        UP<Event::CEventBus>                                       m_previousEventBus;
        UP<Config::CConfigWatcher>                                 m_previousWatcher;
        UP<Config::IConfigManager>                                 m_previousConfig;
        UP<Animation::CHyprAnimationManager>                       m_previousAnimations;
        UP<Config::CAnimationTreeController>                       m_previousTree;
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

TEST_F(WindowFadeoutSizeChangeUnit, HoldsAlphaAtOneUntilStartedThenFadesOnWindowsMove) {
    Config::animationTree()->setConfigForNode("windowsMove", true, 10.F, "default");
    const CBox SOURCE_BOX{300, 200, 400, 300};
    auto       win      = createWindow(SOURCE_BOX);
    auto       snapshot = makeShared<CSizeChangeFadeoutFB>();

    auto       fadeout = CWindowFadeout::createForSizeChange(win, snapshot, SOURCE_BOX);
    ASSERT_TRUE(fadeout);

    EXPECT_FLOAT_EQ(fadeout->alpha(), 1.0F);
    EXPECT_FALSE(fadeout->done());
    EXPECT_FALSE(fadeout->m_alpha->isBeingAnimated());
    EXPECT_EQ(fadeout->followedWindow(), win);

    // Tick animations before startSizeChange(): alpha stays 1.0F.
    Animation::mgr()->tick();
    EXPECT_FLOAT_EQ(fadeout->alpha(), 1.0F);
    EXPECT_FALSE(fadeout->done());

    fadeout->startSizeChange();
    EXPECT_FLOAT_EQ(fadeout->m_alpha->goal(), 0.0F);
    EXPECT_TRUE(fadeout->m_alpha->isBeingAnimated());
    EXPECT_FALSE(fadeout->done());
    EXPECT_EQ(fadeout->m_alpha->getConfig(), Config::animationTree()->getAnimationPropertyConfig("windowsMove"));

    fadeout->m_alpha->warp();
    EXPECT_FLOAT_EQ(fadeout->alpha(), 0.0F);
    EXPECT_TRUE(fadeout->done());
}

TEST_F(WindowFadeoutSizeChangeUnit, RenderBoxTracksLiveWindowWithMonitorOffsetAndScale) {
    // Monitor at (100, 50), scale 2.0, transformedSize (3840, 2160).
    // Source window box: (300, 200, 400, 300) -> sourcePos = (200, 150).
    const CBox SOURCE_BOX{300, 200, 400, 300};
    auto       win      = createWindow(SOURCE_BOX);
    auto       snapshot = makeShared<CSizeChangeFadeoutFB>();

    auto       fadeout = CWindowFadeout::createForSizeChange(win, snapshot, SOURCE_BOX);
    ASSERT_TRUE(fadeout);

    // At initial box: SCALE = {1, 1}, origin = (300 - 100)*2 - 200*2*1 = 0, (200 - 50)*2 - 150*2*1 = 0, size = 3840x2160.
    const CBox INITIAL_RB = fadeout->renderBox();
    EXPECT_DOUBLE_EQ(INITIAL_RB.x, 0.0);
    EXPECT_DOUBLE_EQ(INITIAL_RB.y, 0.0);
    EXPECT_DOUBLE_EQ(INITIAL_RB.w, 3840.0);
    EXPECT_DOUBLE_EQ(INITIAL_RB.h, 2160.0);

    // Move and stretch live window to (200, 100, 800, 600) -> SCALE = {2.0, 2.0}.
    // Expected:
    //   x = (200 - 100)*2 - (200*2)*2 = 200 - 800 = -600
    //   y = (100 - 50)*2  - (150*2)*2 = 100 - 600 = -500
    //   w = 3840 * 2 = 7680, h = 2160 * 2 = 4320
    win->positionAnimation()->setValueAndWarp({200, 100});
    win->sizeAnimation()->setValueAndWarp({800, 600});

    const CBox SCALED_RB = fadeout->renderBox();
    EXPECT_DOUBLE_EQ(SCALED_RB.x, -600.0);
    EXPECT_DOUBLE_EQ(SCALED_RB.y, -500.0);
    EXPECT_DOUBLE_EQ(SCALED_RB.w, 7680.0);
    EXPECT_DOUBLE_EQ(SCALED_RB.h, 4320.0);

    // Size-change ghosts sit directly over the live window, which already renders its own blur.
    const auto FX = fadeout->effects();
    EXPECT_FALSE(FX.preBlur.has_value());

    // If weak window reference expires, renderBox() falls back safely to stored m_realPosition/m_realSize.
    fadeout->m_window.reset();
    EXPECT_EQ(fadeout->followedWindow(), nullptr);
    EXPECT_EQ(fadeout->renderBox(), INITIAL_RB);
}

TEST_F(WindowFadeoutSizeChangeUnit, WorkspaceCaptureScenesReturnNullFramebuffer) {
    const CBox SOURCE_BOX{200, 150, 400, 300};
    auto       win      = createWindow(SOURCE_BOX);
    auto       snapshot = makeShared<CSizeChangeFadeoutFB>();

    auto       fadeout = CWindowFadeout::createForSizeChange(win, snapshot, SOURCE_BOX);
    ASSERT_TRUE(fadeout);

    EXPECT_EQ(fadeout->framebuffer(eSceneMode::MONITOR), snapshot);
    EXPECT_EQ(fadeout->framebuffer(eSceneMode::WORKSPACE_WINDOWS), nullptr);
    EXPECT_EQ(fadeout->framebuffer(eSceneMode::WORKSPACE_WITH_SHELL), nullptr);
}

TEST_F(WindowFadeoutSizeChangeUnit, CancelClearsImmediatelyAndRemovesFromFadingOutState) {
    Config::animationTree()->setConfigForNode("windowsMove", true, 10.F, "default");
    const CBox SOURCE_BOX{200, 150, 400, 300};
    auto       win      = createWindow(SOURCE_BOX);
    auto       snapshot = makeShared<CSizeChangeFadeoutFB>();

    auto       fadeout = CWindowFadeout::createForSizeChange(win, snapshot, SOURCE_BOX);
    ASSERT_TRUE(fadeout);
    Desktop::fadingOutState()->add(fadeout);
    ASSERT_EQ(Desktop::fadingOutState()->fadeouts().size(), 1U);

    fadeout->startSizeChange();
    EXPECT_TRUE(fadeout->m_alpha->isBeingAnimated());
    EXPECT_FALSE(fadeout->done());

    fadeout->cancel();
    EXPECT_FLOAT_EQ(fadeout->alpha(), 0.0F);
    EXPECT_TRUE(fadeout->done());
    EXPECT_FALSE(fadeout->m_alpha->isBeingAnimated());
    EXPECT_EQ(fadeout->followedWindow(), nullptr);
    EXPECT_TRUE(Desktop::fadingOutState()->fadeouts().empty());

    // Idempotent second cancel is safe.
    fadeout->cancel();
    EXPECT_TRUE(fadeout->done());
}

TEST_F(WindowFadeoutSizeChangeUnit, TightSnapshotRenderBoxMapsWindowToExactScreenCoordinates) {
    // Monitor at (100, 50), scale 2.0, size (1920, 1080), transformedSize (3840, 2160).
    // Source window box: (300, 200, 400, 300) -> monitor-local (200, 150, 400, 300).
    // Tight snapshot covers monitor-local logical box (180, 130, 440, 340).
    const CBox SOURCE_BOX{300, 200, 400, 300};
    auto       win                 = createWindow(SOURCE_BOX);
    auto       snapshot            = makeShared<CSizeChangeFadeoutFB>();
    snapshot->m_snapshotLogicalBox = CBox{180, 130, 440, 340};

    auto fadeout = CWindowFadeout::createForSizeChange(win, snapshot, SOURCE_BOX);
    ASSERT_TRUE(fadeout);

    // At initial box (SCALE = 1, 1):
    //   x = (200 - (200 - 180) * 1) * 2 = 360
    //   y = (150 - (150 - 130) * 1) * 2 = 260
    //   w = 440 * 2 = 880, h = 340 * 2 = 680
    const CBox INITIAL_RB = fadeout->renderBox(eSceneMode::MONITOR);
    EXPECT_DOUBLE_EQ(INITIAL_RB.x, 360.0);
    EXPECT_DOUBLE_EQ(INITIAL_RB.y, 260.0);
    EXPECT_DOUBLE_EQ(INITIAL_RB.w, 880.0);
    EXPECT_DOUBLE_EQ(INITIAL_RB.h, 680.0);

    // Move and scale live window to (200, 100, 800, 600) -> monitor-local (100, 50), SCALE = (2, 2).
    // Window top-left in snapshot UV is u = (200 - 180) / 440, v = (150 - 130) / 340.
    // On screen, u must land at 100 * 2 = 200 and v must land at 50 * 2 = 100.
    win->positionAnimation()->setValueAndWarp({200, 100});
    win->sizeAnimation()->setValueAndWarp({800, 600});

    const CBox   SCALED_RB = fadeout->renderBox(eSceneMode::MONITOR);
    const double u0        = (200.0 - 180.0) / 440.0;
    const double v0        = (150.0 - 130.0) / 340.0;
    const double u1        = (200.0 + 400.0 - 180.0) / 440.0;
    const double v1        = (150.0 + 300.0 - 130.0) / 340.0;
    EXPECT_NEAR(SCALED_RB.x + u0 * SCALED_RB.w, 200.0, 1e-6);
    EXPECT_NEAR(SCALED_RB.y + v0 * SCALED_RB.h, 100.0, 1e-6);
    EXPECT_NEAR(SCALED_RB.x + u1 * SCALED_RB.w, 1800.0, 1e-6);
    EXPECT_NEAR(SCALED_RB.y + v1 * SCALED_RB.h, 1300.0, 1e-6);
}

TEST_F(WindowFadeoutSizeChangeUnit, TightSnapshotGeometryClampsAndRespectsDownscaleCap) {
    // Small floating dialog on 4K (1920x1080 logical @ 2x -> 3840x2160 px): stays tight and 1:1.
    const auto dialog = computeWindowSnapshotGeometry(CBox{200, 150, 400, 300}, {1920, 1080}, {3840, 2160}, 2.0, true);
    EXPECT_TRUE(dialog.tight);
    EXPECT_FLOAT_EQ(dialog.snapScale, 1.0F);
    EXPECT_DOUBLE_EQ(dialog.pixelBox.x, 392.0);
    EXPECT_DOUBLE_EQ(dialog.pixelBox.y, 292.0);
    EXPECT_DOUBLE_EQ(dialog.pixelBox.w, 816.0);
    EXPECT_DOUBLE_EQ(dialog.pixelBox.h, 616.0);
    EXPECT_EQ(dialog.fbSize, dialog.pixelBox.size());
    EXPECT_DOUBLE_EQ(dialog.logicalBox.x, 196.0);
    EXPECT_DOUBLE_EQ(dialog.logicalBox.y, 146.0);
    EXPECT_DOUBLE_EQ(dialog.logicalBox.w, 408.0);
    EXPECT_DOUBLE_EQ(dialog.logicalBox.h, 308.0);

    // Partially off-screen floating window clamps cleanly to monitor bounds.
    const auto clamped = computeWindowSnapshotGeometry(CBox{-50, 900, 300, 300}, {1920, 1080}, {3840, 2160}, 2.0, true);
    EXPECT_TRUE(clamped.tight);
    EXPECT_DOUBLE_EQ(clamped.pixelBox.x, 0.0);
    EXPECT_DOUBLE_EQ(clamped.pixelBox.y, 1792.0);
    EXPECT_DOUBLE_EQ(clamped.pixelBox.x + clamped.pixelBox.w, 508.0);
    EXPECT_DOUBLE_EQ(clamped.pixelBox.y + clamped.pixelBox.h, 2160.0);

    // Full-4K window falls back to non-tight and applies half-scale cap when allowed.
    const auto full = computeWindowSnapshotGeometry(CBox{0, 0, 1920, 1080}, {1920, 1080}, {3840, 2160}, 2.0, true);
    EXPECT_FALSE(full.tight);
    EXPECT_FLOAT_EQ(full.snapScale, 0.5F);
    EXPECT_EQ(full.fbSize, (Vector2D{1920, 1080}));

    // Empty box falls back safely to full monitor.
    const auto empty = computeWindowSnapshotGeometry(CBox{100, 100, 0, 0}, {1920, 1080}, {1920, 1080}, 1.0, true);
    EXPECT_FALSE(empty.tight);
    EXPECT_EQ(empty.fbSize, (Vector2D{1920, 1080}));
}

TEST_F(WindowFadeoutSizeChangeUnit, CloseRetainsDecorationExtentsThroughUnmapDamageAndFadeout) {
    // Reproduce DP-1 (3840x2160 @ 1.5x -> 2560x1440 logical) with a 1280x800 floating window
    // carrying a 28px top titlebar, 1px border, and 18px drop shadow (offset 0, 4).
    m_monitor->m_position        = {0, 0};
    m_monitor->m_scale           = 1.5F;
    m_monitor->m_size            = {2560, 1440};
    m_monitor->m_pixelSize       = {3840, 2160};
    m_monitor->m_transformedSize = {3840, 2160};
    m_monitor->m_damage.setSize(m_monitor->m_transformedSize);
    m_monitor->m_damage.beginTransaction().commit();
    Event::bus()->m_events.monitor.added.emit(m_monitor);

    const CBox WIN_BOX{640, 320, 1280, 800};
    auto       win = createWindow(WIN_BOX);
    Event::bus()->m_events.window.open.emit(win);

    // Sticky top titlebar (28px, part of main window) + absolute drop shadow (20px sides, 48px top, 24px bottom).
    SDecorationPositioningInfo titleInfo;
    titleInfo.policy         = DECORATION_POSITION_STICKY;
    titleInfo.priority       = 10005;
    titleInfo.edges          = DECORATION_EDGE_TOP;
    titleInfo.reserved       = true;
    titleInfo.desiredExtents = {{0.0, 28.0}, {0.0, 0.0}};
    win->presentation().addDecoration(makeShared<CTestStubDecoration>(win, titleInfo, DECORATION_PART_OF_MAIN_WINDOW | DECORATION_INSIDE_BORDER));

    SDecorationPositioningInfo shadowInfo;
    shadowInfo.policy         = DECORATION_POSITION_ABSOLUTE;
    shadowInfo.edges          = DECORATION_EDGE_TOP | DECORATION_EDGE_BOTTOM | DECORATION_EDGE_LEFT | DECORATION_EDGE_RIGHT;
    shadowInfo.desiredExtents = {{20.0, 48.0}, {20.0, 24.0}};
    win->presentation().addDecoration(makeShared<CTestStubDecoration>(win, shadowInfo, DECORATION_NON_SOLID));
    Render::decorationPositioner()->onWindowUpdate(win);

    const SBoxExtents BEFORE_CLOSE = win->getFullWindowExtents();
    ASSERT_GE(BEFORE_CLOSE.topLeft.x, 20.0);
    ASSERT_GE(BEFORE_CLOSE.topLeft.y, 48.0);
    ASSERT_GE(BEFORE_CLOSE.bottomRight.x, 20.0);
    ASSERT_GE(BEFORE_CLOSE.bottomRight.y, 24.0);

    // Emit window.close (as CWindow::unmapWindow() does BEFORE captureCloseSnapshots, Damage::window, and CWindowFadeout::create).
    Event::bus()->m_events.window.close.emit(win);

    // Cached decoration extents and included-deco box MUST survive window.close until onWindowUnmap().
    const SBoxExtents AFTER_CLOSE = win->getFullWindowExtents();
    EXPECT_DOUBLE_EQ(AFTER_CLOSE.topLeft.x, BEFORE_CLOSE.topLeft.x);
    EXPECT_DOUBLE_EQ(AFTER_CLOSE.topLeft.y, BEFORE_CLOSE.topLeft.y);
    EXPECT_DOUBLE_EQ(AFTER_CLOSE.bottomRight.x, BEFORE_CLOSE.bottomRight.x);
    EXPECT_DOUBLE_EQ(AFTER_CLOSE.bottomRight.y, BEFORE_CLOSE.bottomRight.y);

    const CBox INCLUDED_BOX = Render::decorationPositioner()->getBoxWithIncludedDecos(win);
    EXPECT_LE(INCLUDED_BOX.y, WIN_BOX.y - 28.0);

    // Unmap damage must cover the entire shadow + titlebar + border region in device pixels.
    m_monitor->m_damage.beginTransaction().commit();
    Monitor::Damage::window(win, true);
    const CRegion UNMAP_DAMAGE = m_monitor->m_damage.getBufferDamage(1);
    const CBox    EXPECTED_PX  = Render::pixelBoxForLogical({WIN_BOX.x - 20.0, WIN_BOX.y - 48.0, WIN_BOX.w + 40.0, WIN_BOX.h + 72.0}, 1.5);
    EXPECT_TRUE(CRegion{EXPECTED_PX}.subtract(UNMAP_DAMAGE).empty());

    // Fadeout created after m_isMapped = false must still inherit full decoration extents and damage them.
    win->m_isMapped = false;
    auto snapshot   = makeShared<CSizeChangeFadeoutFB>();
    m_monitor->m_damage.beginTransaction().commit();
    auto fadeout = CWindowFadeout::create(win, snapshot, 1.0F);
    ASSERT_TRUE(fadeout);
    const CRegion FADEOUT_DAMAGE = m_monitor->m_damage.getBufferDamage(1);
    EXPECT_TRUE(CRegion{EXPECTED_PX}.subtract(FADEOUT_DAMAGE).empty());

    // After CWindow::onUnmap() calls onWindowUnmap(), cached extents are released cleanly.
    Render::decorationPositioner()->onWindowUnmap(win);
    const SBoxExtents AFTER_UNMAP = Render::decorationPositioner()->getWindowDecorationExtents(win);
    EXPECT_EQ(AFTER_UNMAP, (SBoxExtents{{0.0, 0.0}, {0.0, 0.0}}));

    // Safety net: window.destroy also clears any remaining entry if unmap was bypassed.
    win->m_isMapped = true;
    Event::bus()->m_events.window.open.emit(win);
    Render::decorationPositioner()->onWindowUpdate(win);
    ASSERT_GE(Render::decorationPositioner()->getWindowDecorationExtents(win).topLeft.y, 48.0);
    Event::bus()->m_events.window.destroy.emit(win);
    EXPECT_EQ(Render::decorationPositioner()->getWindowDecorationExtents(win), (SBoxExtents{{0.0, 0.0}, {0.0, 0.0}}));
}

TEST_F(WindowFadeoutSizeChangeUnit, FadeoutDamageCoversSnapshotLogicalBoxBeyondDecorationExtents) {
    m_monitor->m_position        = {0, 0};
    m_monitor->m_scale           = 1.5F;
    m_monitor->m_size            = {2560, 1440};
    m_monitor->m_pixelSize       = {3840, 2160};
    m_monitor->m_transformedSize = {3840, 2160};
    m_monitor->m_damage.setSize(m_monitor->m_transformedSize);
    Event::bus()->m_events.monitor.added.emit(m_monitor);

    const CBox WIN_BOX{640, 320, 1280, 800};
    auto       win                 = createWindow(WIN_BOX);
    auto       snapshot            = makeShared<CSizeChangeFadeoutFB>();
    snapshot->m_snapshotLogicalBox = CBox{WIN_BOX.x - 32.0, WIN_BOX.y - 60.0, WIN_BOX.w + 64.0, WIN_BOX.h + 96.0};

    m_monitor->m_damage.beginTransaction().commit();
    auto fadeout = CWindowFadeout::create(win, snapshot, 1.0F);
    ASSERT_TRUE(fadeout);

    const CBox    RENDERED_PX = fadeout->renderBox();
    const CRegion DAMAGE      = m_monitor->m_damage.getBufferDamage(1);
    EXPECT_TRUE(CRegion{Render::pixelBoxForLogical(RENDERED_PX, 1.0)}.subtract(DAMAGE).empty());
}

TEST_F(WindowFadeoutSizeChangeUnit, FractionalScaleDamageBoxNeverUnderCoversEdges) {
    m_monitor->m_position        = {0, 0};
    m_monitor->m_scale           = 1.5F;
    m_monitor->m_size            = {2560, 1440};
    m_monitor->m_pixelSize       = {3840, 2160};
    m_monitor->m_transformedSize = {3840, 2160};
    m_monitor->m_damage.setSize(m_monitor->m_transformedSize);
    Event::bus()->m_events.monitor.added.emit(m_monitor);

    for (const CBox& logicalBox : {CBox{100.33, 50.33, 100.33, 50.33}, CBox{100.5, 50.5, 100.0, 50.0}, CBox{100.67, 50.67, 100.67, 50.67}}) {
        m_monitor->m_damage.beginTransaction().commit();
        Monitor::Damage::box(logicalBox);
        const CRegion DAMAGE      = m_monitor->m_damage.getBufferDamage(1);
        const CBox    EXPECTED_PX = Render::pixelBoxForLogical(logicalBox, 1.5);
        EXPECT_TRUE(CRegion{EXPECTED_PX}.subtract(DAMAGE).empty());
    }
}
