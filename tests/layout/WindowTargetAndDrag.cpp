#include <Compositor.hpp>
#include <animation/AnimationManager.hpp>
#include <config/ConfigValue.hpp>
#include <config/lua/ConfigManager.hpp>
#include <config/shared/animation/AnimationTree.hpp>
#include <config/shared/inotify/ConfigWatcher.hpp>
#include <desktop/state/FloatState.hpp>
#include <desktop/state/WindowState.hpp>
#include <desktop/view/window/WaylandBackend.hpp>
#include <desktop/view/window/Window.hpp>
#include <desktop/view/window/WindowBackend.hpp>
#include <event/EventBus.hpp>
#include <eventLoop/EventLoopManager.hpp>
#include <fullscreen/FullscreenController.hpp>
#include <layout/LayoutManager.hpp>
#include <layout/algorithm/Algorithm.hpp>
#include <layout/algorithm/floating/default/DefaultFloatingAlgorithm.hpp>
#include <layout/algorithm/tiled/dwindle/DwindleAlgorithm.hpp>
#include <layout/space/Space.hpp>
#include <layout/supplementary/DragController.hpp>
#include <layout/target/WindowTarget.hpp>
#include <output/Monitor.hpp>
#include <protocols/FractionalScale.hpp>
#include <protocols/PresentationTime.hpp>
#include <protocols/XDGShell.hpp>
#include <protocols/core/Compositor.hpp>
#include <render/Renderer.hpp>
#include <render/decorations/DecorationPositioner.hpp>
#include <state/MonitorState.hpp>
#include <workspace/HLWorkspace.hpp>
#include <workspace/RegularWorkspace.hpp>

#include "../helpers/TestMocks.hpp"

#include <aquamarine/backend/Backend.hpp>
#include <gtest/gtest.h>

#include <array>
#include <memory>
#include <sys/socket.h>

using namespace Desktop::View;
using namespace Layout;

namespace {
    class CTestX11Backend : public IWindowBackend {
      public:
        explicit CTestX11Backend(const CBox& geomBox) : m_geomBox(geomBox) {}

        bool valid() const override {
            return true;
        }
        bool isMapped() const override {
            return true;
        }
        eBackendType type() const override {
            return eBackendType::WINDOW_BACKEND_X11;
        }
        pid_t pid() const override {
            return 1;
        }
        SP<CWLSurfaceResource> surface() const override {
            return nullptr;
        }
        PHLWINDOW parent() const override {
            return nullptr;
        }
        SBackendClientID clientID() const override {
            return {.type = eBackendType::WINDOW_BACKEND_X11, .id = 1};
        }
        bool initialCommit() const override {
            return true;
        }
        bool hasPendingResize() const override {
            return false;
        }
        SClientGeometry geometry() const override {
            return {.box = m_geomBox, .positionAuthoritative = true};
        }
        SGeometryHints geometryHints(eBackendState) const override {
            return {};
        }
        SBackendMetadata metadata() const override {
            return {};
        }
        SBackendTraits traits() const override {
            return {};
        }
        double surfaceScale() const override {
            return 1.0;
        }
        Vector2D reportedSize() const override {
            return m_geomBox.size();
        }
        CBox clientToLogical(const CBox& box, PHLMONITOR) const override {
            return box;
        }
        CBox logicalToClient(const CBox& box, PHLMONITOR) const override {
            return box;
        }
        Vector2D surfaceLocalToBuffer(const Vector2D& local) const override {
            return local;
        }
        Vector2D bufferToSurfaceLocal(const Vector2D& buffer) const override {
            return buffer;
        }
        Vector2D globalToBuffer(const Vector2D& pos, const Vector2D& origin) const override {
            return pos - origin;
        }
        void configure(const CBox&, PHLMONITOR, bool) override {}
        void acknowledgeConfigure(const CBox&) override {}
        void setActive(bool) override {}
        void setFullscreen(bool) override {}
        void setMaximized(bool) override {}
        void setTiled(bool) override {}
        void setResizing(bool) override {}
        bool setSuspended(bool) override {
            return false;
        }
        void setMinimized(bool) override {}
        void restackToTop() override {}
        void close() override {}
        void ping() override {}

      protected:
        void attach(PHLWINDOWREF) override {}

      private:
        CBox m_geomBox;
    };

