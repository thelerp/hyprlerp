#include <includes.hpp>
#include <gtest/gtest.h>
#include <sys/socket.h>

#define private public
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
#include <desktop/state/FocusState.hpp>
#include <desktop/state/GlobalWindowController.hpp>
#include <desktop/state/WindowState.hpp>
#include <desktop/view/WLSurface.hpp>
#include <desktop/view/window/WindowBackend.hpp>
#include <event/EventBus.hpp>
#include <layout/LayoutManager.hpp>
#include <layout/target/Target.hpp>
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

using namespace Desktop::View;
using namespace Hyprutils::OS;
using namespace Render;

namespace {
    class CMinimizeTestOutput : public Aquamarine::IOutput {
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

    class CMinimizeTestBackend : public TestMocks::CStubWindowBackend {
      public:
        explicit CMinimizeTestBackend(eBackendType backendType = eBackendType::WINDOW_BACKEND_WAYLAND, SP<CWLSurfaceResource> surf = nullptr) :
            m_type(backendType), m_surface(std::move(surf)) {}

        bool isMapped() const override {
            return m_mapped;
        }
        eBackendType type() const override {
            return m_type;
        }
        pid_t pid() const override {
            return 4242;
        }
        SP<CWLSurfaceResource> surface() const override {
            return m_surface;
        }
        SBackendClientID clientID() const override {
            return {.type = m_type, .id = 1};
        }
        bool setSuspended(bool suspended) override {
            m_suspended = suspended;
            return true;
        }
        void setMinimized(bool minimized) override {
            m_minimizedCalls.push_back(minimized);
        }

        eBackendType           m_type      = eBackendType::WINDOW_BACKEND_WAYLAND;
        bool                   m_mapped    = true;
        bool                   m_suspended = false;
        SP<CWLSurfaceResource> m_surface;
        std::vector<bool>      m_minimizedCalls;
    };

    using CMinimizeTestRenderer = TestMocks::CNullRenderer;

    class CWindowMinimizeTest : public ::testing::Test {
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

            m_previousCompositor      = std::move(Core::compositor());
            m_previousEventLoop       = std::move(EventLoop::mgr());
            m_previousSocket2         = std::move(IPC::Socket2::sock());
            m_previousRenderer        = std::move(Render::renderer());
            m_previousDecoPositioner  = std::move(Render::decorationPositioner());
            m_previousWindows         = std::move(Desktop::windowState());
            m_previousEventBus        = std::move(Event::bus());
            m_previousWatcher         = std::move(Config::watcher());
            m_previousConfig          = std::move(Config::mgr());
            m_previousAnimations      = std::move(Animation::mgr());
            m_previousTree            = std::move(Config::animationTree());
            m_previousWorkspaceRules  = std::move(Config::workspaceRuleMgr());
            m_previousLayout          = std::move(Layout::mgr());
            m_previousSeatMgr         = std::move(Seat::mgr());
            m_previousInputMgr        = std::move(Input::mgr());
            m_previousSessionLockMgr  = std::move(SessionLock::mgr());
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
            m_previousPointerMgr                   = std::move(Pointer::mgr());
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
            Render::renderer()             = makeUnique<CMinimizeTestRenderer>();

