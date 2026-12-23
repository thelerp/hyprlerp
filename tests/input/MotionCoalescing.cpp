#include <includes.hpp>
#include <gtest/gtest.h>

#define private   public
#define protected public
#include <desktop/view/window/Window.hpp>
#include <pointer/PointerManager.hpp>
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
#include <config/shared/monitor/MonitorRuleManager.hpp>
#include <config/shared/workspace/WorkspaceRuleManager.hpp>
#include <desktop/state/FocusState.hpp>
#include <desktop/state/WindowState.hpp>
#include <devices/IPointer.hpp>
#include <event/EventBus.hpp>
#include <eventLoop/EventLoopManager.hpp>
#include <fullscreen/FullscreenController.hpp>
#include <input/InputManager.hpp>
#include <ipc/s2/S2.hpp>
#include <layout/LayoutManager.hpp>
#include <layout/algorithm/Algorithm.hpp>
#include <layout/algorithm/TiledAlgorithm.hpp>
#include <layout/algorithm/floating/default/DefaultFloatingAlgorithm.hpp>
#include <layout/space/Space.hpp>
#include <layout/target/WindowTarget.hpp>
#include <output/Monitor.hpp>
#include <protocols/CursorShape.hpp>
#include <protocols/IdleInhibit.hpp>
#include <protocols/IdleNotify.hpp>
#include <protocols/InputMethodV2.hpp>
#include <protocols/PresentationTime.hpp>
#include <protocols/RelativePointer.hpp>
#include <protocols/SessionLock.hpp>
#include <protocols/TextInputV1.hpp>
#include <protocols/TextInputV3.hpp>
#include <protocols/VirtualKeyboard.hpp>
#include <protocols/VirtualPointer.hpp>
#include <protocols/XDGShell.hpp>
#include <protocols/core/Compositor.hpp>
#include <protocols/core/DataDevice.hpp>
#include <protocols/core/Seat.hpp>
#include <render/Renderer.hpp>
#include <render/decorations/DecorationPositioner.hpp>
#include <seat/SeatManager.hpp>
#include <sessionLock/SessionLockManager.hpp>
#include <workspace/RegularWorkspace.hpp>

#include <aquamarine/buffer/Buffer.hpp>
#include <hyprutils/os/FileDescriptor.hpp>
#include <linux/input-event-codes.h>
#include <relative-pointer-unstable-v1.hpp>
#include <wayland.hpp>

#include <array>
#include <cstdint>
#include <cstring>
#include <memory>
#include <sys/socket.h>
#include <unistd.h>
#include <vector>

using namespace Desktop::View;
using namespace Hyprutils::OS;
using namespace Layout;
using namespace Layout::Floating;

namespace {
    struct SWireMsg {
        uint32_t              objectID = 0;
        uint32_t              opcode   = 0;
        std::vector<uint32_t> payload;
    };

    void sendWire(int sockFd, uint32_t objectID, uint32_t opcode, const std::vector<uint32_t>& payload = {}) {
        std::vector<uint32_t> msg;
        msg.reserve(2 + payload.size());
        const uint32_t sizeBytes = sc<uint32_t>((2 + payload.size()) * sizeof(uint32_t));
        msg.push_back(objectID);
        msg.push_back((sizeBytes << 16) | opcode);
        msg.insert(msg.end(), payload.begin(), payload.end());
        const ssize_t bytes = sc<ssize_t>(msg.size() * sizeof(uint32_t));
        ASSERT_EQ(send(sockFd, msg.data(), bytes, MSG_NOSIGNAL), bytes);
    }