    class CLayoutTestOutput : public Aquamarine::IOutput {
      public:
        bool commit() override {
            return true;
        }
        bool test() override {
            return true;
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
}

class CWindowTargetAndDragTest : public ::testing::Test {
  protected:
    void SetUp() override {
        m_previousCompositor         = std::move(Core::compositor());
        m_previousEventLoop          = std::move(EventLoop::mgr());
        m_previousRenderer           = std::move(Render::renderer());
        m_previousMonitors           = std::move(State::monitorState());
        m_previousWindows            = std::move(Desktop::windowState());
        m_previousFloatState         = std::move(Desktop::floatState());
        m_previousBus                = std::move(Event::bus());
        m_previousWatcher            = std::move(Config::watcher());
        m_previousConfig             = std::move(Config::mgr());
        m_previousAnimations         = std::move(Animation::mgr());
        m_previousTree               = std::move(Config::animationTree());
        m_previousPositioner         = std::move(Render::decorationPositioner());
        m_previousCompositorProtocol = std::move(PROTO::compositor);
        m_previousPresentation       = std::move(PROTO::presentation);
        m_previousXDG                = std::move(PROTO::xdgShell);
        m_previousLayout             = std::move(Layout::mgr());
        m_previousFullscreen         = std::move(Fullscreen::controller());

        Event::bus()                   = makeUnique<Event::CEventBus>();
        Desktop::windowState()         = makeUnique<Desktop::CWindowState>();
        Desktop::floatState()          = makeUnique<Desktop::CFloatStateCache>();
        State::monitorState()          = makeUnique<State::CMonitorStateTracker>();
        Core::compositor()             = makeUnique<Core::CCompositor>(true);
        Config::watcher()              = makeUnique<Config::CConfigWatcher>();
        Config::mgr()                  = makeUnique<Config::Lua::CConfigManager>();
        CConfigValueBase::flushCaches();
        Animation::mgr()               = makeUnique<Animation::CHyprAnimationManager>();
        Config::animationTree()        = makeUnique<Config::CAnimationTreeController>();
        Render::decorationPositioner() = makeUnique<Render::CDecorationPositioner>();
        Fullscreen::controller()       = makeUnique<Fullscreen::CFullscreenController>();
        Layout::mgr()                  = makeUnique<Layout::CLayoutManager>();

        m_display.reset(wl_display_create());
        ASSERT_TRUE(m_display);
        Core::compositor()->m_wlDisplay    = m_display.get();
        Core::compositor()->m_wlEventLoop  = wl_display_get_event_loop(m_display.get());
        Core::compositor()->m_drm.fd       = -1;
        Core::compositor()->m_instancePath = std::string(128, 'x');

        Aquamarine::SBackendImplementationOptions backend;
        backend.backendType             = Aquamarine::AQ_BACKEND_NULL;
        Core::compositor()->m_aqBackend = Aquamarine::CBackend::create({backend}, Aquamarine::SBackendOptions{});
        ASSERT_TRUE(Core::compositor()->m_aqBackend);

        EventLoop::mgr()    = makeUnique<EventLoop::CEventLoopManager>(m_display.get(), Core::compositor()->m_wlEventLoop);
        Render::renderer()  = makeUnique<TestMocks::CNullRenderer>();
        wl_event_source_timer_update(Render::renderer()->m_cursorTicker, 0);

        std::array<int, 2> sockets{-1, -1};
        ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sockets.data()), 0);
        Hyprutils::OS::CFileDescriptor serverSocket{sockets[0]};
        m_socket = Hyprutils::OS::CFileDescriptor{sockets[1]};
        m_client = wl_client_create(m_display.get(), serverSocket.get());
        ASSERT_NE(m_client, nullptr);
        serverSocket.take();

        m_previousFractional         = std::move(PROTO::fractional);
        PROTO::compositor   = makeUnique<CWLCompositorProtocol>(&wl_compositor_interface, 6, "layout-compositor-test");
        PROTO::presentation = makeUnique<CPresentationProtocol>(&wp_presentation_interface, 2, "layout-presentation-test");
        PROTO::xdgShell     = makeUnique<CXDGShellProtocol>(&xdg_wm_base_interface, 6, "layout-xdg-test");
        PROTO::fractional   = makeUnique<CFractionalScaleProtocol>(&wp_fractional_scale_manager_v1_interface, 1, "layout-fractional-test");