            PROTO::presentation    = makeUnique<CPresentationProtocol>(&wp_presentation_interface, 2, "win-min-presentation");
            PROTO::compositor      = makeUnique<CWLCompositorProtocol>(&wl_compositor_interface, 6, "win-min-compositor");
            PROTO::xdgShell        = makeUnique<CXDGShellProtocol>(&xdg_wm_base_interface, 6, "win-min-xdg");
            PROTO::seat            = makeUnique<CWLSeatProtocol>(&wl_seat_interface, 9, "win-min-seat");
            PROTO::cursorShape     = makeUnique<CCursorShapeProtocol>(&wp_cursor_shape_manager_v1_interface, 2, "win-min-cursor-shape");
            PROTO::idleInhibit     = makeUnique<CIdleInhibitProtocol>(&zwp_idle_inhibit_manager_v1_interface, 1, "win-min-idle-inhibit");
            PROTO::idle            = makeUnique<CIdleNotifyProtocol>(&ext_idle_notifier_v1_interface, 2, "win-min-idle");
            PROTO::sessionLock     = makeUnique<CSessionLockProtocol>(&ext_session_lock_manager_v1_interface, 1, "win-min-session-lock");
            PROTO::virtualKeyboard = makeUnique<CVirtualKeyboardProtocol>(&zwp_virtual_keyboard_manager_v1_interface, 1, "win-min-vkb");
            PROTO::virtualPointer  = makeUnique<CVirtualPointerProtocol>(&zwlr_virtual_pointer_manager_v1_interface, 2, "win-min-vp");
            PROTO::textInputV1     = makeUnique<CTextInputV1Protocol>(&zwp_text_input_manager_v1_interface, 1, "win-min-ti1");
            PROTO::textInputV3     = makeUnique<CTextInputV3Protocol>(&zwp_text_input_manager_v3_interface, 1, "win-min-ti3");
            PROTO::ime             = makeUnique<CInputMethodV2Protocol>(&zwp_input_method_manager_v2_interface, 1, "win-min-ime");

            Seat::mgr()        = makeUnique<Seat::CSeatManager>();
            Input::mgr()       = makeUnique<Input::CInputManager>();
            SessionLock::mgr() = makeUnique<SessionLock::CSessionLockManager>();
            Pointer::mgr()     = makeUnique<Pointer::CPointerManager>();

            auto output            = makeShared<CMinimizeTestOutput>();
            output->name           = "min-test-mon";
            m_monitor              = makeShared<Monitor::CMonitor>(output);
            m_monitor->m_self      = m_monitor;
            m_monitor->m_position  = {100, 50};
            m_monitor->m_size      = {1920, 1080};
            m_monitor->m_pixelSize = m_monitor->m_transformedSize = {1920, 1080};
            m_monitor->m_reservedArea                             = {40, 20, 30, 10};

            m_workspace = Workspace::CRegularWorkspace::create(Workspace::SWorkspaceNumberedID{1}, m_monitor, "1");
            ASSERT_TRUE(m_workspace);
            m_workspace->setVisible(true);
        }

        void TearDown() override {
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
            IPC::Socket2::sock()   = std::move(m_previousSocket2);
            EventLoop::mgr()       = std::move(m_previousEventLoop);
            Core::compositor()     = std::move(m_previousCompositor);
            Desktop::windowState() = std::move(m_previousWindows);
            Event::bus()           = std::move(m_previousEventBus);
        }

        SP<CWLSurfaceResource> createSurface() {
            auto surf    = makeShared<CWLSurfaceResource>(makeShared<CWlSurface>(m_client, 6, m_nextID++));
            surf->m_self = surf;
            return surf;
        }

        PHLWINDOW createTestWindow(eBackendType type, CMinimizeTestBackend** outBackend = nullptr, SP<CWLSurfaceResource> surf = nullptr) {
            auto  backendPtr = makeUnique<CMinimizeTestBackend>(type, std::move(surf));
            auto* raw        = backendPtr.get();
            auto  win        = CWindow::create(std::move(backendPtr));
            Desktop::windowState()->removeSafe(win);
            win->m_isMapped  = true;
            win->m_workspace = m_workspace;
            win->m_monitor   = m_monitor;
            m_windows.emplace_back(win);
            if (outBackend)
                *outBackend = raw;
            return win;
        }

