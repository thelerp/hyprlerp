#include <Compositor.hpp>
#include <animation/AnimationManager.hpp>
#include <config/ConfigValue.hpp>
#include <config/lua/ConfigManager.hpp>
#include <config/shared/animation/AnimationTree.hpp>
#include <config/shared/inotify/ConfigWatcher.hpp>
#include <desktop/state/WindowState.hpp>
#include <desktop/view/WLSurface.hpp>
#include <desktop/view/window/WaylandBackend.hpp>
#include <desktop/view/window/Window.hpp>
#include <desktop/view/window/WindowGeometry.hpp>
#include <event/EventBus.hpp>
#include <eventLoop/EventLoopManager.hpp>
#include <fullscreen/FullscreenController.hpp>
#include <layout/LayoutManager.hpp>
#include <protocols/PresentationTime.hpp>
#include <protocols/XDGDecoration.hpp>
#include <protocols/XDGShell.hpp>
#include <protocols/core/Compositor.hpp>
#include <render/Renderer.hpp>
#include <render/decorations/DecorationPositioner.hpp>
#include <state/MonitorState.hpp>

#include <wayland.hpp>

#include <gtest/gtest.h>
#include <hyprutils/os/FileDescriptor.hpp>
#include "../../helpers/TestMocks.hpp"

#include <array>
#include <cstdint>
#include <memory>
#include <sys/socket.h>

using namespace Desktop::View;
using namespace Hyprutils::OS;

namespace {
    TEST(WindowBoxContractMath, ContentFromOuterAppliesExtentsAndClampsMinimumSize) {
        const SBoxExtents ext{.topLeft = {2.0, 34.0}, .bottomRight = {2.0, 2.0}};

        const CBox        content = SWindowBoxContract::contentFromOuter({100.0, 50.0, 500.0, 400.0}, ext);
        EXPECT_EQ(content, (CBox{102.0, 84.0, 496.0, 364.0}));

        // Outer box smaller than extents clamps content width/height to at least 1.0.
        const CBox tiny = SWindowBoxContract::contentFromOuter({10.0, 20.0, 3.0, 20.0}, ext);
        EXPECT_EQ(tiny, (CBox{12.0, 54.0, 1.0, 1.0}));

        // Fractional coordinates snap outer edges cleanly (10.4 + 1 -> 11, 110.6 - 1 -> 110 -> width 99).
        const CBox rounded = SWindowBoxContract::contentFromOuter({10.4, 20.6, 100.2, 80.4}, {.topLeft = {1.0, 2.0}, .bottomRight = {1.0, 2.0}});
        EXPECT_EQ(rounded, (CBox{11.0, 23.0, 99.0, 76.0}));
    }

    TEST(WindowBoxContractMath, OuterAccessorsCombineExtentsCorrectly) {
        SWindowBoxContract contract;
        contract.content         = {100.0, 120.0, 400.0, 300.0};
        contract.reservedExtents = {.topLeft = {2.0, 32.0}, .bottomRight = {2.0, 2.0}};
        contract.inputExtents    = {.topLeft = {6.0, 20.0}, .bottomRight = {6.0, 6.0}};
        contract.visualExtents   = {.topLeft = {20.0, 40.0}, .bottomRight = {20.0, 24.0}};

        EXPECT_EQ(contract.reservedOuter(), (CBox{98.0, 88.0, 404.0, 334.0}));
        EXPECT_EQ(contract.interactiveExtents(), (SBoxExtents{.topLeft = {6.0, 32.0}, .bottomRight = {6.0, 6.0}}));
        EXPECT_EQ(contract.interactiveOuter(), (CBox{94.0, 88.0, 412.0, 338.0}));
        EXPECT_EQ(contract.fullExtents(), (SBoxExtents{.topLeft = {20.0, 40.0}, .bottomRight = {20.0, 24.0}}));
        EXPECT_EQ(contract.visualOuter(), (CBox{80.0, 80.0, 440.0, 364.0}));
    }