        m_monitor                = makeShared<Monitor::CMonitor>(makeShared<CLayoutTestOutput>());
        m_monitor->m_self        = m_monitor;
        m_monitor->m_id          = 1;
        m_monitor->m_position    = {0, 0};
        m_monitor->m_size        = {1920, 1080};
        m_monitor->m_refreshRate = 60.F;
        m_monitor->m_scale       = 1.F;
        m_monitor->m_enabled     = true;
    }

    void TearDown() override {
        Desktop::windowState()->clear();
        m_monitor.reset();
        if (m_display)
            wl_display_destroy_clients(m_display.get());
        m_surfaces.clear();
        m_xdgs.clear();

        PROTO::fractional              = std::move(m_previousFractional);
        PROTO::xdgShell                = std::move(m_previousXDG);
        PROTO::presentation            = std::move(m_previousPresentation);
        PROTO::compositor              = std::move(m_previousCompositorProtocol);
        Render::renderer()             = std::move(m_previousRenderer);
        Render::decorationPositioner() = std::move(m_previousPositioner);
        State::monitorState()          = std::move(m_previousMonitors);
        Animation::mgr()               = std::move(m_previousAnimations);
        Config::animationTree()        = std::move(m_previousTree);
        Config::mgr()                  = std::move(m_previousConfig);
        Config::watcher()              = std::move(m_previousWatcher);
        if (Config::mgr())
            CConfigValueBase::flushCaches();
        EventLoop::mgr()      = std::move(m_previousEventLoop);
        Core::compositor()    = std::move(m_previousCompositor);
        Event::bus()          = std::move(m_previousBus);
        Desktop::floatState()    = std::move(m_previousFloatState);
        Desktop::windowState()   = std::move(m_previousWindows);
        Fullscreen::controller() = std::move(m_previousFullscreen);
        Layout::mgr()            = std::move(m_previousLayout);
    }

    PHLWINDOW makeWaylandFloatingWindow(const CBox& box) {
        auto surface            = makeShared<CWLSurfaceResource>(makeShared<CWlSurface>(m_client, 6, m_nextID++));
        surface->m_self         = surface;
        auto xdg                = makeShared<CXDGSurfaceResource>(makeShared<CXdgSurface>(m_client, 6, m_nextID++), nullptr, surface);
        xdg->m_self             = xdg;
        xdg->m_current.geometry = {{}, box.size()};
        auto window             = CWindow::create(makeUnique<CWaylandBackend>(xdg));
        window->m_monitor = m_monitor;
        window->positionAnimation()->setValueAndWarp(box.pos());
        window->sizeAnimation()->setValueAndWarp(box.size());
        window->m_isMapped = true;
        m_surfaces.push_back(surface);
        m_xdgs.push_back(xdg);
        return window;
    }

    Supplementary::CDragStateController& drag() {
        return *Layout::mgr()->dragController();
    }

    void beginSyntheticResizeDrag(SP<ITarget> target, const Vector2D& startXY, const CBox& startBox, eRectCorner corner) {
        auto& d                   = drag();
        d.clearResizeGate();
        d.m_target                = target;
        d.m_dragMode              = MBIND_RESIZE;
        d.m_dragThresholdReached  = true;
        d.m_draggingTiled         = false;
        d.m_splitResizeActive     = false;
        d.m_mouseMoveEventCount   = 1;
        d.m_beginDragXY           = startXY;
        d.m_lastDragXY            = startXY;
        d.m_beginDragPositionXY   = startBox.pos();
        d.m_beginDragSizeXY       = startBox.size();
        d.m_grabbedCorner         = corner;
    }

    std::optional<Vector2D> pendingResizePos() const {
        return Layout::mgr()->dragController()->m_pendingResizePos;
    }

    void triggerResizeTimeout() {
        Layout::mgr()->dragController()->onResizeTimeout();
    }

    void clearDragState() {
        auto& d = drag();
        d.clearResizeGate();
        d.m_target.reset();
        d.m_dragMode = MBIND_INVALID;
    }

    PHLMONITOR                                                 m_monitor;
    std::unique_ptr<wl_display, decltype(&wl_display_destroy)> m_display{nullptr, wl_display_destroy};
    Hyprutils::OS::CFileDescriptor                             m_socket;
    wl_client*                                                 m_client = nullptr;
    uint32_t                                                   m_nextID = 2;
    std::vector<SP<CWLSurfaceResource>>                        m_surfaces;
    std::vector<SP<CXDGSurfaceResource>>                       m_xdgs;

