#include <includes.hpp>
#include <gtest/gtest.h>
#include <chrono>
#include <sys/socket.h>
#include <thread>

#define private   public
#define protected public
#include <desktop/state/WindowFadeout.hpp>
#include <desktop/view/window/Window.hpp>
#include <layout/space/Space.hpp>
#include <layout/supplementary/DragController.hpp>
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
#include <desktop/state/FadingOutState.hpp>
#include <desktop/state/FocusState.hpp>
#include <desktop/state/WindowState.hpp>
#include <desktop/view/Popup.hpp>
#include <desktop/view/Subsurface.hpp>
#include <desktop/view/window/WaylandBackend.hpp>
#include <desktop/view/window/WindowBackend.hpp>
#include <desktop/view/window/WindowPresentation.hpp>
#include <event/EventBus.hpp>
#include <layout/LayoutManager.hpp>
#include <layout/algorithm/Algorithm.hpp>
#include <layout/algorithm/TiledAlgorithm.hpp>
#include <layout/algorithm/floating/default/DefaultFloatingAlgorithm.hpp>
#include <layout/space/Space.hpp>
#include <anr/ANRManager.hpp>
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
#include <state/MonitorState.hpp>
#include <workspace/RegularWorkspace.hpp>

using namespace Desktop::View;
using namespace Fullscreen;
using namespace Hyprutils::OS;
using namespace Layout;
using namespace Layout::Floating;
using namespace Render;

namespace {
    class CSizeChangeTestOutput : public Aquamarine::IOutput {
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

    class CSizeChangeTestFB : public IFramebuffer {
      public:
        void release() override {}
        bool readPixels(CHLBufferReference, uint32_t, uint32_t, uint32_t, uint32_t) override {
            return false;
        }
        void bind() override {}
        void addStencil(SP<ITexture>) override {}

      private:
        bool internalAlloc(int w, int h, DRMFormat) override {
            m_size = {w, h};
            return true;
        }
    };

    class CSizeChangeStubBackend : public TestMocks::CStubWindowBackend {
      public:
        explicit CSizeChangeStubBackend(eBackendType type = eBackendType::WINDOW_BACKEND_WAYLAND, SP<CWLSurfaceResource> surf = nullptr) :
            m_type(type), m_surface(std::move(surf)) {}

        bool isMapped() const override {
            return m_mapped;
        }
        eBackendType type() const override {
            return m_type;
        }
        pid_t pid() const override {
            return 2222;
        }
        SP<CWLSurfaceResource> surface() const override {
            return m_surface;
        }
        SBackendClientID clientID() const override {
            return {.type = m_type, .id = 1};
        }
        bool hasPendingResize() const override {
            return m_pendingResize;
        }
        SBackendTraits traits() const override {
            return m_traits;
        }
        Vector2D reportedSize() const override {
            return m_reportedSize;
        }
        void configure(const CBox& box, PHLMONITOR, bool) override {
            m_reportedSize = box.size();
        }

        eBackendType           m_type          = eBackendType::WINDOW_BACKEND_WAYLAND;
        bool                   m_mapped        = true;
        bool                   m_pendingResize = false;
        SBackendTraits         m_traits        = {};
        Vector2D               m_reportedSize  = {400, 300};
        SP<CWLSurfaceResource> m_surface;
    };

    class CSizeChangeNullTiledAlgorithm : public ITiledAlgorithm {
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

    class CSizeChangeTestRenderer : public TestMocks::CNullRenderer {
      public:
        bool          m_allowSnapshot = true;

        SRenderResult endRender(const std::function<void()>&) override {
            finishRender();
            return {};
        }
        SP<IFramebuffer> createFB(const std::string&) override {
            return makeShared<CSizeChangeTestFB>();
        }
        bool beginFullFakeRenderInternal(CRenderContext&, PHLMONITOR, CRegion&, SP<IFramebuffer>, bool) override {
            return m_allowSnapshot;
        }
    };

    class SizeChangeAnimationUnit : public ::testing::Test {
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
            m_previousFocus           = std::move(Desktop::focusState());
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
            m_previousMonitorRules    = std::move(Config::monitorRuleMgr());
            m_previousWorkspaceRules  = std::move(Config::workspaceRuleMgr());
            m_previousLayout          = std::move(Layout::mgr());
            m_previousSeatMgr         = std::move(Seat::mgr());
            m_previousInputMgr        = std::move(Input::mgr());
            m_previousSessionLockMgr  = std::move(SessionLock::mgr());
            m_previousANR             = std::move(ANR::mgr());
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
            m_renderer                     = new CSizeChangeTestRenderer();
            Render::renderer()             = UP<IHyprRenderer>(m_renderer);

