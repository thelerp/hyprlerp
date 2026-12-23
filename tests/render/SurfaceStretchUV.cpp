#include <includes.hpp>
#include <gtest/gtest.h>
#include <sys/socket.h>

#define private public
#include <desktop/state/WindowFadeout.hpp>
#include <desktop/view/window/Window.hpp>
#include <layout/supplementary/DragController.hpp>
#include <render/ElementRenderer.hpp>
#undef private
#include "../helpers/TestMocks.hpp"

#include <Compositor.hpp>
#include <animation/AnimationManager.hpp>
#include <config/ConfigValue.hpp>
#include <config/lua/ConfigManager.hpp>
#include <config/shared/animation/AnimationTree.hpp>
#include <config/shared/inotify/ConfigWatcher.hpp>
#include <desktop/state/WindowState.hpp>
#include <desktop/view/window/WaylandBackend.hpp>
#include <event/EventBus.hpp>
#include <layout/LayoutManager.hpp>
#include <eventLoop/EventLoopManager.hpp>
#include <output/Monitor.hpp>
#include <protocols/PresentationTime.hpp>
#include <protocols/XDGDecoration.hpp>
#include <protocols/XDGShell.hpp>
#include <protocols/core/Compositor.hpp>
#include <render/Context.hpp>
#include <render/Framebuffer.hpp>
#include <render/Renderer.hpp>
#include <render/Texture.hpp>
#include <render/pass/SurfacePassElement.hpp>

using namespace Hyprutils::OS;
using namespace Render;

namespace {
    class CStretchTestOutput : public Aquamarine::IOutput {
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

    class CStretchTestTexture : public ITexture {
      public:
        void setTexParameter(GLenum, GLint) override {}
        void allocate(const Vector2D&, uint32_t) override {}
        void update(uint32_t, uint8_t*, uint32_t, const CRegion&) override {}
        bool ok() override {
            return true;
        }
    };

    class CStretchTestFramebuffer : public IFramebuffer {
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

    class CStretchTestElementRenderer : public IElementRenderer {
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

    class CStretchTestRenderer : public TestMocks::CNullRenderer {
      public:
        CStretchTestRenderer() : TestMocks::CNullRenderer(nullptr), m_elements(makeUnique<CStretchTestElementRenderer>()) {}

        WP<IElementRenderer> elementRenderer() override {
            return m_elements;
        }

        UP<CStretchTestElementRenderer> m_elements;
    };

    class SurfaceStretchUVUnit : public ::testing::Test {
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

            m_previousCompositor     = std::move(Core::compositor());
            m_previousEventLoop      = std::move(EventLoop::mgr());
            m_previousRenderer       = std::move(Render::renderer());
            m_previousWindows        = std::move(Desktop::windowState());
            m_previousEventBus       = std::move(Event::bus());
            m_previousWatcher        = std::move(Config::watcher());
            m_previousConfig         = std::move(Config::mgr());
            m_previousAnimations     = std::move(Animation::mgr());
            m_previousTree           = std::move(Config::animationTree());
            m_previousLayout         = std::move(Layout::mgr());
            m_previousPresentation   = std::move(PROTO::presentation);
            m_previousCoreCompositor = std::move(PROTO::compositor);
            m_previousXdgShell       = std::move(PROTO::xdgShell);
            m_previousXdgDecoration  = std::move(PROTO::xdgDecoration);
            m_installedGlobals       = true;

            Event::bus()                           = makeUnique<Event::CEventBus>();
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
            EventLoop::mgr()  = makeUnique<EventLoop::CEventLoopManager>(m_display.get(), Core::compositor()->m_wlEventLoop);
            Config::watcher() = makeUnique<Config::CConfigWatcher>();
            Config::mgr()     = makeUnique<Config::Lua::CConfigManager>();
            CConfigValueBase::flushCaches();
            Animation::mgr()        = makeUnique<Animation::CHyprAnimationManager>();
            Config::animationTree() = makeUnique<Config::CAnimationTreeController>();
            Layout::mgr()           = makeUnique<Layout::CLayoutManager>();
            m_renderer              = new CStretchTestRenderer();
            Render::renderer()      = UP<IHyprRenderer>(m_renderer);
            if (Render::renderer()->m_cursorTicker)
                wl_event_source_timer_update(Render::renderer()->m_cursorTicker, 0);

            PROTO::presentation  = makeUnique<CPresentationProtocol>(&wp_presentation_interface, 2, "stretch-pres");
            PROTO::compositor    = makeUnique<CWLCompositorProtocol>(&wl_compositor_interface, 6, "stretch-comp");
            PROTO::xdgShell      = makeUnique<CXDGShellProtocol>(&xdg_wm_base_interface, 6, "stretch-xdg");
            PROTO::xdgDecoration = makeUnique<CXDGDecorationProtocol>(&zxdg_decoration_manager_v1_interface, 2, "stretch-deco");

