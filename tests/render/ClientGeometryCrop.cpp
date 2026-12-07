#include <Compositor.hpp>
#include <animation/AnimationManager.hpp>
#include <config/ConfigValue.hpp>
#include <config/lua/ConfigManager.hpp>
#include <config/shared/animation/AnimationTree.hpp>
#include <config/shared/inotify/ConfigWatcher.hpp>
#include <desktop/state/WindowState.hpp>
#include <desktop/view/window/WaylandBackend.hpp>
#include <desktop/view/window/Window.hpp>
#include <event/EventBus.hpp>
#include <layout/LayoutManager.hpp>
#include <managers/eventLoop/EventLoopManager.hpp>
#include <output/Monitor.hpp>
#include <protocols/PresentationTime.hpp>
#include <protocols/XDGDecoration.hpp>
#include <protocols/XDGShell.hpp>
#include <protocols/core/Compositor.hpp>
#include <render/Context.hpp>
#include <render/ElementRenderer.hpp>
#include <render/Renderer.hpp>
#include <render/Texture.hpp>
#include <render/pass/SurfacePassElement.hpp>

#include <array>
#include <cmath>
#include <memory>
#include <optional>
#include <sys/socket.h>
#include <utility>

#include <gtest/gtest.h>
#include "../helpers/LerpTestMocks.hpp"

using namespace Hyprutils::OS;
using namespace Render;

namespace {
    class CCropTestOutput : public Aquamarine::IOutput {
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

    class CCropTestTexture : public ITexture {
      public:
        void setTexParameter(GLenum, GLint) override {}
        void allocate(const Vector2D&, uint32_t) override {}
        void update(uint32_t, uint8_t*, uint32_t, const CRegion&) override {}
        bool ok() override {
            return true;
        }
    };

    class CCropTestElementRenderer : public IElementRenderer {
      public:
        struct SCapturedTex {
            Vector2D uvTL;
            Vector2D uvBR;
            CBox     box;
        };

        std::optional<SCapturedTex> m_lastTex;

      private:
        void draw(CRenderContext&, WP<CBorderPassElement>, const CRegion&) override {}
        void draw(CRenderContext&, WP<CClearPassElement>, const CRegion&) override {}
        void draw(CRenderContext&, WP<CFramebufferElement>, const CRegion&) override {}
        void draw(CRenderContext&, WP<CPreBlurElement>, const CRegion&) override {}
        void draw(CRenderContext&, WP<CRectPassElement>, const CRegion&) override {}
        void draw(CRenderContext&, WP<CShadowPassElement>, const CRegion&) override {}
        void draw(CRenderContext&, WP<CInnerGlowPassElement>, const CRegion&) override {}
        void draw(CRenderContext& ctx, WP<CTexPassElement> element, const CRegion&) override {
            m_lastTex = SCapturedTex{
                .uvTL = ctx.m_data.primarySurfaceUVTopLeft,
                .uvBR = ctx.m_data.primarySurfaceUVBottomRight,
                .box  = element->m_data.box,
            };
        }
        void draw(CRenderContext&, WP<CTextureMatteElement>, const CRegion&) override {}
    };

    class CCropTestRenderer : public LerpTest::CNullRenderer {
      public:
        CCropTestRenderer() : LerpTest::CNullRenderer(nullptr), m_elements(makeUnique<CCropTestElementRenderer>()) {}

        WP<IElementRenderer> elementRenderer() override {
            return m_elements;
        }

        UP<CCropTestElementRenderer> m_elements;
    };

    class CClientGeometryCropTest : public ::testing::Test {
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

            m_previousCompositor     = std::move(g_pCompositor);
            m_previousEventLoop      = std::move(g_pEventLoopManager);
            m_previousRenderer       = std::move(g_pHyprRenderer);
            m_previousWindows        = std::move(Desktop::windowState());
            m_previousEventBus       = std::move(Event::bus());
            m_previousWatcher        = std::move(Config::watcher());
            m_previousConfig         = std::move(Config::mgr());
            m_previousAnimations     = std::move(Animation::mgr());
            m_previousTree           = std::move(Config::animationTree());
            m_previousLayout         = std::move(g_layoutManager);
            m_previousPresentation   = std::move(PROTO::presentation);
            m_previousCoreCompositor = std::move(PROTO::compositor);
            m_previousXdgShell       = std::move(PROTO::xdgShell);
            m_previousXdgDecoration  = std::move(PROTO::xdgDecoration);
            m_installedGlobals       = true;