            PROTO::presentation    = makeUnique<CPresentationProtocol>(&wp_presentation_interface, 2, "sc-anim-pres");
            PROTO::compositor      = makeUnique<CWLCompositorProtocol>(&wl_compositor_interface, 6, "sc-anim-comp");
            PROTO::xdgShell        = makeUnique<CXDGShellProtocol>(&xdg_wm_base_interface, 6, "sc-anim-xdg");
            PROTO::seat            = makeUnique<CWLSeatProtocol>(&wl_seat_interface, 9, "sc-anim-seat");
            PROTO::cursorShape     = makeUnique<CCursorShapeProtocol>(&wp_cursor_shape_manager_v1_interface, 2, "sc-anim-cs");
            PROTO::idleInhibit     = makeUnique<CIdleInhibitProtocol>(&zwp_idle_inhibit_manager_v1_interface, 1, "sc-anim-ii");
            PROTO::idle            = makeUnique<CIdleNotifyProtocol>(&ext_idle_notifier_v1_interface, 2, "sc-anim-idle");
            PROTO::sessionLock     = makeUnique<CSessionLockProtocol>(&ext_session_lock_manager_v1_interface, 1, "sc-anim-sl");
            PROTO::virtualKeyboard = makeUnique<CVirtualKeyboardProtocol>(&zwp_virtual_keyboard_manager_v1_interface, 1, "sc-anim-vkb");
            PROTO::virtualPointer  = makeUnique<CVirtualPointerProtocol>(&zwlr_virtual_pointer_manager_v1_interface, 2, "sc-anim-vp");
            PROTO::textInputV1     = makeUnique<CTextInputV1Protocol>(&zwp_text_input_manager_v1_interface, 1, "sc-anim-ti1");
            PROTO::textInputV3     = makeUnique<CTextInputV3Protocol>(&zwp_text_input_manager_v3_interface, 1, "sc-anim-ti3");
            PROTO::ime             = makeUnique<CInputMethodV2Protocol>(&zwp_input_method_manager_v2_interface, 1, "sc-anim-ime");

            Seat::mgr()        = makeUnique<Seat::CSeatManager>();
            Input::mgr()       = makeUnique<Input::CInputManager>();
            SessionLock::mgr() = makeUnique<SessionLock::CSessionLockManager>();
            ANR::mgr()         = makeUnique<ANR::CANRManager>();
            Pointer::mgr()     = makeUnique<Pointer::CPointerManager>();

            auto output            = makeShared<CSizeChangeTestOutput>();
            output->name           = "sc-anim-mon";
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

            auto tiled    = makeUnique<CSizeChangeNullTiledAlgorithm>();
            auto floating = makeUnique<CDefaultFloatingAlgorithm>();
            m_algo        = CAlgorithm::create(std::move(tiled), std::move(floating), m_space);
            m_space->setAlgorithmProvider(m_algo);

            // Enable animations & windowsMove explicitly so defaults are deterministic.
            *CConfigValue<Config::INTEGER>("animations:enabled").ptr() = 1;
            Config::animationTree()->setConfigForNode("windowsMove", true, 10.F, "default");
        }

        void TearDown() override {
            if (Layout::mgr() && Layout::mgr()->dragController()) {
                Layout::mgr()->dragController()->m_target.reset();
                Layout::mgr()->dragController()->m_dragMode = MBIND_INVALID;
            }
            if (Desktop::fadingOutState())
                Desktop::fadingOutState()->clear();
            if (Desktop::windowState())
                Desktop::windowState()->clear();
            m_windows.clear();
            m_xdgSurfaces.clear();
            m_wlSurfaces.clear();
            m_wmBase.reset();
            m_algo.reset();
            m_space.reset();
            m_workspace.reset();
            m_monitor.reset();
            if (m_display)
                wl_display_destroy_clients(m_display.get());
            if (!m_installedGlobals)
                return;

            Pointer::mgr()                 = std::move(m_previousPointerMgr);
            ANR::mgr()                     = std::move(m_previousANR);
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
            IPC::Socket2::sock()      = std::move(m_previousSocket2);
            EventLoop::mgr()          = std::move(m_previousEventLoop);
            Core::compositor()        = std::move(m_previousCompositor);
            State::monitorState()     = std::move(m_previousMonitors);
            Fullscreen::controller()  = std::move(m_previousFullscreen);
            Desktop::focusState()     = std::move(m_previousFocus);
            Desktop::fadingOutState() = std::move(m_previousFadingOut);
            Desktop::windowState()    = std::move(m_previousWindows);
            Event::bus()              = std::move(m_previousEventBus);
        }