    std::vector<SWireMsg> readWire(int fd) {
        std::vector<uint8_t>      raw;
        std::array<uint8_t, 4096> buf{};
        for (;;) {
            const ssize_t n = recv(fd, buf.data(), buf.size(), MSG_DONTWAIT);
            if (n <= 0)
                break;
            raw.insert(raw.end(), buf.data(), buf.data() + n);
        }

        std::vector<SWireMsg> out;
        size_t                off = 0;
        while (off + 8 <= raw.size()) {
            uint32_t obj = 0, hdr = 0;
            std::memcpy(&obj, raw.data() + off, 4);
            std::memcpy(&hdr, raw.data() + off + 4, 4);
            const uint32_t sizeBytes = hdr >> 16;
            const uint32_t opcode    = hdr & 0xFFFF;
            if (sizeBytes < 8 || off + sizeBytes > raw.size())
                break;
            SWireMsg     m{.objectID = obj, .opcode = opcode};
            const size_t words = (sizeBytes - 8) / 4;
            m.payload.resize(words);
            if (words > 0)
                std::memcpy(m.payload.data(), raw.data() + off + 8, words * 4);
            out.push_back(std::move(m));
            off += sizeBytes;
        }
        return out;
    }

    struct STestClient {
        wl_client*      client = nullptr;
        CFileDescriptor sock;