            Event::bus()                      = makeUnique<Event::CEventBus>();
            Desktop::windowState()            = makeUnique<Desktop::CWindowState>();
            g_pCompositor                     = makeUnique<CCompositor>(true);
            g_pCompositor->m_wlDisplay        = m_display.get();
            g_pCompositor->m_wlEventLoop      = wl_display_get_event_loop(m_display.get());
            g_pCompositor->m_drm.fd           = -1;
            g_pCompositor->m_drmRenderNode.fd = -1;
            g_pCompositor->m_instancePath     = std::string(128, 'x');
            Aquamarine::SBackendImplementationOptions backend;
            backend.backendType        = Aquamarine::AQ_BACKEND_NULL;
            g_pCompositor->m_aqBackend = Aquamarine::CBackend::create({backend}, Aquamarine::SBackendOptions{});
            ASSERT_TRUE(g_pCompositor->m_aqBackend);
            g_pEventLoopManager = makeUnique<CEventLoopManager>(m_display.get(), g_pCompositor->m_wlEventLoop);
            Config::watcher()   = makeUnique<Config::CConfigWatcher>();
            Config::mgr()       = makeUnique<Config::Lua::CConfigManager>();
            CConfigValueBase::flushCaches();
            Animation::mgr()        = makeUnique<Animation::CHyprAnimationManager>();
            Config::animationTree() = makeUnique<Config::CAnimationTreeController>();
            g_layoutManager         = makeUnique<Layout::CLayoutManager>();
            m_renderer              = new CCropTestRenderer();
            g_pHyprRenderer         = UP<IHyprRenderer>(m_renderer);
            if (g_pHyprRenderer->m_cursorTicker)
                wl_event_source_timer_update(g_pHyprRenderer->m_cursorTicker, 0);

            PROTO::presentation  = makeUnique<CPresentationProtocol>(&wp_presentation_interface, 2, "crop-test-presentation");
            PROTO::compositor    = makeUnique<CWLCompositorProtocol>(&wl_compositor_interface, 6, "crop-test-compositor");
            PROTO::xdgShell      = makeUnique<CXDGShellProtocol>(&xdg_wm_base_interface, 6, "crop-test-xdg-shell");
            PROTO::xdgDecoration = makeUnique<CXDGDecorationProtocol>(&zxdg_decoration_manager_v1_interface, 2, "crop-test-xdg-deco");

            auto output            = makeShared<CCropTestOutput>();
            output->name           = "crop-test-monitor";
            m_monitor              = makeShared<Monitor::CMonitor>(output);
            m_monitor->m_self      = m_monitor;
            m_monitor->m_size      = {1920, 1080};
            m_monitor->m_scale     = 1.5F;
            m_monitor->m_pixelSize = m_monitor->m_transformedSize = {2880, 1620};

            m_wmBase                 = makeShared<CXDGWMBase>(makeShared<CXdgWmBase>(m_client, 6, m_nextID++));
            m_wmBase->m_self         = m_wmBase;
            m_wlSurface              = makeShared<CWLSurfaceResource>(makeShared<CWlSurface>(m_client, 6, m_nextID++));
            m_wlSurface->m_self      = m_wlSurface;
            m_xdgSurface             = makeShared<CXDGSurfaceResource>(makeShared<CXdgSurface>(m_client, 6, m_nextID++), m_wmBase, m_wlSurface);
            m_xdgSurface->m_self     = m_xdgSurface;
            m_toplevel               = makeShared<CXDGToplevelResource>(makeShared<CXdgToplevel>(m_client, 6, m_nextID++), m_xdgSurface);
            m_toplevel->m_self       = m_toplevel;
            m_xdgSurface->m_toplevel = m_toplevel;

            m_window = Desktop::View::CWindow::create(makeUnique<Desktop::View::CWaylandBackend>(m_xdgSurface));
            Desktop::windowState()->removeSafe(m_window);
        }