        PHLWINDOW createStubWindow(eBackendType type, const CBox& box, CSizeChangeStubBackend** outBackend = nullptr, bool floating = true) {
            auto surf    = makeShared<CWLSurfaceResource>(makeShared<CWlSurface>(m_client, 6, m_nextID++));
            surf->m_self = surf;
            m_wlSurfaces.emplace_back(surf);

            auto  backendPtr = makeUnique<CSizeChangeStubBackend>(type, surf);
            auto* raw        = backendPtr.get();
            auto  win        = CWindow::create(std::move(backendPtr));
            win->m_isMapped  = true;
            win->m_workspace = m_workspace;
            win->m_monitor   = m_monitor;
            win->setSubsurfaceHead(CSubsurface::create(win));
            win->setPopupHead(CPopup::create(win));
            win->positionAnimation()->setValueAndWarp(box.pos());
            win->sizeAnimation()->setValueAndWarp(box.size());
            win->layoutTarget()->setFloating(floating);
            win->layoutTarget()->setSpaceGhost(m_space);
            m_space->m_targets.emplace_back(win->layoutTarget());
            m_windows.emplace_back(win);
            if (outBackend)
                *outBackend = raw;
            return win;
        }

        struct SWaylandWindow {
            PHLWINDOW                win;
            SP<CWLSurfaceResource>   wlSurface;
            SP<CXDGSurfaceResource>  xdgSurface;
            SP<CXDGToplevelResource> toplevel;
        };

        SWaylandWindow createWaylandWindow(const CBox& box) {
            if (!m_wmBase) {
                m_wmBase         = makeShared<CXDGWMBase>(makeShared<CXdgWmBase>(m_client, 6, m_nextID++));
                m_wmBase->m_self = m_wmBase;
            }
            auto wlSurf         = makeShared<CWLSurfaceResource>(makeShared<CWlSurface>(m_client, 6, m_nextID++));
            wlSurf->m_self      = wlSurf;
            auto xdgSurf        = makeShared<CXDGSurfaceResource>(makeShared<CXdgSurface>(m_client, 6, m_nextID++), m_wmBase, wlSurf);
            xdgSurf->m_self     = xdgSurf;
            auto toplevel       = makeShared<CXDGToplevelResource>(makeShared<CXdgToplevel>(m_client, 6, m_nextID++), xdgSurf);
            toplevel->m_self    = toplevel;
            xdgSurf->m_toplevel = toplevel;

            m_wlSurfaces.emplace_back(wlSurf);
            m_xdgSurfaces.emplace_back(xdgSurf);

            auto win         = CWindow::create(makeUnique<CWaylandBackend>(xdgSurf));
            win->m_isMapped  = true;
            win->m_workspace = m_workspace;
            win->m_monitor   = m_monitor;
            win->setSubsurfaceHead(CSubsurface::create(win));
            win->setPopupHead(CPopup::create(win));
            win->positionAnimation()->setValueAndWarp(box.pos());
            win->sizeAnimation()->setValueAndWarp(box.size());
            win->layoutTarget()->setFloating(true);
            win->layoutTarget()->setSpaceGhost(m_space);
            m_space->m_targets.emplace_back(win->layoutTarget());
            m_windows.emplace_back(win);
            return {win, wlSurf, xdgSurf, toplevel};
        }

        std::unique_ptr<wl_display, decltype(&wl_display_destroy)> m_display{nullptr, wl_display_destroy};
        CFileDescriptor                                            m_socket;
        wl_client*                                                 m_client = nullptr;
        uint32_t                                                   m_nextID = 2;
        PHLMONITOR                                                 m_monitor;
        PHLWORKSPACE                                               m_workspace;
        SP<CSpace>                                                 m_space;
        SP<CAlgorithm>                                             m_algo;
        CSizeChangeTestRenderer*                                   m_renderer = nullptr;
        SP<CXDGWMBase>                                             m_wmBase;
        std::vector<SP<CWLSurfaceResource>>                        m_wlSurfaces;
        std::vector<SP<CXDGSurfaceResource>>                       m_xdgSurfaces;
        std::vector<PHLWINDOW>                                     m_windows;