            auto output            = makeShared<CStretchTestOutput>();
            output->name           = "stretch-mon";
            m_monitor              = makeShared<Monitor::CMonitor>(output);
            m_monitor->m_self      = m_monitor;
            m_monitor->m_position  = {0, 0};
            m_monitor->m_size      = {1920, 1080};
            m_monitor->m_scale     = 1.0F;
            m_monitor->m_pixelSize = m_monitor->m_transformedSize = {1920, 1080};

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

            *CConfigValue<Config::BOOL>("animations:enabled").ptr() = true;
            Config::animationTree()->setConfigForNode("windowsMove", true, 10.F, "default");
            *CConfigValue<Config::BOOL>("render:expand_undersized_textures").ptr() = true;
        }

        void TearDown() override {
            if (Layout::mgr() && Layout::mgr()->dragController()) {
                Layout::mgr()->dragController()->m_target.reset();
                Layout::mgr()->dragController()->m_dragMode = MBIND_INVALID;
            }
            m_subSurface.reset();
            m_sizeChangeGhost.reset();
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
            Layout::mgr()           = std::move(m_previousLayout);
            Render::renderer()      = std::move(m_previousRenderer);
            Animation::mgr()        = std::move(m_previousAnimations);
            Config::animationTree() = std::move(m_previousTree);
            Config::mgr()           = std::move(m_previousConfig);
            Config::watcher()       = std::move(m_previousWatcher);
            if (Config::mgr())
                CConfigValueBase::flushCaches();
            EventLoop::mgr()       = std::move(m_previousEventLoop);
            Core::compositor()     = std::move(m_previousCompositor);
            Desktop::windowState() = std::move(m_previousWindows);
            Event::bus()           = std::move(m_previousEventBus);
        }

        void startSizeAnimation(const Vector2D& from, const Vector2D& to, bool sizeChange = true) {
            m_window->sizeAnimation()->setConfig(Config::animationTree()->getAnimationPropertyConfig("windowsMove"));
            m_window->sizeAnimation()->setValueAndWarp(from);
            *m_window->sizeAnimation() = to;
            ASSERT_TRUE(m_window->sizeAnimation()->isBeingAnimated());

            if (!sizeChange)
                return;

            m_window->m_monitor = m_monitor;
            m_sizeChangeGhost   = Desktop::CWindowFadeout::createForSizeChange(m_window, makeShared<CStretchTestFramebuffer>(), CBox{{0, 0}, from});
            ASSERT_TRUE(m_sizeChangeGhost);
            m_window->m_sizeChangeGhost = m_sizeChangeGhost;
            ASSERT_TRUE(m_window->sizeChangeAnimationActive());
        }

        void stopSizeAnimation(const Vector2D& size) {
            m_sizeChangeGhost.reset();
            m_window->sizeAnimation()->setValueAndWarp(size);
            ASSERT_FALSE(m_window->sizeAnimation()->isBeingAnimated());
        }

        void setInteractiveResizeDrag(bool active) {
            if (active) {
                Layout::mgr()->dragController()->m_target   = m_window->layoutTarget();
                Layout::mgr()->dragController()->m_dragMode = MBIND_RESIZE;
            } else {
                Layout::mgr()->dragController()->m_target.reset();
                Layout::mgr()->dragController()->m_dragMode = MBIND_INVALID;
            }
        }

        std::unique_ptr<wl_display, decltype(&wl_display_destroy)> m_display{nullptr, wl_display_destroy};
        CFileDescriptor                                            m_socket;
        wl_client*                                                 m_client = nullptr;
        uint32_t                                                   m_nextID = 2;
        PHLMONITOR                                                 m_monitor;
        SP<CXDGWMBase>                                             m_wmBase;
        SP<CWLSurfaceResource>                                     m_wlSurface;
        SP<CWLSurfaceResource>                                     m_subSurface;
        SP<CXDGSurfaceResource>                                    m_xdgSurface;
        SP<CXDGToplevelResource>                                   m_toplevel;
        PHLWINDOW                                                  m_window;
        SP<Desktop::CWindowFadeout>                                m_sizeChangeGhost;
        CStretchTestRenderer*                                      m_renderer = nullptr;