        void TearDown() override {
            m_window.reset();
            m_toplevel.reset();
            m_xdgSurface.reset();
            m_wlSurface.reset();
            m_wmBase.reset();
            m_monitor.reset();
            if (m_display)
                wl_display_destroy_clients(m_display.get());
            if (!m_installedGlobals)
                return;

            PROTO::xdgDecoration    = std::move(m_previousXdgDecoration);
            PROTO::xdgShell         = std::move(m_previousXdgShell);
            PROTO::compositor       = std::move(m_previousCoreCompositor);
            PROTO::presentation     = std::move(m_previousPresentation);
            g_layoutManager         = std::move(m_previousLayout);
            g_pHyprRenderer         = std::move(m_previousRenderer);
            Animation::mgr()        = std::move(m_previousAnimations);
            Config::animationTree() = std::move(m_previousTree);
            Config::mgr()           = std::move(m_previousConfig);
            Config::watcher()       = std::move(m_previousWatcher);
            if (Config::mgr())
                CConfigValueBase::flushCaches();
            g_pEventLoopManager    = std::move(m_previousEventLoop);
            g_pCompositor          = std::move(m_previousCompositor);
            Desktop::windowState() = std::move(m_previousWindows);
            Event::bus()           = std::move(m_previousEventBus);
        }

        void setGeometryAndCommit(const CBox& geom, const Vector2D& surfSize, const Vector2D& bufferSize) {
            m_wlSurface->m_current.size       = surfSize;
            m_wlSurface->m_current.bufferSize = bufferSize;
            m_wlSurface->m_current.transform  = WL_OUTPUT_TRANSFORM_NORMAL;
            m_xdgSurface->m_current.geometry  = geom;
            m_xdgSurface->m_events.commit.emit();
        }

        std::unique_ptr<wl_display, decltype(&wl_display_destroy)> m_display{nullptr, wl_display_destroy};
        CFileDescriptor                                            m_socket;
        wl_client*                                                 m_client = nullptr;
        uint32_t                                                   m_nextID = 2;
        PHLMONITOR                                                 m_monitor;
        SP<CXDGWMBase>                                             m_wmBase;
        SP<CWLSurfaceResource>                                     m_wlSurface;
        SP<CXDGSurfaceResource>                                    m_xdgSurface;
        SP<CXDGToplevelResource>                                   m_toplevel;
        PHLWINDOW                                                  m_window;
        CCropTestRenderer*                                         m_renderer = nullptr;

      private:
        bool                                 m_installedGlobals = false;
        UP<CCompositor>                      m_previousCompositor;
        UP<CEventLoopManager>                m_previousEventLoop;
        UP<IHyprRenderer>                    m_previousRenderer;
        UP<Desktop::CWindowState>            m_previousWindows;
        UP<Event::CEventBus>                 m_previousEventBus;
        UP<Config::CConfigWatcher>           m_previousWatcher;
        UP<Config::IConfigManager>           m_previousConfig;
        UP<Animation::CHyprAnimationManager> m_previousAnimations;
        UP<Config::CAnimationTreeController> m_previousTree;
        UP<Layout::CLayoutManager>           m_previousLayout;
        UP<CPresentationProtocol>            m_previousPresentation;
        UP<CWLCompositorProtocol>            m_previousCoreCompositor;
        UP<CXDGShellProtocol>                m_previousXdgShell;
        UP<CXDGDecorationProtocol>           m_previousXdgDecoration;
    };
}

TEST_F(CClientGeometryCropTest, CropIntersectionReturnsNulloptUnlessStrictSubRect) {
    // Full surface equals geometry -> nullopt
    setGeometryAndCommit({0, 0, 300, 300}, {300, 300}, {300, 300});
    EXPECT_EQ(m_window->clientGeometryCrop(), std::nullopt);

    // Empty geometry -> nullopt
    setGeometryAndCommit({0, 0, 0, 0}, {300, 300}, {300, 300});
    EXPECT_EQ(m_window->clientGeometryCrop(), std::nullopt);

    // Disjoint geometry -> empty intersection -> nullopt
    setGeometryAndCommit({400, 400, 100, 100}, {300, 300}, {300, 300});
    EXPECT_EQ(m_window->clientGeometryCrop(), std::nullopt);

    // Strict sub-rect -> returns intersection and shifts surfaceOrigin
    setGeometryAndCommit({20, 20, 260, 260}, {300, 300}, {300, 300});
    EXPECT_EQ(m_window->clientGeometryCrop(), std::optional<CBox>(CBox{20, 20, 260, 260}));

    // Geometry extending past surface is clamped to surface bounds
    setGeometryAndCommit({20, 20, 400, 400}, {300, 300}, {300, 300});
    EXPECT_EQ(m_window->clientGeometryCrop(), std::optional<CBox>(CBox{20, 20, 280, 280}));
}