        std::unique_ptr<wl_display, decltype(&wl_display_destroy)> m_display{nullptr, wl_display_destroy};
        CFileDescriptor                                            m_socket;
        wl_client*                                                 m_client = nullptr;
        uint32_t                                                   m_nextID = 2;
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

TEST_F(CWindowMinimizeTest, MinimizeTargetBoxNullMonitorReturnsEmpty) {
    auto win = createTestWindow(eBackendType::WINDOW_BACKEND_WAYLAND);
    win->m_monitor.reset();

    const CBox BOX = win->minimizeTargetBox();
    EXPECT_TRUE(BOX.empty());
    EXPECT_EQ(BOX, CBox(0, 0, 0, 0));
}

TEST_F(CWindowMinimizeTest, MinimizeTargetBoxFallbackAndNonPositiveReset) {
    auto win = createTestWindow(eBackendType::WINDOW_BACKEND_WAYLAND);

    // Work area is {140, 70, 1850, 1050} (logicalBox {100, 50, 1920, 1080} minus {left=40, top=20, right=30, bottom=10}).
    const auto AREA = m_monitor->logicalBoxMinusReserved();
    const CBox WANT{AREA.x + (AREA.w - 64.0) / 2.0, AREA.y + AREA.h - 32.0, 64.0, 32.0};
    EXPECT_EQ(win->minimizeTargetBox(), WANT);

    auto dockSurf = createSurface();
    auto dockWin  = createTestWindow(eBackendType::WINDOW_BACKEND_WAYLAND, nullptr, dockSurf);
    dockWin->positionAnimation()->setValueAndWarp({300, 900});
    dockWin->sizeAnimation()->setValueAndWarp({200, 80});

    // Valid rectangle overrides fallback.
    win->setMinimizeRectangle(dockSurf, {10, 20, 30, 15});
    EXPECT_EQ(win->minimizeTargetBox(), CBox(310, 920, 30, 15));

    // Zero or negative width/height clears stored rectangle and restores fallback.
    win->setMinimizeRectangle(dockSurf, {10, 20, 0, 15});
    EXPECT_EQ(win->minimizeTargetBox(), WANT);

    win->setMinimizeRectangle(dockSurf, {10, 20, 30, 15});
    EXPECT_EQ(win->minimizeTargetBox(), CBox(310, 920, 30, 15));
    win->setMinimizeRectangle(dockSurf, {10, 20, -5, 15});
    EXPECT_EQ(win->minimizeTargetBox(), WANT);

    win->setMinimizeRectangle(dockSurf, {10, 20, 30, 0});
    EXPECT_EQ(win->minimizeTargetBox(), WANT);

    win->setMinimizeRectangle(dockSurf, {10, 20, 30, -1});
    EXPECT_EQ(win->minimizeTargetBox(), WANT);

    // Null surface also clears stored rectangle.
    win->setMinimizeRectangle(dockSurf, {10, 20, 30, 15});
    win->setMinimizeRectangle(nullptr, {10, 20, 30, 15});
    EXPECT_EQ(win->minimizeTargetBox(), WANT);
}

TEST_F(CWindowMinimizeTest, MinimizeTargetBoxClampsToMonitorAndCachesUnmappedOrigin) {
    auto win      = createTestWindow(eBackendType::WINDOW_BACKEND_WAYLAND);
    auto dockSurf = createSurface();
    auto dockWin  = createTestWindow(eBackendType::WINDOW_BACKEND_WAYLAND, nullptr, dockSurf);
    dockWin->positionAnimation()->setValueAndWarp({200, 100});
    dockWin->sizeAnimation()->setValueAndWarp({200, 80});

    const auto MON = m_monitor->logicalBox(); // {100, 50, 1920, 1080}

    // Below and right of monitor: clamped to bottom-right inside monitor.
    win->setMinimizeRectangle(dockSurf, {5000, 5000, 40, 25});
    EXPECT_EQ(win->minimizeTargetBox(), CBox(MON.x + MON.w - 40, MON.y + MON.h - 25, 40, 25));

    // Above and left of monitor: clamped to top-left inside monitor.
    win->setMinimizeRectangle(dockSurf, {-500, -500, 40, 25});
    EXPECT_EQ(win->minimizeTargetBox(), CBox(MON.x, MON.y, 40, 25));

    // Larger than monitor: clamped to monitor dimensions at monitor origin.
    win->setMinimizeRectangle(dockSurf, {50, 50, 3000, 2000});
    EXPECT_EQ(win->minimizeTargetBox(), MON);

    // Cached global box survives dock surface unmap.
    win->setMinimizeRectangle(dockSurf, {10, 20, 30, 15});
    EXPECT_EQ(win->minimizeTargetBox(), CBox(210, 120, 30, 15));
    dockWin->m_isMapped = false;
    EXPECT_EQ(win->minimizeTargetBox(), CBox(210, 120, 30, 15));
}

TEST_F(CWindowMinimizeTest, X11OnUpdateStateAndSetMinimizedRoundTrip) {
    CMinimizeTestBackend* backend = nullptr;
    auto                  win     = createTestWindow(eBackendType::WINDOW_BACKEND_X11, &backend);
    ASSERT_NE(backend, nullptr);
    win->m_monitor.reset();

    std::vector<std::pair<PHLWINDOW, bool>> events;
    auto                                    listener = Event::bus()->m_events.window.minimize.listen([&events](PHLWINDOW w, bool minimized) { events.emplace_back(w, minimized); });

    // Unmapped guard: state request while unmapped is a no-op.
    win->m_isMapped = false;
    backend->m_events.stateRequest.emit({.minimized = true});
    EXPECT_FALSE(win->isMinimized());
    EXPECT_TRUE(backend->m_minimizedCalls.empty());
    EXPECT_TRUE(events.empty());

    // Mapped X11 iconify request drives CWindow::setMinimized(true), updates isHidden, and syncs backend.
    win->m_isMapped = true;
    backend->m_events.stateRequest.emit({.minimized = true});
    EXPECT_TRUE(win->isMinimized());
    EXPECT_TRUE(win->isHidden());
    EXPECT_TRUE(backend->m_suspended);
    ASSERT_EQ(backend->m_minimizedCalls.size(), 1U);
    EXPECT_TRUE(backend->m_minimizedCalls[0]);
    ASSERT_EQ(events.size(), 1U);
    EXPECT_EQ(events[0].first, win);
    EXPECT_TRUE(events[0].second);

    // Duplicate minimize request is idempotent.
    backend->m_events.stateRequest.emit({.minimized = true});
    EXPECT_EQ(backend->m_minimizedCalls.size(), 1U);
    EXPECT_EQ(events.size(), 1U);

    // NormalState / _NET_WM_STATE_HIDDEN removal restores and syncs backend.
    backend->m_events.stateRequest.emit({.minimized = false});
    EXPECT_FALSE(win->isMinimized());
    EXPECT_FALSE(win->isHidden());
    EXPECT_FALSE(backend->m_suspended);
    ASSERT_EQ(backend->m_minimizedCalls.size(), 2U);
    EXPECT_FALSE(backend->m_minimizedCalls[1]);
    ASSERT_EQ(events.size(), 2U);
    EXPECT_EQ(events[1].first, win);
    EXPECT_FALSE(events[1].second);

    // Activating a minimized X11 window (e.g. _NET_ACTIVE_WINDOW) unminimizes it and syncs backend.
    backend->m_events.stateRequest.emit({.minimized = true});
    EXPECT_TRUE(win->isMinimized());
    win->activate(true);
    EXPECT_FALSE(win->isMinimized());
    ASSERT_EQ(events.size(), 4U);
    EXPECT_TRUE(events[2].second);
    EXPECT_FALSE(events[3].second);
    ASSERT_GE(backend->m_minimizedCalls.size(), 4U);
    EXPECT_FALSE(backend->m_minimizedCalls.back());
}