  private:
    UP<Core::CCompositor>                m_previousCompositor;
    UP<EventLoop::CEventLoopManager>     m_previousEventLoop;
    UP<Render::IHyprRenderer>            m_previousRenderer;
    UP<Event::CEventBus>                 m_previousBus;
    UP<Config::CConfigWatcher>           m_previousWatcher;
    UP<Config::IConfigManager>           m_previousConfig;
    UP<Animation::CHyprAnimationManager> m_previousAnimations;
    UP<Config::CAnimationTreeController> m_previousTree;
    UP<Render::CDecorationPositioner>    m_previousPositioner;
    UP<State::CMonitorStateTracker>      m_previousMonitors;
    UP<CWLCompositorProtocol>            m_previousCompositorProtocol;
    UP<CPresentationProtocol>            m_previousPresentation;
    UP<CXDGShellProtocol>                m_previousXDG;
    UP<CFractionalScaleProtocol>         m_previousFractional;
    UP<Desktop::CWindowState>            m_previousWindows;
    UP<Desktop::CFloatStateCache>               m_previousFloatState;
    UP<Fullscreen::CFullscreenController>  m_previousFullscreen;
    UP<Layout::CLayoutManager>             m_previousLayout;
};

TEST_F(CWindowTargetAndDragTest, DesiredGeometryHandlesOffscreenNullMonitorQueryWithoutCrash) {
    // State::monitorState() has no monitors registered, so query().vec(...) returns nullptr.
    const CBox offscreenGeom{5000, 4000, 320, 240};
    auto       window = CWindow::create(makeUnique<CTestX11Backend>(offscreenGeom));
    Desktop::windowState()->removeSafe(window);
    window->m_monitor = m_monitor;

    ASSERT_EQ(State::monitorState()->query().vec(offscreenGeom.middle()).run(), nullptr);

    const auto desired = window->windowTarget()->desiredGeometry();
    ASSERT_TRUE(desired.has_value());
    EXPECT_EQ(desired->size, Vector2D(320, 240));
    ASSERT_TRUE(desired->pos.has_value());
    EXPECT_EQ(*desired->pos, Vector2D(5000, 4000));
}

TEST_F(CWindowTargetAndDragTest, DragResizeThrottleRetainsAndAppliesFinalPointerPosition) {
    *CConfigValue<Config::INTEGER>("binds:drag_threshold").ptr() = 0;
    *CConfigValue<Config::BOOL>("general:snap:enabled").ptr()    = false;

    const auto workspace = Workspace::CRegularWorkspace::create(Workspace::SWorkspaceNumberedID{1}, m_monitor, "layout-test");
    auto       space     = workspace->space();
    auto algo            = CAlgorithm::create(makeUnique<Tiled::CDwindleAlgorithm>(), makeUnique<Floating::CDefaultFloatingAlgorithm>(), space);
    space->setAlgorithmProvider(algo);
    space->recheckWorkArea();

    const CBox initialBox{100, 100, 400, 300};
    auto       window = makeWaylandFloatingWindow(initialBox);
    window->m_workspace = workspace;
    auto target         = window->windowTarget();
    target->setFloatingInitial(true);
    target->assignToSpace(space);
    Layout::mgr()->setTargetGeom(initialBox, target);
    target->warpPositionSize();

    const Vector2D startXY{500, 400};
    beginSyntheticResizeDrag(target, startXY, initialBox, CORNER_BOTTOMRIGHT);

    // First move applies immediately (no previous apply timestamp).
    const Vector2D move1{540, 430};
    drag().mouseMove(move1);
    EXPECT_EQ(target->position().size(), Vector2D(440, 330));

    // Immediate rapid second move within 60Hz refresh window (~16.67ms) is throttled,
    // but must save m_pendingResizePos instead of dropping the final coordinate.
    const Vector2D move2{620, 510};
    drag().mouseMove(move2);
    ASSERT_TRUE(pendingResizePos().has_value());
    EXPECT_EQ(*pendingResizePos(), move2);

    // Sub-pixel jitter relative to m_lastDragXY must NOT wipe m_pendingResizePos.
    drag().mouseMove(move1 + Vector2D{0.25, 0.25});
    ASSERT_TRUE(pendingResizePos().has_value());
    EXPECT_EQ(*pendingResizePos(), move2);

    // When the short throttle timer fires, the saved final coordinate is applied to the pixel.
    triggerResizeTimeout();
    EXPECT_FALSE(pendingResizePos().has_value());
    EXPECT_EQ(target->position().size(), Vector2D(520, 410));

    clearDragState();
    space->remove(target);
}