    TEST(WindowBoxContractMath, ClampContentToWorkAreaRespectsExtentsFullyAndPartially) {
        const CBox        workArea{0.0, 40.0, 1920.0, 1000.0};
        const SBoxExtents ext{.topLeft = {2.0, 32.0}, .bottomRight = {2.0, 2.0}};

        // Already inside work area stays unchanged.
        const CBox inside{200.0, 100.0, 500.0, 400.0};
        EXPECT_EQ(SWindowBoxContract::clampContentToWorkArea(inside, workArea, ext, true), inside);

        // Overflowing top-left shifts content so reserved titlebar + left border land on work area edges.
        const CBox topLeftOut{-10.0, 50.0, 500.0, 400.0};
        EXPECT_EQ(SWindowBoxContract::clampContentToWorkArea(topLeftOut, workArea, ext, true), (CBox{2.0, 72.0, 500.0, 400.0}));

        // Overflowing bottom-right shifts content back inside right and bottom work area edges.
        const CBox botRightOut{1600.0, 800.0, 500.0, 400.0};
        EXPECT_EQ(SWindowBoxContract::clampContentToWorkArea(botRightOut, workArea, ext, true), (CBox{1418.0, 638.0, 500.0, 400.0}));

        // Oversized window keeps top-left outer edge pinned to work area origin instead of pushing titlebar offscreen.
        const CBox oversized{100.0, 100.0, 2000.0, 1100.0};
        EXPECT_EQ(SWindowBoxContract::clampContentToWorkArea(oversized, workArea, ext, true), (CBox{2.0, 72.0, 2000.0, 1100.0}));

        // Empty work area leaves desired content untouched.
        EXPECT_EQ(SWindowBoxContract::clampContentToWorkArea(topLeftOut, {}, ext, true), topLeftOut);

        // Partial mode keeps overlapping boxes as-is.
        const CBox partial{-200.0, 100.0, 500.0, 400.0};
        EXPECT_EQ(SWindowBoxContract::clampContentToWorkArea(partial, workArea, ext, false), partial);

        // Partial mode pulls completely offscreen boxes so outer centerpoint lands on nearest work-area edge.
        const CBox offRight{2500.0, 200.0, 400.0, 300.0};
        const CBox pulled = SWindowBoxContract::clampContentToWorkArea(offRight, workArea, ext, false);
        EXPECT_EQ(pulled.size(), offRight.size());
        EXPECT_DOUBLE_EQ(pulled.x, 1920.0 - (404.0 / 2.0) + 2.0);
        EXPECT_DOUBLE_EQ(pulled.y, 200.0);
    }

    class CWindowBoxContractTest : public ::testing::Test {
      protected:
        void SetUp() override {
            m_display.reset(wl_display_create());
            ASSERT_NE(m_display, nullptr);

            std::array<int, 2> fds = {-1, -1};
            ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, fds.data()), 0);
            CFileDescriptor server{fds[0]};
            m_sock   = CFileDescriptor{fds[1]};
            m_client = wl_client_create(m_display.get(), server.get());
            ASSERT_NE(m_client, nullptr);
            server.take();

            m_prevCompositor     = std::move(Core::compositor());
            m_prevEventLoop      = std::move(EventLoop::mgr());
            m_prevMonitorState   = std::move(State::monitorState());
            m_prevRenderer       = std::move(Render::renderer());
            m_prevDecoPositioner = std::move(Render::decorationPositioner());
            m_prevWindows        = std::move(Desktop::windowState());
            m_prevEventBus       = std::move(Event::bus());
            m_prevWatcher        = std::move(Config::watcher());
            m_prevConfig         = std::move(Config::mgr());
            m_prevAnimations     = std::move(Animation::mgr());
            m_prevTree           = std::move(Config::animationTree());
            m_prevLayout         = std::move(Layout::mgr());
            m_prevFullscreen     = std::move(Fullscreen::controller());
            m_prevPresentation   = std::move(PROTO::presentation);
            m_prevCoreCompositor = std::move(PROTO::compositor);
            m_prevXdgShell       = std::move(PROTO::xdgShell);
            m_prevXdgDecoration  = std::move(PROTO::xdgDecoration);
            m_installedGlobals   = true;