        bool                                                       m_installedGlobals = false;
        UP<Core::CCompositor>                                      m_previousCompositor;
        UP<EventLoop::CEventLoopManager>                           m_previousEventLoop;
        UP<IPC::Socket2::CSocket2>                                 m_previousSocket2;
        UP<IHyprRenderer>                                          m_previousRenderer;
        UP<Render::CDecorationPositioner>                          m_previousDecoPositioner;
        UP<Desktop::CWindowState>                                  m_previousWindows;
        UP<Desktop::CFadingOutState>                               m_previousFadingOut;
        UP<Desktop::CFocusState>                                   m_previousFocus;
        UP<Fullscreen::CFullscreenController>                      m_previousFullscreen;
        UP<State::CMonitorStateTracker>                            m_previousMonitors;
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
        UP<ANR::CANRManager>                                       m_previousANR;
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

TEST_F(SizeChangeAnimationUnit, EligibilityGuardsAndNullSnapshot) {
    CSizeChangeStubBackend* backend = nullptr;
    auto                    win     = createStubWindow(eBackendType::WINDOW_BACKEND_WAYLAND, {100, 100, 640, 400}, &backend);
    ASSERT_TRUE(win->canAnimateSizeChange());
    EXPECT_TRUE(win->captureSizeChangeSnapshot().has_value());

    // animations:enabled = 0
    *CConfigValue<Config::INTEGER>("animations:enabled").ptr() = 0;
    EXPECT_FALSE(win->canAnimateSizeChange());
    EXPECT_FALSE(win->captureSizeChangeSnapshot().has_value());
    *CConfigValue<Config::INTEGER>("animations:enabled").ptr() = 1;
    EXPECT_TRUE(win->canAnimateSizeChange());

    // windowsMove disabled
    Config::animationTree()->setConfigForNode("windowsMove", false, 10.F, "default");
    EXPECT_FALSE(win->canAnimateSizeChange());
    Config::animationTree()->setConfigForNode("windowsMove", true, 10.F, "default");
    EXPECT_TRUE(win->canAnimateSizeChange());

    // no_anim window rule
    win->m_ruleApplicator->noAnim().set(true, Desktop::Types::PRIORITY_WINDOW_RULE);
    EXPECT_FALSE(win->canAnimateSizeChange());
    win->m_ruleApplicator->noAnim().unset(Desktop::Types::PRIORITY_WINDOW_RULE);
    EXPECT_TRUE(win->canAnimateSizeChange());

    // animatingIn()
    win->presentation().setAnimatingIn(true);
    EXPECT_FALSE(win->canAnimateSizeChange());
    win->presentation().setAnimatingIn(false);
    EXPECT_TRUE(win->canAnimateSizeChange());

    // active drag exclusion
    Layout::mgr()->dragController()->m_target   = win->layoutTarget();
    Layout::mgr()->dragController()->m_dragMode = MBIND_MOVE;
    EXPECT_FALSE(win->canAnimateSizeChange());
    Layout::mgr()->dragController()->m_target.reset();
    Layout::mgr()->dragController()->m_dragMode = MBIND_INVALID;
    EXPECT_TRUE(win->canAnimateSizeChange());

    // mapped / isHidden / unmapping / overrideRedirect / shouldRenderWindow / null monitor
    win->m_isMapped = false;
    EXPECT_FALSE(win->canAnimateSizeChange());
    win->m_isMapped = true;

    win->m_minimized = true;
    EXPECT_FALSE(win->canAnimateSizeChange());
    win->m_minimized = false;

    win->m_unmapping = true;
    EXPECT_FALSE(win->canAnimateSizeChange());
    win->m_unmapping = false;

    backend->m_traits.overrideRedirect = true;
    EXPECT_FALSE(win->canAnimateSizeChange());
    backend->m_traits.overrideRedirect = false;

    m_workspace->setVisible(false);
    EXPECT_FALSE(win->canAnimateSizeChange());
    m_workspace->setVisible(true);

    win->m_monitor.reset();
    EXPECT_FALSE(win->canAnimateSizeChange());
    win->m_monitor = m_monitor;
    EXPECT_TRUE(win->canAnimateSizeChange());

    // Null snapshot when renderer fails to snapshot
    m_renderer->m_allowSnapshot = false;
    EXPECT_FALSE(win->captureSizeChangeSnapshot().has_value());
    m_renderer->m_allowSnapshot = true;
    EXPECT_TRUE(win->captureSizeChangeSnapshot().has_value());
}

TEST_F(SizeChangeAnimationUnit, NoOpReleaseWhenGoalBoxEqualsOldBox) {
    auto win = createStubWindow(eBackendType::WINDOW_BACKEND_WAYLAND, {100, 100, 640, 400});
    auto cap = win->captureSizeChangeSnapshot();
    ASSERT_TRUE(cap.has_value());

    // Goal box unchanged -> snapshot is released immediately, no freeze and no ghost.
    win->beginSizeChangeTransition(std::move(*cap));
    EXPECT_FALSE(win->isSizeChangePending());
    EXPECT_EQ(win->sizeChangeGhost(), nullptr);
    EXPECT_TRUE(Desktop::fadingOutState()->fadeouts().empty());
}

TEST_F(SizeChangeAnimationUnit, WaylandPendingResizeFreezesUntilCommitThenCrossFades) {
    const CBox OLD_BOX{100, 100, 640, 400};
    const CBox GOAL_BOX{0, 0, 1920, 1080};
    auto       ww  = createWaylandWindow(OLD_BOX);
    auto       win = ww.win;

    auto       cap = win->captureSizeChangeSnapshot();
    ASSERT_TRUE(cap.has_value());

    // Simulate layout change + Wayland configure with a new size.
    win->positionAnimation()->setConfig(Config::animationTree()->getAnimationPropertyConfig("windowsMove"));
    win->sizeAnimation()->setConfig(Config::animationTree()->getAnimationPropertyConfig("windowsMove"));
    *win->positionAnimation() = GOAL_BOX.pos();
    *win->sizeAnimation()     = GOAL_BOX.size();
    win->backend().configure(GOAL_BOX, m_monitor, true);
    ASSERT_TRUE(win->backend().hasPendingResize());

    win->beginSizeChangeTransition(std::move(*cap));

    // Frozen / Pending state: box held at oldBox, disconnected from active, ghost at alpha 1.0, 250ms timer armed.
    EXPECT_TRUE(win->isSizeChangePending());
    EXPECT_EQ(win->position(IGeometric::GEOMETRIC_CURRENT), OLD_BOX.pos());
    EXPECT_EQ(win->size(IGeometric::GEOMETRIC_CURRENT), OLD_BOX.size());
    EXPECT_EQ(win->position(IGeometric::GEOMETRIC_GOAL), GOAL_BOX.pos());
    EXPECT_EQ(win->size(IGeometric::GEOMETRIC_GOAL), GOAL_BOX.size());

    auto ghost = win->sizeChangeGhost();
    ASSERT_TRUE(ghost);
    EXPECT_EQ(Desktop::fadingOutState()->fadeouts().size(), 1U);
    EXPECT_FLOAT_EQ(ghost->alpha(), 1.0F);
    EXPECT_FALSE(ghost->m_alpha->isBeingAnimated());

    ASSERT_TRUE(win->m_sizeChangeTimer);
    EXPECT_TRUE(win->m_sizeChangeTimer->armed());
    EXPECT_GT(win->m_sizeChangeTimer->leftUs(), 150000.F);
    EXPECT_LE(win->m_sizeChangeTimer->leftUs(), 250000.F);

    // Animation manager ticks while frozen must not advance the disconnected window variables or fade the ghost.
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    Animation::mgr()->tick();
    EXPECT_EQ(win->position(IGeometric::GEOMETRIC_CURRENT), OLD_BOX.pos());
    EXPECT_EQ(win->size(IGeometric::GEOMETRIC_CURRENT), OLD_BOX.size());
    EXPECT_FLOAT_EQ(ghost->alpha(), 1.0F);

    // Ack alone keeps hasPendingResize() true -> still frozen.
    const uint32_t SERIAL = ww.xdgSurface->scheduleConfigure();
    ww.xdgSurface->m_events.ack.emit(SERIAL);
    EXPECT_TRUE(win->backend().hasPendingResize());
    EXPECT_TRUE(win->isSizeChangePending());

    // Commit clears hasPendingResize() -> resizeSettled starts cross-fade immediately!
    ww.xdgSurface->m_events.commit.emit();
    EXPECT_FALSE(win->backend().hasPendingResize());
    EXPECT_FALSE(win->isSizeChangePending());
    EXPECT_EQ(win->m_sizeChangeTimer, nullptr);
    EXPECT_TRUE(win->positionAnimation()->isBeingAnimated());
    EXPECT_TRUE(win->sizeAnimation()->isBeingAnimated());
    EXPECT_EQ(win->position(IGeometric::GEOMETRIC_GOAL), GOAL_BOX.pos());
    EXPECT_EQ(win->size(IGeometric::GEOMETRIC_GOAL), GOAL_BOX.size());
    EXPECT_TRUE(ghost->m_alpha->isBeingAnimated());
    EXPECT_FLOAT_EQ(ghost->m_alpha->goal(), 0.0F);

    // Once reconnected, ticks advance both window box and ghost alpha toward their goals.
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    Animation::mgr()->tick();
    EXPECT_NE(win->size(IGeometric::GEOMETRIC_CURRENT), OLD_BOX.size());
    EXPECT_LT(ghost->alpha(), 1.0F);
}

TEST_F(SizeChangeAnimationUnit, SizeChangeAnimationActiveOnlyDuringCrossFade) {
    const CBox OLD_BOX{100, 100, 640, 400};
    const CBox GOAL_BOX{0, 0, 1920, 1080};
    auto       ww  = createWaylandWindow(OLD_BOX);
    auto       win = ww.win;

    auto       cap = win->captureSizeChangeSnapshot();
    ASSERT_TRUE(cap.has_value());

    win->positionAnimation()->setConfig(Config::animationTree()->getAnimationPropertyConfig("windowsMove"));
    win->sizeAnimation()->setConfig(Config::animationTree()->getAnimationPropertyConfig("windowsMove"));
    *win->positionAnimation() = GOAL_BOX.pos();
    *win->sizeAnimation()     = GOAL_BOX.size();
    win->backend().configure(GOAL_BOX, m_monitor, true);
    ASSERT_TRUE(win->backend().hasPendingResize());

    EXPECT_FALSE(win->sizeChangeAnimationActive());

    win->beginSizeChangeTransition(std::move(*cap));
    EXPECT_TRUE(win->isSizeChangePending());
    EXPECT_FALSE(win->sizeChangeAnimationActive());

    ww.xdgSurface->m_events.ack.emit(ww.xdgSurface->scheduleConfigure());
    ww.xdgSurface->m_events.commit.emit();
    EXPECT_TRUE(win->sizeChangeAnimationActive());

    win->abortSizeChangeAnimation();
    EXPECT_FALSE(win->sizeChangeAnimationActive());
}

TEST_F(SizeChangeAnimationUnit, SettleTimeout250msFallbackStartsCrossFadeWithoutCommit) {
    const CBox              OLD_BOX{100, 100, 640, 400};
    const CBox              GOAL_BOX{0, 0, 1920, 1080};
    CSizeChangeStubBackend* backend = nullptr;
    auto                    win     = createStubWindow(eBackendType::WINDOW_BACKEND_WAYLAND, OLD_BOX, &backend);
    backend->m_pendingResize        = true;

    auto cap = win->captureSizeChangeSnapshot();
    ASSERT_TRUE(cap.has_value());

    *win->positionAnimation() = GOAL_BOX.pos();
    *win->sizeAnimation()     = GOAL_BOX.size();
    win->beginSizeChangeTransition(std::move(*cap));

    ASSERT_TRUE(win->isSizeChangePending());
    ASSERT_TRUE(win->m_sizeChangeTimer);
    auto ghost = win->sizeChangeGhost();
    ASSERT_TRUE(ghost);

    // Expire the 250ms safety timer without any client commit.
    win->m_sizeChangeTimer->updateTimeout(std::chrono::milliseconds(0));
    EventLoop::mgr()->onTimerFire();

    EXPECT_FALSE(win->isSizeChangePending());
    EXPECT_EQ(win->m_sizeChangeTimer, nullptr);
    EXPECT_TRUE(win->positionAnimation()->isBeingAnimated());
    EXPECT_TRUE(win->sizeAnimation()->isBeingAnimated());
    EXPECT_TRUE(ghost->m_alpha->isBeingAnimated());
    EXPECT_FLOAT_EQ(ghost->m_alpha->goal(), 0.0F);
}

TEST_F(SizeChangeAnimationUnit, X11StartsCrossFadeImmediatelyWithoutTimer) {
    const CBox              OLD_BOX{100, 100, 640, 400};
    const CBox              GOAL_BOX{0, 0, 1920, 1080};
    CSizeChangeStubBackend* backend = nullptr;
    auto                    win     = createStubWindow(eBackendType::WINDOW_BACKEND_X11, OLD_BOX, &backend);
    ASSERT_FALSE(backend->hasPendingResize());

    auto cap = win->captureSizeChangeSnapshot();
    ASSERT_TRUE(cap.has_value());

    *win->positionAnimation() = GOAL_BOX.pos();
    *win->sizeAnimation()     = GOAL_BOX.size();
    win->beginSizeChangeTransition(std::move(*cap));

    EXPECT_FALSE(win->isSizeChangePending());
    EXPECT_EQ(win->m_sizeChangeTimer, nullptr);
    EXPECT_TRUE(win->positionAnimation()->isBeingAnimated());
    EXPECT_TRUE(win->sizeAnimation()->isBeingAnimated());

    auto ghost = win->sizeChangeGhost();
    ASSERT_TRUE(ghost);
    EXPECT_EQ(Desktop::fadingOutState()->fadeouts().size(), 1U);
    EXPECT_TRUE(ghost->m_alpha->isBeingAnimated());
    EXPECT_FLOAT_EQ(ghost->m_alpha->goal(), 0.0F);
}

TEST_F(SizeChangeAnimationUnit, AbortWarpsWhenPendingAndPreservesPoseWhenCrossFading) {
    const CBox              OLD_BOX{100, 100, 640, 400};
    const CBox              GOAL_BOX{0, 0, 1920, 1080};
    CSizeChangeStubBackend* backend = nullptr;
    auto                    win     = createStubWindow(eBackendType::WINDOW_BACKEND_WAYLAND, OLD_BOX, &backend);

    // Case 1: Abort while Frozen / Pending warps to goal and cancels ghost + timer.
    backend->m_pendingResize = true;
    auto cap1                = win->captureSizeChangeSnapshot();
    ASSERT_TRUE(cap1.has_value());
    *win->positionAnimation() = GOAL_BOX.pos();
    *win->sizeAnimation()     = GOAL_BOX.size();
    win->beginSizeChangeTransition(std::move(*cap1));
    ASSERT_TRUE(win->isSizeChangePending());
    auto ghost1 = win->sizeChangeGhost();
    ASSERT_TRUE(ghost1);

    win->abortSizeChangeAnimation();
    EXPECT_FALSE(win->isSizeChangePending());
    EXPECT_EQ(win->m_sizeChangeTimer, nullptr);
    EXPECT_EQ(win->sizeChangeGhost(), nullptr);
    EXPECT_TRUE(ghost1->done());
    EXPECT_TRUE(Desktop::fadingOutState()->fadeouts().empty());
    EXPECT_EQ(win->position(IGeometric::GEOMETRIC_CURRENT), GOAL_BOX.pos());
    EXPECT_EQ(win->size(IGeometric::GEOMETRIC_CURRENT), GOAL_BOX.size());

    // Case 2: Abort while already Cross-Fading preserves current interpolated pose (does not warp).
    win->positionAnimation()->setValueAndWarp(OLD_BOX.pos());
    win->sizeAnimation()->setValueAndWarp(OLD_BOX.size());
    backend->m_pendingResize = false;
    auto cap2                = win->captureSizeChangeSnapshot();
    ASSERT_TRUE(cap2.has_value());
    *win->positionAnimation() = GOAL_BOX.pos();
    *win->sizeAnimation()     = GOAL_BOX.size();
    win->beginSizeChangeTransition(std::move(*cap2));
    ASSERT_FALSE(win->isSizeChangePending());
    auto ghost2 = win->sizeChangeGhost();
    ASSERT_TRUE(ghost2);

    // Move to a synthetic mid-flight pose and abort.
    const Vector2D MID_POS{50, 50};
    const Vector2D MID_SIZE{1280, 740};
    win->positionAnimation()->setValue(MID_POS);
    win->sizeAnimation()->setValue(MID_SIZE);

    win->abortSizeChangeAnimation();
    EXPECT_EQ(win->sizeChangeGhost(), nullptr);
    EXPECT_TRUE(ghost2->done());
    EXPECT_TRUE(Desktop::fadingOutState()->fadeouts().empty());
    EXPECT_EQ(win->position(IGeometric::GEOMETRIC_CURRENT), MID_POS);
    EXPECT_EQ(win->size(IGeometric::GEOMETRIC_CURRENT), MID_SIZE);
}

TEST_F(SizeChangeAnimationUnit, UnmapMinimizeAndWorkspaceMoveAbortCleanly) {
    const CBox OLD_BOX{100, 100, 640, 400};
    const CBox GOAL_BOX{0, 0, 1920, 1080};

    // 1. unmapWindow() aborts pending animation and sets m_unmapping so no new transition starts.
    {
        auto ww  = createWaylandWindow(OLD_BOX);
        auto win = ww.win;
        auto cap = win->captureSizeChangeSnapshot();
        ASSERT_TRUE(cap.has_value());
        *win->positionAnimation() = GOAL_BOX.pos();
        *win->sizeAnimation()     = GOAL_BOX.size();
        win->backend().configure(GOAL_BOX, m_monitor, true);
        win->beginSizeChangeTransition(std::move(*cap));
        ASSERT_TRUE(win->isSizeChangePending());
        auto ghost = win->sizeChangeGhost();
        ASSERT_TRUE(ghost);

        win->unmapWindow();
        EXPECT_TRUE(win->m_unmapping);
        EXPECT_FALSE(win->isSizeChangePending());
        EXPECT_EQ(win->sizeChangeGhost(), nullptr);
        EXPECT_TRUE(ghost->done());
        EXPECT_FALSE(std::ranges::contains(Desktop::fadingOutState()->fadeouts(), SP<Desktop::IFadeout>(ghost)));
        Desktop::fadingOutState()->clear();
    }

    // 2. setMinimized(true) aborts active size-change animation and never leaves size-change ghost.
    {
        CSizeChangeStubBackend* backend = nullptr;
        auto                    win     = createStubWindow(eBackendType::WINDOW_BACKEND_X11, OLD_BOX, &backend);
        auto                    cap     = win->captureSizeChangeSnapshot();
        ASSERT_TRUE(cap.has_value());
        *win->positionAnimation() = GOAL_BOX.pos();
        *win->sizeAnimation()     = GOAL_BOX.size();
        win->beginSizeChangeTransition(std::move(*cap));
        auto ghost = win->sizeChangeGhost();
        ASSERT_TRUE(ghost);

        // Disable minimize animation so only size-change cleanup is observed in fadingOutState().
        Config::animationTree()->setConfigForNode("windowsMinimize", false, 10.F, "default");
        win->setMinimized(true);
        EXPECT_TRUE(win->isMinimized());
        EXPECT_FALSE(win->isSizeChangePending());
        EXPECT_EQ(win->sizeChangeGhost(), nullptr);
        EXPECT_TRUE(ghost->done());
        EXPECT_TRUE(Desktop::fadingOutState()->fadeouts().empty());
    }

    // 3. moveToWorkspace() aborts any active size-change animation immediately.
    {
        CSizeChangeStubBackend* backend = nullptr;
        auto                    win     = createStubWindow(eBackendType::WINDOW_BACKEND_WAYLAND, OLD_BOX, &backend);
        backend->m_pendingResize        = true;
        auto cap                        = win->captureSizeChangeSnapshot();
        ASSERT_TRUE(cap.has_value());
        *win->positionAnimation() = GOAL_BOX.pos();
        *win->sizeAnimation()     = GOAL_BOX.size();
        win->beginSizeChangeTransition(std::move(*cap));
        ASSERT_TRUE(win->isSizeChangePending());
        auto ghost = win->sizeChangeGhost();
        ASSERT_TRUE(ghost);

        auto ws2 = Workspace::CRegularWorkspace::create(Workspace::SWorkspaceNumberedID{2}, m_monitor, "2");
        ASSERT_TRUE(ws2);
        win->moveToWorkspace(ws2);
        EXPECT_EQ(win->m_workspace, ws2);
        EXPECT_FALSE(win->isSizeChangePending());
        EXPECT_EQ(win->sizeChangeGhost(), nullptr);
        EXPECT_TRUE(ghost->done());
        EXPECT_TRUE(Desktop::fadingOutState()->fadeouts().empty());
    }
}