TEST_F(CClientGeometryCropTest, ServerDecoratedWindowHasNoGeometryCrop) {
    // Bind zxdg_decoration_manager_v1 and request a toplevel decoration (defaults to SERVER_SIDE).
    const uint32_t mgrID = m_nextID++;
    PROTO::xdgDecoration->bindManager(m_client, nullptr, 1, mgrID);
    const uint32_t          decoID     = m_nextID++;
    std::array<uint32_t, 4> getDecoMsg = {
        mgrID,
        sc<uint32_t>(4 * sizeof(uint32_t) << 16) | 1U, // zxdg_decoration_manager_v1.get_toplevel_decoration
        decoID,
        wl_resource_get_id(m_toplevel->resource()),
    };
    ASSERT_EQ(send(m_socket.get(), getDecoMsg.data(), sizeof(getDecoMsg), MSG_NOSIGNAL), sc<ssize_t>(sizeof(getDecoMsg)));
    ASSERT_EQ(wl_event_loop_dispatch(wl_display_get_event_loop(m_display.get()), 0), 0);

    setGeometryAndCommit({20, 20, 260, 260}, {300, 300}, {300, 300});
    EXPECT_FALSE(m_window->backend().clientDecorated());
    EXPECT_EQ(m_window->clientGeometryCrop(), std::nullopt);
}

TEST_F(CClientGeometryCropTest, FractionalScalePixelSnapAndMidResizeFallback) {
    // Odd logical offset (25, 25) on 300x300 surface with 450x450 buffer at scale 1.5 -> 37.5 buffer px.
    m_wlSurface->m_current.viewport.hasDestination = true;
    m_wlSurface->m_current.viewport.destination    = {300, 300};
    setGeometryAndCommit({25, 25, 250, 250}, {300, 300}, {450, 450});
    ASSERT_EQ(m_window->clientGeometryCrop(), std::optional<CBox>(CBox{25, 25, 250, 250}));

    auto tex      = makeShared<CCropTestTexture>();
    tex->m_size   = {450, 450};
    tex->m_opaque = true;

    auto renderCrop = [&](const Vector2D& boxSize) {
        m_renderer->m_elements->m_lastTex.reset();
        CRenderContext ctx;
        ctx.m_data.pMonitor = m_monitor;
        ctx.m_data.damage   = CRegion{0, 0, 2880, 1620};
        auto elem           = makeShared<CSurfacePassElement>(CSurfacePassElement::SRenderData{
            .pMonitor    = m_monitor,
            .pos         = {100, 100},
            .surface     = m_wlSurface,
            .texture     = tex,
            .mainSurface = true,
            .w           = boxSize.x,
            .h           = boxSize.y,
            .dontRound   = true,
            .pWindow     = m_window,
        });
        m_renderer->m_elements->drawElement(ctx, elem, ctx.m_data.damage);
        return m_renderer->m_elements->m_lastTex;
    };

    // Aligned: projSize = 250 * 1.5 = 375 px -> snaps ORIGIN = round(25 * 1.5) = 38, END = 38 + 375 = 413.
    const auto snapped = renderCrop({250, 250});
    ASSERT_TRUE(snapped.has_value());
    EXPECT_NEAR(snapped->uvTL.x, 38.0 / 450.0, 1e-6);
    EXPECT_NEAR(snapped->uvTL.y, 38.0 / 450.0, 1e-6);
    EXPECT_NEAR(snapped->uvBR.x, 413.0 / 450.0, 1e-6);
    EXPECT_NEAR(snapped->uvBR.y, 413.0 / 450.0, 1e-6);

    // Mid-resize fallback: window box (200x200 -> projSize 300px) differs from crop.size * scale (375px) by > 2 px.
    const auto fallback = renderCrop({200, 200});
    ASSERT_TRUE(fallback.has_value());
    EXPECT_NEAR(fallback->uvTL.x, 25.0 / 300.0, 1e-6);
    EXPECT_NEAR(fallback->uvTL.y, 25.0 / 300.0, 1e-6);
    EXPECT_NEAR(fallback->uvBR.x, 275.0 / 300.0, 1e-6);
    EXPECT_NEAR(fallback->uvBR.y, 275.0 / 300.0, 1e-6);
}