            Event::bus()                           = makeUnique<Event::CEventBus>();
            State::monitorState()                  = makeUnique<State::CMonitorStateTracker>();
            Desktop::windowState()                 = makeUnique<Desktop::CWindowState>();
            Core::compositor()                     = makeUnique<Core::CCompositor>(true);
            Core::compositor()->m_wlDisplay        = m_display.get();
            Core::compositor()->m_wlEventLoop      = wl_display_get_event_loop(m_display.get());
            Core::compositor()->m_drm.fd           = -1;
            Core::compositor()->m_drmRenderNode.fd = -1;
            Core::compositor()->m_instancePath     = std::string(128, 'x');
            Aquamarine::SBackendImplementationOptions backend;
            backend.backendType             = Aquamarine::AQ_BACKEND_NULL;
            Core::compositor()->m_aqBackend = Aquamarine::CBackend::create({backend}, Aquamarine::SBackendOptions{});
            ASSERT_TRUE(Core::compositor()->m_aqBackend);

            EventLoop::mgr()               = makeUnique<EventLoop::CEventLoopManager>(m_display.get(), Core::compositor()->m_wlEventLoop);
            Config::watcher()              = makeUnique<Config::CConfigWatcher>();
            Config::mgr()                  = makeUnique<Config::Lua::CConfigManager>();
            CConfigValueBase::flushCaches();
            Animation::mgr()               = makeUnique<Animation::CHyprAnimationManager>();
            Config::animationTree()        = makeUnique<Config::CAnimationTreeController>();
            Layout::mgr()                  = makeUnique<Layout::CLayoutManager>();
            Fullscreen::controller()       = makeUnique<Fullscreen::CFullscreenController>();
            Render::decorationPositioner() = makeUnique<Render::CDecorationPositioner>();
            Render::renderer()             = makeUnique<TestMocks::CNullRenderer>(nullptr);
            if (Render::renderer()->m_cursorTicker)
                wl_event_source_timer_update(Render::renderer()->m_cursorTicker, 0);

            PROTO::presentation  = makeUnique<CPresentationProtocol>(&wp_presentation_interface, 2, "box-contract-presentation");
            PROTO::compositor    = makeUnique<CWLCompositorProtocol>(&wl_compositor_interface, 6, "box-contract-compositor");
            PROTO::xdgShell      = makeUnique<CXDGShellProtocol>(&xdg_wm_base_interface, 6, "box-contract-xdg-shell");
            PROTO::xdgDecoration = makeUnique<CXDGDecorationProtocol>(&zxdg_decoration_manager_v1_interface, 2, "box-contract-xdg-deco");

            uint32_t nextID          = 2;
            m_wmBase                 = makeShared<CXDGWMBase>(makeShared<CXdgWmBase>(m_client, 6, nextID++));
            m_wmBase->m_self         = m_wmBase;
            m_wlSurface              = makeShared<CWLSurfaceResource>(makeShared<CWlSurface>(m_client, 6, nextID++));
            m_wlSurface->m_self      = m_wlSurface;
            m_wlSurface->m_stateQueue = CSurfaceStateQueue{m_wlSurface};
            m_xdgSurface             = makeShared<CXDGSurfaceResource>(makeShared<CXdgSurface>(m_client, 6, nextID++), m_wmBase, m_wlSurface);
            m_xdgSurface->m_self     = m_xdgSurface;
            m_toplevel               = makeShared<CXDGToplevelResource>(makeShared<CXdgToplevel>(m_client, 6, nextID++), m_xdgSurface);
            m_toplevel->m_self       = m_toplevel;
            m_xdgSurface->m_toplevel = m_toplevel;