      private:
        bool                                 m_installedGlobals = false;
        UP<Core::CCompositor>                m_previousCompositor;
        UP<EventLoop::CEventLoopManager>     m_previousEventLoop;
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

TEST_F(SurfaceStretchUVUnit, ClientGeometryCropMainAndSubsurfaceStretchDuringCompositorAnimOnly) {
    // 20px CSD shadow margin on all four sides: 340x240 buffer, geometry 20,20 300x200.
    m_wlSurface->m_current.size       = {340, 240};
    m_wlSurface->m_current.bufferSize = {340, 240};
    m_wlSurface->m_current.transform  = WL_OUTPUT_TRANSFORM_NORMAL;
    m_xdgSurface->m_current.geometry  = {20, 20, 300, 200};
    m_xdgSurface->m_events.commit.emit();
    ASSERT_EQ(m_window->clientGeometryCrop(), std::optional<CBox>(CBox{20, 20, 300, 200}));

    m_subSurface                       = makeShared<CWLSurfaceResource>(makeShared<CWlSurface>(m_client, 6, m_nextID++));
    m_subSurface->m_self               = m_subSurface;
    m_subSurface->m_current.size       = {100, 50};
    m_subSurface->m_current.bufferSize = {100, 50};

    auto tex      = makeShared<CStretchTestTexture>();
    tex->m_size   = {340, 240};
    tex->m_opaque = true;

    auto makeMainElem = [&](const Vector2D& boxSize) {
        return makeShared<CSurfacePassElement>(CSurfacePassElement::SRenderData{
            .pMonitor    = m_monitor,
            .pos         = {100, 100},
            .localPos    = {0, 0},
            .surface     = m_wlSurface,
            .texture     = tex,
            .mainSurface = true,
            .w           = boxSize.x,
            .h           = boxSize.y,
            .dontRound   = true,
            .pWindow     = m_window,
        });
    };
    auto makeSubElem = [&](const Vector2D& boxSize) {
        return makeShared<CSurfacePassElement>(CSurfacePassElement::SRenderData{
            .pMonitor    = m_monitor,
            .pos         = {100, 100},
            .localPos    = {40, 30},
            .surface     = m_subSurface,
            .texture     = tex,
            .mainSurface = false,
            .w           = boxSize.x,
            .h           = boxSize.y,
            .dontRound   = true,
            .pWindow     = m_window,
        });
    };

    // 1. Steady-state (not size-animating): main surface is 1:1 clamped to min(CROP, box), subsurface is unscaled.
    stopSizeAnimation({300, 200});
    EXPECT_EQ(makeMainElem({600, 400})->getTexBox(), CBox(100, 100, 300, 200));
    EXPECT_EQ(makeSubElem({600, 400})->getTexBox(), CBox(140, 130, 100, 50));

    // 2. Compositor size animation: main surface stretches to {600, 400} and UVs stay strictly inside CROP (never sampling margin).
    startSizeAnimation({300, 200}, {600, 400});
    auto mainAnimElem = makeMainElem({600, 400});
    EXPECT_EQ(mainAnimElem->getTexBox(), CBox(100, 100, 600, 400));

    m_renderer->m_elements->m_lastTex.reset();
    CRenderContext ctx;
    ctx.m_data.pMonitor = m_monitor;
    ctx.m_data.damage   = CRegion{0, 0, 1920, 1080};
    m_renderer->m_elements->drawElement(ctx, mainAnimElem, ctx.m_data.damage);
    ASSERT_TRUE(m_renderer->m_elements->m_lastTex.has_value());
    EXPECT_EQ(m_renderer->m_elements->m_lastTex->box, CBox(100, 100, 600, 400));
    EXPECT_NEAR(m_renderer->m_elements->m_lastTex->uvTL.x, 20.0 / 340.0, 1e-6);
    EXPECT_NEAR(m_renderer->m_elements->m_lastTex->uvTL.y, 20.0 / 240.0, 1e-6);
    EXPECT_NEAR(m_renderer->m_elements->m_lastTex->uvBR.x, 320.0 / 340.0, 1e-6);
    EXPECT_NEAR(m_renderer->m_elements->m_lastTex->uvBR.y, 220.0 / 240.0, 1e-6);

    // Subsurface scales by K = {600/300, 400/200} = {2, 2} around CROP origin {0, 0}.
    EXPECT_EQ(makeSubElem({600, 400})->getTexBox(), CBox(180, 160, 200, 100));

    // 3. Interactive MBIND_RESIZE drag excludes stretching even if sizeAnimation()->isBeingAnimated() is true.
    setInteractiveResizeDrag(true);
    EXPECT_EQ(makeMainElem({600, 400})->getTexBox(), CBox(100, 100, 300, 200));
    EXPECT_EQ(makeSubElem({600, 400})->getTexBox(), CBox(140, 130, 100, 50));
    setInteractiveResizeDrag(false);
}

TEST_F(SurfaceStretchUVUnit, ViewportSourceSuppressesExpandAndCropDuringCompositorSizeAnimation) {
    // Chromium/Electron pattern: oversized 1920x1080 buffer with wp_viewport.set_source(0, 0, 640, 400).
    m_wlSurface->m_current.size                    = {640, 400};
    m_wlSurface->m_current.bufferSize              = {1920, 1080};
    m_wlSurface->m_current.transform               = WL_OUTPUT_TRANSFORM_NORMAL;
    m_wlSurface->m_current.scale                   = 1;
    m_wlSurface->m_current.viewport.hasSource      = true;
    m_wlSurface->m_current.viewport.source         = {0, 0, 640, 400};
    m_wlSurface->m_current.viewport.hasDestination = false;
    m_xdgSurface->m_current.geometry               = {0, 0, 640, 400};
    m_xdgSurface->m_events.commit.emit();
    ASSERT_EQ(m_window->clientGeometryCrop(), std::nullopt);

    auto calcUV = [&](const Vector2D& projSize) {
        CRenderContext ctx;
        ctx.m_data.pMonitor = m_monitor;
        m_renderer->m_elements->calculateUVForSurface(ctx, m_window, m_wlSurface, m_monitor, true, projSize, false);
        return std::pair{ctx.m_data.primarySurfaceUVTopLeft, ctx.m_data.primarySurfaceUVBottomRight};
    };

    const Vector2D EXPECTED_TL{0.0, 0.0};
    const Vector2D EXPECTED_BR{640.0 / 1920.0, 400.0 / 1080.0};

    // 1. Steady-state oversized box (1280x800): expand_undersized_textures pushes uvBR past viewport source into padding.
    stopSizeAnimation({640, 400});
    {
        const auto [tl, br] = calcUV({1280, 800});
        EXPECT_NEAR(tl.x, 0.0, 1e-6);
        EXPECT_NEAR(tl.y, 0.0, 1e-6);
        EXPECT_NEAR(br.x, 1280.0 / 1920.0, 1e-6);
        EXPECT_NEAR(br.y, 800.0 / 1080.0, 1e-6);
    }

    // 2. Steady-state undersized box (320x200): crops uvBR down to 320/1920 x 200/1080.
    {
        const auto [tl, br] = calcUV({320, 200});
        EXPECT_NEAR(tl.x, 0.0, 1e-6);
        EXPECT_NEAR(br.x, 320.0 / 1920.0, 1e-6);
        EXPECT_NEAR(br.y, 200.0 / 1080.0, 1e-6);
    }

    // 3. During compositor size animation: BOTH expand_undersized_textures (grow) AND undersized crop (shrink) are suppressed!
    startSizeAnimation({640, 400}, {1920, 1080});
    {
        const auto [tl, br] = calcUV({1280, 800});
        EXPECT_NEAR(tl.x, EXPECTED_TL.x, 1e-6);
        EXPECT_NEAR(tl.y, EXPECTED_TL.y, 1e-6);
        EXPECT_NEAR(br.x, EXPECTED_BR.x, 1e-6);
        EXPECT_NEAR(br.y, EXPECTED_BR.y, 1e-6);
    }
    {
        const auto [tl, br] = calcUV({320, 200});
        EXPECT_NEAR(tl.x, EXPECTED_TL.x, 1e-6);
        EXPECT_NEAR(tl.y, EXPECTED_TL.y, 1e-6);
        EXPECT_NEAR(br.x, EXPECTED_BR.x, 1e-6);
        EXPECT_NEAR(br.y, EXPECTED_BR.y, 1e-6);
    }

    // 4. During interactive MBIND_RESIZE drag: upstream 1:1 expansion / cropping rules are preserved.
    setInteractiveResizeDrag(true);
    {
        const auto [tl, br] = calcUV({1280, 800});
        EXPECT_NEAR(br.x, 1280.0 / 1920.0, 1e-6);
        EXPECT_NEAR(br.y, 800.0 / 1080.0, 1e-6);
    }
    {
        const auto [tl, br] = calcUV({320, 200});
        EXPECT_NEAR(br.x, 320.0 / 1920.0, 1e-6);
        EXPECT_NEAR(br.y, 200.0 / 1080.0, 1e-6);
    }
    setInteractiveResizeDrag(false);
}

TEST_F(SurfaceStretchUVUnit, PlainRelayoutSizeAnimationKeepsExpandAndCrop) {
    m_wlSurface->m_current.size                    = {640, 400};
    m_wlSurface->m_current.bufferSize              = {1920, 1080};
    m_wlSurface->m_current.transform               = WL_OUTPUT_TRANSFORM_NORMAL;
    m_wlSurface->m_current.scale                   = 1;
    m_wlSurface->m_current.viewport.hasSource      = true;
    m_wlSurface->m_current.viewport.source         = {0, 0, 640, 400};
    m_wlSurface->m_current.viewport.hasDestination = false;
    m_xdgSurface->m_current.geometry               = {0, 0, 640, 400};
    m_xdgSurface->m_events.commit.emit();

    auto calcUV = [&](const Vector2D& projSize) {
        CRenderContext ctx;
        ctx.m_data.pMonitor = m_monitor;
        m_renderer->m_elements->calculateUVForSurface(ctx, m_window, m_wlSurface, m_monitor, true, projSize, false);
        return std::pair{ctx.m_data.primarySurfaceUVTopLeft, ctx.m_data.primarySurfaceUVBottomRight};
    };

    stopSizeAnimation({640, 400});
    const auto STEADY = calcUV({1280, 800});
    EXPECT_GT(STEADY.second.x, 640.0 / 1920.0);

    startSizeAnimation({640, 400}, {1920, 1080}, false);
    EXPECT_FALSE(m_window->sizeChangeAnimationActive());
    EXPECT_EQ(calcUV({1280, 800}), STEADY);

    startSizeAnimation({640, 400}, {1920, 1080});
    EXPECT_TRUE(m_window->sizeChangeAnimationActive());
    EXPECT_NEAR(calcUV({1280, 800}).second.x, 640.0 / 1920.0, 1e-6);
}

TEST_F(SurfaceStretchUVUnit, GeometryCropPixelExactSnapPreservedAtSteadyStateAndBypassedDuringAnim) {
    m_monitor->m_scale     = 1.5F;
    m_monitor->m_pixelSize = m_monitor->m_transformedSize = {2880, 1620};
    m_wlSurface->m_current.viewport.hasDestination        = true;
    m_wlSurface->m_current.viewport.destination           = {300, 300};
    m_wlSurface->m_current.size                           = {300, 300};
    m_wlSurface->m_current.bufferSize                     = {450, 450};
    m_wlSurface->m_current.transform                      = WL_OUTPUT_TRANSFORM_NORMAL;
    m_xdgSurface->m_current.geometry                      = {25, 25, 250, 250};
    m_xdgSurface->m_events.commit.emit();
    ASSERT_EQ(m_window->clientGeometryCrop(), std::optional<CBox>(CBox{25, 25, 250, 250}));

    auto calcCropUV = [&](const Vector2D& projSize) {
        CRenderContext ctx;
        ctx.m_data.pMonitor = m_monitor;
        m_renderer->m_elements->calculateUVForSurface(ctx, m_window, m_wlSurface, m_monitor, true, projSize, false);
        return std::pair{ctx.m_data.primarySurfaceUVTopLeft, ctx.m_data.primarySurfaceUVBottomRight};
    };

    // Steady-state at 250 * 1.5 = 375px -> pixel-exact snap ORIGIN = round(25 * 1.5) = 38, END = 38 + 375 = 413.
    stopSizeAnimation({250, 250});
    {
        const auto [tl, br] = calcCropUV({375, 375});
        EXPECT_NEAR(tl.x, 38.0 / 450.0, 1e-6);
        EXPECT_NEAR(tl.y, 38.0 / 450.0, 1e-6);
        EXPECT_NEAR(br.x, 413.0 / 450.0, 1e-6);
        EXPECT_NEAR(br.y, 413.0 / 450.0, 1e-6);
    }

    // During compositor size animation -> pixel-exact snap is bypassed in favor of proportional UVs even at {375, 375}.
    startSizeAnimation({250, 250}, {500, 500});
    {
        const auto [tl, br] = calcCropUV({375, 375});
        EXPECT_NEAR(tl.x, 25.0 / 300.0, 1e-6);
        EXPECT_NEAR(tl.y, 25.0 / 300.0, 1e-6);
        EXPECT_NEAR(br.x, 275.0 / 300.0, 1e-6);
        EXPECT_NEAR(br.y, 275.0 / 300.0, 1e-6);
    }

    // Interactive resize drag restores steady-state pixel-exact snap.
    setInteractiveResizeDrag(true);
    {
        const auto [tl, br] = calcCropUV({375, 375});
        EXPECT_NEAR(tl.x, 38.0 / 450.0, 1e-6);
        EXPECT_NEAR(br.x, 413.0 / 450.0, 1e-6);
    }
    setInteractiveResizeDrag(false);
}