        void            create(wl_display* display) {
            std::array<int, 2> fds = {-1, -1};
            ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, fds.data()), 0);
            CFileDescriptor server{fds[0]};
            sock   = CFileDescriptor{fds[1]};
            client = wl_client_create(display, server.get());
            ASSERT_NE(client, nullptr);
            server.take();
        }
    };

    class CMotionTestOutput : public Aquamarine::IOutput {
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
        void moveCursor(const Hyprutils::Math::Vector2D& coord, bool /*skipSchedule*/) override {
            ++m_moveCursorCount;
            m_lastMoveCursorPos = coord;
        }

        int      m_moveCursorCount = 0;
        Vector2D m_lastMoveCursorPos;
    };

    class CStubCursorBuffer : public Aquamarine::IBuffer {
      public:
        explicit CStubCursorBuffer(const Vector2D& s) {
            size = s;
        }
        Aquamarine::eBufferCapability caps() override {
            return Aquamarine::BUFFER_CAPABILITY_NONE;
        }
        Aquamarine::eBufferType type() override {
            return Aquamarine::BUFFER_TYPE_MISC;
        }
        void update(const Hyprutils::Math::CRegion&) override {}
        bool isSynchronous() override {
            return true;
        }
        bool good() override {
            return true;
        }
    };

    class CTestPointer : public IPointer {
      public:
        static SP<CTestPointer> create() {
            auto p          = SP<CTestPointer>(new CTestPointer());
            p->m_self       = p;
            p->m_deviceName = "test-pointer";
            return p;
        }

        bool isVirtual() const override {
            return false;
        }

        SP<Aquamarine::IPointer> aq() override {
            return nullptr;
        }
    };

    class CSurfaceStubBackend : public TestMocks::CStubWindowBackend {
      public:
        explicit CSurfaceStubBackend(SP<CWLSurfaceResource> surf) : m_surface(std::move(surf)) {}

        SP<CWLSurfaceResource> surface() const override {
            return m_surface;
        }

        Vector2D reportedSize() const override {
            return {800, 600};
        }

      private:
        SP<CWLSurfaceResource> m_surface;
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

    class CMotionCoalescingTest : public ::testing::Test {
      protected:
        void SetUp() override {
            m_display.reset(wl_display_create());
            ASSERT_TRUE(m_display);

            m_previousCompositor      = std::move(Core::compositor());
            m_previousEventLoop       = std::move(EventLoop::mgr());
            m_previousSocket2         = std::move(IPC::Socket2::sock());
            m_previousRenderer        = std::move(Render::renderer());
            m_previousDecoPositioner  = std::move(Render::decorationPositioner());
            m_previousMonitorState    = std::move(State::monitorState());
            m_previousWindows         = std::move(Desktop::windowState());
            m_previousFocus           = std::move(Desktop::focusState());
            m_previousFullscreen      = std::move(Fullscreen::controller());
            m_previousEventBus        = std::move(Event::bus());
            m_previousWatcher         = std::move(Config::watcher());
            m_previousConfig          = std::move(Config::mgr());
            m_previousAnimations      = std::move(Animation::mgr());
            m_previousTree            = std::move(Config::animationTree());
            m_previousLayout          = std::move(Layout::mgr());
            m_previousMonitorRules    = std::move(Config::monitorRuleMgr());
            m_previousWorkspaceRules  = std::move(Config::workspaceRuleMgr());
            m_previousSeatMgr         = std::move(Seat::mgr());
            m_previousInputMgr        = std::move(Input::mgr());
            m_previousSessionLockMgr  = std::move(SessionLock::mgr());
            m_previousPointerMgr      = std::move(Pointer::mgr());
            m_previousSeat            = std::move(PROTO::seat);
            m_previousData            = std::move(PROTO::data);
            m_previousRelativePointer = std::move(PROTO::relativePointer);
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
            State::monitorState()                  = makeUnique<State::CMonitorStateTracker>();
            Desktop::windowState()                 = makeUnique<Desktop::CWindowState>();
            Desktop::focusState()                  = makeShared<Desktop::CFocusState>();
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

            EventLoop::mgr()               = makeUnique<EventLoop::CEventLoopManager>(m_display.get(), Core::compositor()->m_wlEventLoop);
            IPC::Socket2::sock()           = makeUnique<IPC::Socket2::CSocket2>();
            Config::watcher()              = makeUnique<Config::CConfigWatcher>();
            Config::mgr()                  = makeUnique<Config::Lua::CConfigManager>();
            CConfigValueBase::flushCaches();
            Animation::mgr()               = makeUnique<Animation::CHyprAnimationManager>();
            Config::animationTree()        = makeUnique<Config::CAnimationTreeController>();
            Config::monitorRuleMgr()       = makeUnique<Config::CMonitorRuleManager>();
            Config::workspaceRuleMgr()     = makeUnique<Config::CWorkspaceRuleManager>();
            Layout::mgr()                  = makeUnique<Layout::CLayoutManager>();
            Render::decorationPositioner() = makeUnique<Render::CDecorationPositioner>();
            Render::renderer()             = makeUnique<TestMocks::CNullRenderer>();
            if (Render::renderer()->m_cursorTicker)
                wl_event_source_timer_update(Render::renderer()->m_cursorTicker, 0);

            PROTO::presentation    = makeUnique<CPresentationProtocol>(&wp_presentation_interface, 2, "motion-test-presentation");
            PROTO::compositor      = makeUnique<CWLCompositorProtocol>(&wl_compositor_interface, 6, "motion-test-compositor");
            PROTO::xdgShell        = makeUnique<CXDGShellProtocol>(&xdg_wm_base_interface, 6, "motion-test-shell");
            PROTO::seat            = makeUnique<CWLSeatProtocol>(&wl_seat_interface, 9, "motion-test-seat");
            PROTO::data            = makeUnique<CWLDataDeviceProtocol>(&wl_data_device_manager_interface, 3, "motion-test-data");
            PROTO::relativePointer = makeUnique<CRelativePointerProtocol>(&zwp_relative_pointer_manager_v1_interface, 1, "motion-test-relptr");
            PROTO::cursorShape     = makeUnique<CCursorShapeProtocol>(&wp_cursor_shape_manager_v1_interface, 2, "motion-test-cursor-shape");
            PROTO::idleInhibit     = makeUnique<CIdleInhibitProtocol>(&zwp_idle_inhibit_manager_v1_interface, 1, "motion-test-idle-inhibit");
            PROTO::idle            = makeUnique<CIdleNotifyProtocol>(&ext_idle_notifier_v1_interface, 2, "motion-test-idle");
            PROTO::sessionLock     = makeUnique<CSessionLockProtocol>(&ext_session_lock_manager_v1_interface, 1, "motion-test-session-lock");
            PROTO::virtualKeyboard = makeUnique<CVirtualKeyboardProtocol>(&zwp_virtual_keyboard_manager_v1_interface, 1, "motion-test-vkb");
            PROTO::virtualPointer  = makeUnique<CVirtualPointerProtocol>(&zwlr_virtual_pointer_manager_v1_interface, 2, "motion-test-vp");
            PROTO::textInputV1     = makeUnique<CTextInputV1Protocol>(&zwp_text_input_manager_v1_interface, 1, "motion-test-ti1");
            PROTO::textInputV3     = makeUnique<CTextInputV3Protocol>(&zwp_text_input_manager_v3_interface, 1, "motion-test-ti3");
            PROTO::ime             = makeUnique<CInputMethodV2Protocol>(&zwp_input_method_manager_v2_interface, 1, "motion-test-ime");

            Seat::mgr()        = makeUnique<Seat::CSeatManager>();
            Input::mgr()       = makeUnique<Input::CInputManager>();
            SessionLock::mgr() = makeUnique<SessionLock::CSessionLockManager>();
            Pointer::mgr()     = makeUnique<Pointer::CPointerManager>();

            m_output               = makeShared<CMotionTestOutput>();
            m_output->name         = "motion-mon";
            m_monitor              = makeShared<Monitor::CMonitor>(m_output);
            m_monitor->m_self      = m_monitor;
            m_monitor->m_enabled   = true;
            m_monitor->m_position  = {0, 0};
            m_monitor->m_size      = {1920, 1080};
            m_monitor->m_pixelSize = m_monitor->m_transformedSize = {1920, 1080};
            m_monitor->m_scale     = 1.F;
            State::monitorState()->m_realMonitors.emplace_back(m_monitor);
            State::monitorState()->m_monitors.emplace_back(m_monitor);

            m_workspace = Workspace::CRegularWorkspace::create(Workspace::SWorkspaceNumberedID{1}, m_monitor, "1");
            ASSERT_TRUE(m_workspace);
            m_monitor->m_activeWorkspace = m_workspace;
            m_workspace->setVisible(true);
            m_space = m_workspace->space();
            ASSERT_TRUE(m_space);
            m_space->recheckWorkArea();

            auto tiled    = makeUnique<CNullTiledAlgorithm>();
            auto floating = makeUnique<CDefaultFloatingAlgorithm>();
            m_algo        = CAlgorithm::create(std::move(tiled), std::move(floating), m_space);
            m_space->setAlgorithmProvider(m_algo);

            Event::bus()->m_events.monitor.layoutChanged.emit();

            m_pointer = CTestPointer::create();
            Input::mgr()->newMouse(m_pointer);
            Input::mgr()->updateCapabilities();
        }

        void TearDown() override {
            if (Desktop::windowState())
                Desktop::windowState()->clear();
            m_windows.clear();
            m_pointer.reset();
            m_algo.reset();
            m_space.reset();
            m_workspace.reset();
            m_monitor.reset();
            m_output.reset();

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
            PROTO::relativePointer         = std::move(m_previousRelativePointer);
            PROTO::data                    = std::move(m_previousData);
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
            State::monitorState()    = std::move(m_previousMonitorState);
            m_display.reset();
        }

        void dispatch() {
            ASSERT_EQ(wl_event_loop_dispatch(wl_display_get_event_loop(m_display.get()), 0), 0);
            wl_display_flush_clients(m_display.get());
        }

        std::unique_ptr<wl_display, decltype(&wl_display_destroy)> m_display{nullptr, &wl_display_destroy};
        SP<CMotionTestOutput>                                      m_output;
        PHLMONITOR                                                 m_monitor;
        PHLWORKSPACE                                               m_workspace;
        SP<CSpace>                                                 m_space;
        SP<CAlgorithm>                                             m_algo;
        SP<CTestPointer>                                           m_pointer;
        std::vector<PHLWINDOW>                                     m_windows;

        bool                                                       m_installedGlobals = false;
        UP<Core::CCompositor>                                      m_previousCompositor;
        UP<EventLoop::CEventLoopManager>                           m_previousEventLoop;
        UP<IPC::Socket2::CSocket2>                                 m_previousSocket2;
        UP<Render::IHyprRenderer>                                  m_previousRenderer;
        UP<Render::CDecorationPositioner>                          m_previousDecoPositioner;
        UP<State::CMonitorStateTracker>                            m_previousMonitorState;
        UP<Desktop::CWindowState>                                  m_previousWindows;
        SP<Desktop::CFocusState>                                   m_previousFocus;
        UP<Fullscreen::CFullscreenController>                      m_previousFullscreen;
        UP<Event::CEventBus>                                       m_previousEventBus;
        UP<Config::CConfigWatcher>                                 m_previousWatcher;
        UP<Config::IConfigManager>                                 m_previousConfig;
        UP<Animation::CHyprAnimationManager>                       m_previousAnimations;
        UP<Config::CAnimationTreeController>                       m_previousTree;
        UP<Layout::CLayoutManager>                                 m_previousLayout;
        UP<Config::CMonitorRuleManager>                            m_previousMonitorRules;
        UP<Config::CWorkspaceRuleManager>                          m_previousWorkspaceRules;
        UP<Seat::CSeatManager>                                     m_previousSeatMgr;
        UP<Input::CInputManager>                                   m_previousInputMgr;
        UP<SessionLock::CSessionLockManager>                       m_previousSessionLockMgr;
        UP<Pointer::CPointerManager>                               m_previousPointerMgr;
        UP<CWLSeatProtocol>                                        m_previousSeat;
        UP<CWLDataDeviceProtocol>                                  m_previousData;
        UP<CRelativePointerProtocol>                               m_previousRelativePointer;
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

    TEST_F(CMotionCoalescingTest, CoalescesBurstAndFlushesBeforeButtonPress) {
        Pointer::mgr()->warpTo({100.0, 100.0});
        Input::mgr()->simulateMouseMovement();
        dispatch();

        int  moveEvents     = 0;
        auto moveListener   = Event::bus()->m_events.input.mouse.move.listen([&](Vector2D, Event::SCallbackInfo&) { ++moveEvents; });

        for (int i = 0; i < 10; ++i) {
            Input::mgr()->onMouseMoved(IPointer::SMotionEvent{
                .timeMs  = sc<uint32_t>(100 + i),
                .delta   = {1.5, 2.0},
                .unaccel = {1.5, 2.0},
                .mouse   = true,
                .device  = m_pointer,
            });
        }

        // Motion events in the same dispatch batch stay pending until idle flush.
        EXPECT_EQ(moveEvents, 0);
        EXPECT_NEAR(Pointer::mgr()->position().x, 100.0, 1e-6);
        EXPECT_NEAR(Pointer::mgr()->position().y, 100.0, 1e-6);

        dispatch();

        EXPECT_EQ(moveEvents, 1);
        EXPECT_NEAR(Pointer::mgr()->position().x, 115.0, 1e-6);
        EXPECT_NEAR(Pointer::mgr()->position().y, 120.0, 1e-6);

        // Queue 10 more deltas and press a button before the event loop idles.
        for (int i = 0; i < 10; ++i) {
            Input::mgr()->onMouseMoved(IPointer::SMotionEvent{
                .timeMs  = sc<uint32_t>(200 + i),
                .delta   = {2.5, -1.25},
                .unaccel = {2.5, -1.25},
                .mouse   = true,
                .device  = m_pointer,
            });
        }

        EXPECT_EQ(moveEvents, 1);

        bool     buttonObserved    = false;
        Vector2D posAtButtonPress  = {};
        auto     buttonListener    = Event::bus()->m_events.input.mouse.button.listen([&](IPointer::SButtonEvent, Event::SCallbackInfo&) {
            buttonObserved   = true;
            posAtButtonPress = Pointer::mgr()->position();
        });

        Input::mgr()->onMouseButton(IPointer::SButtonEvent{
                                        .timeMs = 250,
                                        .button = BTN_LEFT,
                                        .state  = WL_POINTER_BUTTON_STATE_PRESSED,
                                        .mouse  = true,
                                    },
                                    m_pointer);

        EXPECT_TRUE(buttonObserved);
        EXPECT_EQ(moveEvents, 2);
        EXPECT_NEAR(posAtButtonPress.x, 140.0, 1e-6);
        EXPECT_NEAR(posAtButtonPress.y, 107.5, 1e-6);

        // Subsequent idle dispatch must not double-flush already-flushed motion.
        dispatch();
        EXPECT_EQ(moveEvents, 2);
    }

    TEST_F(CMotionCoalescingTest, PreservesSubPixelMotionAtWlFixedPrecision) {
        STestClient client;
        ASSERT_NO_FATAL_FAILURE(client.create(m_display.get()));

        SP<CWLSurfaceResource> createdSurface;
        auto                   surfaceListener = PROTO::compositor->m_events.newSurface.listen([&](SP<CWLSurfaceResource> surf) { createdSurface = surf; });

        PROTO::compositor->bindManager(client.client, nullptr, 6, 2);
        PROTO::seat->bindManager(client.client, nullptr, 9, 3);

        // wl_compositor.create_surface(id=4) and wl_seat.get_pointer(id=5)
        ASSERT_NO_FATAL_FAILURE(sendWire(client.sock.get(), 2, 0, {4}));
        ASSERT_NO_FATAL_FAILURE(sendWire(client.sock.get(), 3, 0, {5}));
        dispatch();

        ASSERT_NE(createdSurface, nullptr);
        createdSurface->m_current.size  = {800, 600};
        createdSurface->m_current.input = CRegion{0, 0, 800, 600};
        createdSurface->m_mapped        = true;

        auto window         = CWindow::create(makeUnique<CSurfaceStubBackend>(createdSurface));
        ASSERT_NE(window, nullptr);
        window->m_isMapped  = true;
        window->m_workspace = m_workspace;
        window->m_monitor   = m_monitor;
        window->layoutTarget()->setFloating(true);
        window->layoutTarget()->assignToSpace(m_space);
        window->positionAnimation()->setValueAndWarp({0.0, 0.0});
        window->sizeAnimation()->setValueAndWarp({800.0, 600.0});
        m_windows.emplace_back(window);

        Pointer::mgr()->warpTo({100.0, 100.0});
        Input::mgr()->simulateMouseMovement();
        dispatch();
        (void)readWire(client.sock.get());

        // Deliver four 0.25 px steps across separate event-loop dispatches.
        std::vector<Vector2D> receivedMotions;
        for (int step = 1; step <= 4; ++step) {
            Input::mgr()->onMouseMoved(IPointer::SMotionEvent{
                .timeMs  = sc<uint32_t>(300 + step),
                .delta   = {0.25, 0.25},
                .unaccel = {0.25, 0.25},
                .mouse   = true,
                .device  = m_pointer,
            });
            dispatch();

            for (const auto& msg : readWire(client.sock.get())) {
                if (msg.objectID == 5 && msg.opcode == 2 && msg.payload.size() >= 3) {
                    const auto fx = sc<wl_fixed_t>(msg.payload[1]);
                    const auto fy = sc<wl_fixed_t>(msg.payload[2]);
                    receivedMotions.emplace_back(wl_fixed_to_double(fx), wl_fixed_to_double(fy));
                }
            }
        }

        ASSERT_EQ(receivedMotions.size(), 4U);
        for (size_t i = 0; i < receivedMotions.size(); ++i) {
            const double expected = 100.0 + 0.25 * sc<double>(i + 1);
            EXPECT_NEAR(receivedMotions[i].x, expected, 1.0 / 256.0);
            EXPECT_NEAR(receivedMotions[i].y, expected, 1.0 / 256.0);
        }
    }

    TEST_F(CMotionCoalescingTest, PointerManagerCoalescesMoveCursorPerDispatch) {
        auto cursorBuf = makeShared<CStubCursorBuffer>(Vector2D{24, 24});
        Pointer::mgr()->m_currentCursorImage.pBuffer = cursorBuf;
        Pointer::mgr()->m_currentCursorImage.size    = {24, 24};
        Pointer::mgr()->m_currentCursorImage.scale   = 1.F;

        auto state               = Pointer::mgr()->stateFor(m_monitor);
        state->entered           = true;
        state->hardwareFailed    = false;
        state->cursorFrontBuffer = cursorBuf;

        m_output->m_moveCursorCount = 0;

        for (int i = 1; i <= 10; ++i)
            Pointer::mgr()->warpTo({50.0 + i * 5.0, 60.0 + i * 3.0});

        EXPECT_EQ(m_output->m_moveCursorCount, 0);

        dispatch();

        EXPECT_EQ(m_output->m_moveCursorCount, 1);
        EXPECT_NEAR(m_output->m_lastMoveCursorPos.x, 100.0, 1e-6);
        EXPECT_NEAR(m_output->m_lastMoveCursorPos.y, 90.0, 1e-6);
    }
}