            m_window = CWindow::create(makeUnique<CWaylandBackend>(m_xdgSurface));
            Desktop::windowState()->removeSafe(m_window);
        }

        void TearDown() override {
            m_window.reset();
            m_toplevel.reset();
            m_xdgSurface.reset();
            m_wlSurface.reset();
            m_wmBase.reset();
            if (m_display)
                wl_display_destroy_clients(m_display.get());
            if (m_installedGlobals) {
                PROTO::xdgDecoration           = std::move(m_prevXdgDecoration);
                PROTO::xdgShell                = std::move(m_prevXdgShell);
                PROTO::compositor              = std::move(m_prevCoreCompositor);
                PROTO::presentation            = std::move(m_prevPresentation);
                Fullscreen::controller()       = std::move(m_prevFullscreen);
                Layout::mgr()                  = std::move(m_prevLayout);
                Render::renderer()             = std::move(m_prevRenderer);
                Render::decorationPositioner() = std::move(m_prevDecoPositioner);
                Animation::mgr()               = std::move(m_prevAnimations);
                Config::animationTree()        = std::move(m_prevTree);
                Config::mgr()                  = std::move(m_prevConfig);
                Config::watcher()              = std::move(m_prevWatcher);
                if (Config::mgr())
                    CConfigValueBase::flushCaches();
                EventLoop::mgr()       = std::move(m_prevEventLoop);
                Core::compositor()     = std::move(m_prevCompositor);
                State::monitorState()  = std::move(m_prevMonitorState);
                Desktop::windowState() = std::move(m_prevWindows);
                Event::bus()           = std::move(m_prevEventBus);
            }
            m_display.reset();
        }

        std::unique_ptr<wl_display, decltype(&wl_display_destroy)> m_display{nullptr, &wl_display_destroy};
        wl_client*                                                 m_client = nullptr;
        CFileDescriptor                                            m_sock;
        SP<CXDGWMBase>                                             m_wmBase;
        SP<CWLSurfaceResource>                                     m_wlSurface;
        SP<CXDGSurfaceResource>                                    m_xdgSurface;
        SP<CXDGToplevelResource>                                   m_toplevel;
        PHLWINDOW                                                  m_window;
        bool                                                       m_installedGlobals = false;

      private:
        UP<Core::CCompositor>                 m_prevCompositor;
        UP<EventLoop::CEventLoopManager>      m_prevEventLoop;
        UP<State::CMonitorStateTracker>       m_prevMonitorState;
        UP<Render::IHyprRenderer>             m_prevRenderer;
        UP<Render::CDecorationPositioner>     m_prevDecoPositioner;
        UP<Desktop::CWindowState>             m_prevWindows;
        UP<Event::CEventBus>                  m_prevEventBus;
        UP<Config::CConfigWatcher>            m_prevWatcher;
        UP<Config::IConfigManager>            m_prevConfig;
        UP<Animation::CHyprAnimationManager>  m_prevAnimations;
        UP<Config::CAnimationTreeController>  m_prevTree;
        UP<Layout::CLayoutManager>            m_prevLayout;
        UP<Fullscreen::CFullscreenController> m_prevFullscreen;
        UP<CPresentationProtocol>             m_prevPresentation;
        UP<CWLCompositorProtocol>             m_prevCoreCompositor;
        UP<CXDGShellProtocol>                 m_prevXdgShell;
        UP<CXDGDecorationProtocol>            m_prevXdgDecoration;
    };

    TEST_F(CWindowBoxContractTest, BoxesComputeCsdConfiguredSizeCropAndSurfaceOrigin) {
        m_window->setBox({100.0, 80.0, 400.0, 300.0});
        m_window->finishAnimation();

        m_wlSurface->m_current.size      = {424.0, 340.0};
        m_xdgSurface->m_current.geometry = {0.0, 0.0, 424.0, 340.0};
        m_window->m_csdContentInset      = {.left = 12.0, .top = 24.0, .right = 12.0, .bottom = 16.0};

        const auto csdContract = WindowGeometry::boxes(*m_window, IGeometric::GEOMETRIC_GOAL);
        EXPECT_EQ(csdContract.content, (CBox{100.0, 80.0, 400.0, 300.0}));
        EXPECT_EQ(csdContract.configuredClientSize, (Vector2D{424.0, 340.0}));
        EXPECT_EQ(csdContract.clientGeometry, (CBox{12.0, 24.0, 400.0, 300.0}));
        EXPECT_EQ(csdContract.clientCrop, std::optional<CBox>(CBox{12.0, 24.0, 400.0, 300.0}));
        EXPECT_EQ(csdContract.surfaceOrigin, (Vector2D{88.0, 56.0}));

        // Forwarding methods on CWindow stay identical to the canonical contract.
        EXPECT_EQ(m_window->expectedConfiguredClientSize(), csdContract.configuredClientSize);
        EXPECT_EQ(m_window->effectiveClientGeometry(), csdContract.clientGeometry);
        EXPECT_EQ(m_window->clientGeometryCrop(), csdContract.clientCrop);
        EXPECT_EQ(m_window->surfaceOrigin(IGeometric::GEOMETRIC_GOAL), csdContract.surfaceOrigin);

        // Without CSD inset, committed xdg_surface geometry offset drives clientCrop and surfaceOrigin directly.
        m_window->m_csdContentInset      = {};
        m_wlSurface->m_current.size      = {420.0, 330.0};
        m_xdgSurface->m_current.geometry = {10.0, 15.0, 400.0, 300.0};
        m_xdgSurface->m_events.commit.emit();

        const auto plainContract = WindowGeometry::boxes(*m_window, IGeometric::GEOMETRIC_GOAL);
        EXPECT_EQ(plainContract.configuredClientSize, (Vector2D{400.0, 300.0}));
        EXPECT_EQ(plainContract.clientGeometry, (CBox{10.0, 15.0, 400.0, 300.0}));
        EXPECT_EQ(plainContract.clientCrop, std::optional<CBox>(CBox{10.0, 15.0, 400.0, 300.0}));
        EXPECT_EQ(plainContract.surfaceOrigin, (Vector2D{90.0, 65.0}));

        // Full-surface geometry produces no crop.
        m_xdgSurface->m_current.geometry = {0.0, 0.0, 420.0, 330.0};
        m_xdgSurface->m_events.commit.emit();
        EXPECT_EQ(WindowGeometry::boxes(*m_window, IGeometric::GEOMETRIC_GOAL).clientCrop, std::nullopt);
    }

    TEST_F(CWindowBoxContractTest, PresentedContentBoxAndHitBoxFollowContract) {
        m_window->setBox({100.0, 80.0, 400.0, 300.0});
        m_window->finishAnimation();

        EXPECT_EQ(WindowGeometry::presentedContentBox(*m_window, {50.0, -10.0}, {5.0, 3.0}), (CBox{155.0, 73.0, 400.0, 300.0}));

        // Pinned windows ignore workspace offset while retaining floating offset.
        m_window->m_state |= WINDOW_STATE_PINNED;
        EXPECT_EQ(WindowGeometry::presentedContentBox(*m_window, {50.0, -10.0}, {5.0, 3.0}), (CBox{105.0, 83.0, 400.0, 300.0}));
        m_window->m_state = WINDOW_STATE_NONE;

        // hitBox applies border grab expansion and follow-mouse shrink around content + extents.
        EXPECT_EQ(WindowGeometry::hitBox(*m_window, RESERVED_EXTENTS | INPUT_EXTENTS, 6, 2), (CBox{96.0, 76.0, 408.0, 308.0}));
    }
}
