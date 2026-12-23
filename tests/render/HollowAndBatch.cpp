#include <includes.hpp>
#include <gtest/gtest.h>

#define private public
#include <desktop/view/window/Window.hpp>
#undef private
#include "../helpers/TestMocks.hpp"

#include <Compositor.hpp>
#include <animation/AnimationManager.hpp>
#include <config/ConfigValue.hpp>
#include <config/lua/ConfigManager.hpp>
#include <config/shared/animation/AnimationTree.hpp>
#include <config/shared/complex/CornersData.hpp>
#include <config/shared/inotify/ConfigWatcher.hpp>
#include <config/shared/workspace/WorkspaceRuleManager.hpp>
#include <config/supplementary/jeremy/Jeremy.hpp>
#include <desktop/state/FocusState.hpp>
#include <desktop/state/WindowState.hpp>
#include <event/EventBus.hpp>
#include <eventLoop/EventLoopManager.hpp>
#include <fullscreen/FullscreenController.hpp>
#include <ipc/s2/S2.hpp>
#include <layout/LayoutManager.hpp>
#include <layout/supplementary/WorkspaceAlgoMatcher.hpp>
#include <output/Monitor.hpp>
#include <protocols/PresentationTime.hpp>
#include <protocols/XDGShell.hpp>
#include <protocols/core/Compositor.hpp>
#include <render/Context.hpp>
#include <render/OpenGL.hpp>
#include <render/ShaderLoader.hpp>
#include <render/ShaderManifest.hpp>
#include <render/decorations/CHyprDropShadowDecoration.hpp>
#include <render/decorations/CHyprInnerGlowDecoration.hpp>
#include <render/decorations/DecorationPositioner.hpp>
#include <render/gl/ShadowNinePatch.hpp>
#include <render/pass/BorderPassElement.hpp>
#include <render/pass/InnerGlowPassElement.hpp>
#include <render/pass/Pass.hpp>
#include <render/pass/ShadowPassElement.hpp>
#include <state/MonitorState.hpp>
#include <state/workspace/State.hpp>

#include <aquamarine/backend/Backend.hpp>
#include <glslang/Include/glslang_c_interface.h>
#include <glslang/Public/resource_limits_c.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <format>
#include <map>
#include <memory>
#include <string>
#include <vector>

using namespace Desktop::View;
using namespace Render;

namespace {

    CRegion regionFromRects(const std::vector<pixman_box32_t>& rects) {
        CRegion reg;
        for (const auto& r : rects)
            reg.add(CBox{sc<double>(r.x1), sc<double>(r.y1), sc<double>(r.x2 - r.x1), sc<double>(r.y2 - r.y1)});
        return reg;
    }

    bool regionsEqual(const CRegion& a, const CRegion& b) {
        return a.copy().subtract(b).empty() && b.copy().subtract(a).empty();
    }

    // Reference implementation matching src/render/shaders/glsl/shadow.glsl directly.
    float referenceShadowGlslAlpha(float pixX, float pixY, float fullW, float fullH, float range, float radius, float roundingPower, float shadowPower, bool hasCutout,
                                   float cutoutInset, float cutoutRadius) {
        auto distRounding = [roundingPower](float ax, float ay) {
            if (std::abs(roundingPower - 2.0F) < 1e-3F)
                return std::hypot(ax, ay);
            return std::pow(std::pow(ax, roundingPower) + std::pow(ay, roundingPower), 1.0F / roundingPower);
        };
        auto falloff = [shadowPower](float t) { return std::pow(t, shadowPower); };

        if (hasCutout) {
            const float tlx = cutoutInset;
            const float tly = cutoutInset;
            const float brx = fullW - cutoutInset;
            const float bry = fullH - cutoutInset;
            if (pixX >= tlx && pixX <= brx && pixY >= tly && pixY <= bry) {
                const float cx = (tlx + brx) * 0.5F;
                const float cy = (tly + bry) * 0.5F;
                const float hx = (brx - tlx) * 0.5F;
                const float hy = (bry - tly) * 0.5F;
                const float r  = std::min(cutoutRadius, std::min(hx, hy));
                if (r <= 0.0F)
                    return 0.0F;
                const float dx = std::abs(pixX - cx) - (hx - r);
                const float dy = std::abs(pixY - cy) - (hy - r);
                if (dx <= 0.0F || dy <= 0.0F || distRounding(dx, dy) <= r)
                    return 0.0F;
            }
        }

        const float tlx = range;
        const float tly = range;
        const float brx = fullW - range;
        const float bry = fullH - range;
        const float relX = pixX - (tlx + brx) * 0.5F;
        const float relY = pixY - (tly + bry) * 0.5F;
        const float chx  = (brx - tlx) * 0.5F - radius;
        const float chy  = (bry - tly) * 0.5F - radius;
        const float cdx  = std::abs(relX) - chx;
        const float cdy  = std::abs(relY) - chy;

        if (cdx > 0.0F && cdy > 0.0F) {
            const float falloffR = range + radius;
            const float d        = distRounding(cdx, cdy);
            if (d > falloffR)
                return 0.0F;
            if (d > falloffR - range)
                return falloff((falloffR - d) / range);
            return 1.0F;
        }

        const float smallest = std::min(std::min(pixX, fullW - pixX), std::min(pixY, fullH - pixY));
        if (smallest < range)
            return falloff(smallest / range);
        return 1.0F;
    }

    float sampleNinePatchBilinear(const std::vector<uint8_t>& tex, int texSize, float u, float v) {
        const float fx = std::clamp(u * sc<float>(texSize) - 0.5F, 0.0F, sc<float>(texSize - 1));
        const float fy = std::clamp(v * sc<float>(texSize) - 0.5F, 0.0F, sc<float>(texSize - 1));
        const int   x0 = sc<int>(std::floor(fx));
        const int   y0 = sc<int>(std::floor(fy));
        const int   x1 = std::min(x0 + 1, texSize - 1);
        const int   y1 = std::min(y0 + 1, texSize - 1);
        const float tx = fx - sc<float>(x0);
        const float ty = fy - sc<float>(y0);

        auto        at = [&](int x, int y) { return sc<float>(tex[sc<size_t>(y) * texSize + x]) / 255.0F; };
        const float a0 = at(x0, y0) * (1.0F - tx) + at(x1, y0) * tx;
        const float a1 = at(x0, y1) * (1.0F - tx) + at(x1, y1) * tx;
        return a0 * (1.0F - ty) + a1 * ty;
    }

    class CHollowTestOutput : public Aquamarine::IOutput {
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

    struct SDrawCounts {
        int border = 0;
        int shadow = 0;
        int glow   = 0;
    };

    class CCountingElementRenderer : public TestMocks::CNullElementRenderer {
      public:
        explicit CCountingElementRenderer(SP<SDrawCounts> counts) : m_counts(std::move(counts)) {}

      protected:
        void draw(Render::CRenderContext&, WP<CBorderPassElement>, const CRegion&) override {
            ++m_counts->border;
        }
        void draw(Render::CRenderContext&, WP<CShadowPassElement>, const CRegion&) override {
            ++m_counts->shadow;
        }
        void draw(Render::CRenderContext&, WP<CInnerGlowPassElement>, const CRegion&) override {
            ++m_counts->glow;
        }

      private:
        SP<SDrawCounts> m_counts;
    };

    struct SCustomRecord {
        bool drawn     = false;
        bool discarded = false;
    };

    class CHollowCustomElement : public IPassElement {
      public:
        CHollowCustomElement(CBox bb, std::optional<CBox> hollow, SP<SCustomRecord> rec) : m_bb(bb), m_hollow(hollow), m_rec(std::move(rec)) {}

        std::vector<UP<IPassElement>> draw(Render::CRenderContext&) override {
            m_rec->drawn = true;
            return {};
        }
        void discard(Render::CRenderContext&) override {
            m_rec->discarded = true;
        }
        bool needsLiveBlur(Render::CRenderContext&) override {
            return false;
        }
        bool needsPrecomputeBlur(Render::CRenderContext&) override {
            return false;
        }
        const char* passName() override {
            return "CHollowCustomElement";
        }
        ePassElementType type() override {
            return EK_CUSTOM;
        }
        std::optional<CBox> boundingBox(Render::CRenderContext&) override {
            return m_bb;
        }
        std::optional<CBox> hollowInterior(Render::CRenderContext&) override {
            return m_hollow;
        }

      private:
        CBox                m_bb;
        std::optional<CBox> m_hollow;
        SP<SCustomRecord>   m_rec;
    };

    class CHollowPassTest : public ::testing::Test {
      protected:
        void SetUp() override {
            m_display.reset(wl_display_create());
            ASSERT_TRUE(m_display);

            m_previousCompositor     = std::move(Core::compositor());
            m_previousEventLoop      = std::move(EventLoop::mgr());
            m_previousSocket2        = std::move(IPC::Socket2::sock());
            m_previousRenderer       = std::move(Render::renderer());
            m_previousDecoPositioner = std::move(Render::decorationPositioner());
            m_previousWindows        = std::move(Desktop::windowState());
            m_previousFocus          = std::move(Desktop::focusState());
            m_previousEventBus       = std::move(Event::bus());
            m_previousWatcher        = std::move(Config::watcher());
            m_previousConfig         = std::move(Config::mgr());
            m_previousAnimations     = std::move(Animation::mgr());
            m_previousTree           = std::move(Config::animationTree());
            m_previousWorkspaceRules = std::move(Config::workspaceRuleMgr());
            m_previousLayout         = std::move(Layout::mgr());
            m_previousAlgoMatcher    = std::move(Layout::Supplementary::algoMatcher());
            m_previousMonitorState   = std::move(State::monitorState());
            m_previousWsState        = std::move(State::Workspace::state());
            m_previousFullscreen     = std::move(Fullscreen::controller());
            m_previousPresentation   = std::move(PROTO::presentation);
            m_previousCoreCompositor = std::move(PROTO::compositor);
            m_previousXdgShell       = std::move(PROTO::xdgShell);
            m_installedGlobals       = true;

            Event::bus()                           = makeUnique<Event::CEventBus>();
            Desktop::windowState()                 = makeUnique<Desktop::CWindowState>();
            Desktop::focusState()                  = makeShared<Desktop::CFocusState>();
            State::monitorState()                  = makeUnique<State::CMonitorStateTracker>();
            State::Workspace::state()              = makeUnique<State::Workspace::CState>();
            Fullscreen::controller()               = makeUnique<Fullscreen::CFullscreenController>();
            Core::compositor()                     = makeUnique<Core::CCompositor>(true);
            Core::compositor()->m_wlDisplay        = m_display.get();
            Core::compositor()->m_wlEventLoop      = wl_display_get_event_loop(m_display.get());
            Core::compositor()->m_drm.fd           = -1;
            Core::compositor()->m_drmRenderNode.fd = -1;
            Core::compositor()->m_explicitConfigPath = "hollow-and-batch-test.lua";

            Aquamarine::SBackendImplementationOptions backendOpts;
            backendOpts.backendType         = Aquamarine::AQ_BACKEND_NULL;
            Core::compositor()->m_aqBackend = Aquamarine::CBackend::create({backendOpts}, Aquamarine::SBackendOptions{});
            ASSERT_TRUE(Core::compositor()->m_aqBackend);

            EventLoop::mgr()     = makeUnique<EventLoop::CEventLoopManager>(m_display.get(), Core::compositor()->m_wlEventLoop);
            IPC::Socket2::sock() = makeUnique<IPC::Socket2::CSocket2>();
            Config::Supplementary::Jeremy::flushCachedCfgPath();
            Config::watcher()                    = makeUnique<Config::CConfigWatcher>();
            Config::mgr()                        = makeUnique<Config::Lua::CConfigManager>();
            CConfigValueBase::flushCaches();
            Animation::mgr()                     = makeUnique<Animation::CHyprAnimationManager>();
            Config::animationTree()              = makeUnique<Config::CAnimationTreeController>();
            Config::workspaceRuleMgr()           = makeUnique<Config::CWorkspaceRuleManager>();
            Layout::mgr()                        = makeUnique<Layout::CLayoutManager>();
            Layout::Supplementary::algoMatcher() = makeUnique<Layout::Supplementary::CWorkspaceAlgoMatcher>();
            Render::decorationPositioner()       = makeUnique<Render::CDecorationPositioner>();

            m_counts           = makeShared<SDrawCounts>();
            Render::renderer() = makeUnique<TestMocks::CNullRenderer>(makeUnique<CCountingElementRenderer>(m_counts));
            if (Render::renderer()->m_cursorTicker)
                wl_event_source_timer_update(Render::renderer()->m_cursorTicker, 0);

            PROTO::presentation = makeUnique<CPresentationProtocol>(&wp_presentation_interface, 2, "hollow-test-presentation");
            PROTO::compositor   = makeUnique<CWLCompositorProtocol>(&wl_compositor_interface, 6, "hollow-test-compositor");
            PROTO::xdgShell     = makeUnique<CXDGShellProtocol>(&xdg_wm_base_interface, 6, "hollow-test-shell");

            m_monitor                    = makeShared<Monitor::CMonitor>(makeShared<CHollowTestOutput>());
            m_monitor->m_self            = m_monitor;
            m_monitor->m_position        = {0, 0};
            m_monitor->m_size            = {1000, 1000};
            m_monitor->m_transformedSize = {1000, 1000};
            m_monitor->m_scale           = 1.F;
        }

        void TearDown() override {
            m_monitor.reset();
            if (!m_installedGlobals)
                return;

            PROTO::xdgShell                      = std::move(m_previousXdgShell);
            PROTO::compositor                    = std::move(m_previousCoreCompositor);
            PROTO::presentation                  = std::move(m_previousPresentation);
            Fullscreen::controller()             = std::move(m_previousFullscreen);
            State::Workspace::state()            = std::move(m_previousWsState);
            State::monitorState()                = std::move(m_previousMonitorState);
            Layout::Supplementary::algoMatcher() = std::move(m_previousAlgoMatcher);
            Layout::mgr()                        = std::move(m_previousLayout);
            Config::workspaceRuleMgr()           = std::move(m_previousWorkspaceRules);
            Render::decorationPositioner()       = std::move(m_previousDecoPositioner);
            Render::renderer()                   = std::move(m_previousRenderer);
            Animation::mgr()                     = std::move(m_previousAnimations);
            Config::animationTree()              = std::move(m_previousTree);
            Config::mgr()                        = std::move(m_previousConfig);
            Config::watcher()                    = std::move(m_previousWatcher);
            if (Config::mgr())
                CConfigValueBase::flushCaches();
            IPC::Socket2::sock()   = std::move(m_previousSocket2);
            EventLoop::mgr()       = std::move(m_previousEventLoop);
            Core::compositor()     = std::move(m_previousCompositor);
            Desktop::focusState()  = std::move(m_previousFocus);
            Desktop::windowState() = std::move(m_previousWindows);
            Event::bus()           = std::move(m_previousEventBus);
            Config::Supplementary::Jeremy::flushCachedCfgPath();
        }

        PHLWINDOW makeMappedWindow(const CBox& box) {
            auto w = CWindow::create(makeUnique<TestMocks::CStubWindowBackend>());
            Desktop::windowState()->removeSafe(w);
            w->m_isMapped = true;
            w->m_monitor  = m_monitor;
            w->positionAnimation()->setValueAndWarp(box.pos());
            w->sizeAnimation()->setValueAndWarp(box.size());
            return w;
        }

        void initContext(Render::CRenderContext& ctx) {
            ctx.m_data.pMonitor = m_monitor;
            ctx.m_mode          = Render::RENDER_MODE_NORMAL;
        }

        PHLMONITOR      m_monitor;
        SP<SDrawCounts> m_counts;

      private:
        std::unique_ptr<wl_display, decltype(&wl_display_destroy)> m_display{nullptr, wl_display_destroy};
        bool                                                       m_installedGlobals = false;
        UP<Core::CCompositor>                                      m_previousCompositor;
        UP<EventLoop::CEventLoopManager>                           m_previousEventLoop;
        UP<IPC::Socket2::CSocket2>                                 m_previousSocket2;
        UP<Render::IHyprRenderer>                                  m_previousRenderer;
        UP<Render::CDecorationPositioner>                          m_previousDecoPositioner;
        UP<Desktop::CWindowState>                                  m_previousWindows;
        SP<Desktop::CFocusState>                                   m_previousFocus;
        UP<Event::CEventBus>                                       m_previousEventBus;
        UP<Config::CConfigWatcher>                                 m_previousWatcher;
        UP<Config::IConfigManager>                                 m_previousConfig;
        UP<Animation::CHyprAnimationManager>                       m_previousAnimations;
        UP<Config::CAnimationTreeController>                       m_previousTree;
        UP<Config::CWorkspaceRuleManager>                          m_previousWorkspaceRules;
        UP<Layout::CLayoutManager>                                 m_previousLayout;
        UP<Layout::Supplementary::CWorkspaceAlgoMatcher>           m_previousAlgoMatcher;
        UP<State::CMonitorStateTracker>                            m_previousMonitorState;
        UP<State::Workspace::CState>                               m_previousWsState;
        UP<Fullscreen::CFullscreenController>                      m_previousFullscreen;
        UP<CPresentationProtocol>                                  m_previousPresentation;
        UP<CWLCompositorProtocol>                                  m_previousCoreCompositor;
        UP<CXDGShellProtocol>                                      m_previousXdgShell;
    };

    void parseGlslFragment(const std::string& source, const std::string& name) {
        const glslang_input_t input = {
            .language                          = GLSLANG_SOURCE_GLSL,
            .stage                             = GLSLANG_STAGE_FRAGMENT,
            .client                            = GLSLANG_CLIENT_NONE,
            .target_language                   = GLSLANG_TARGET_NONE,
            .code                              = source.c_str(),
            .default_version                   = 100,
            .default_profile                   = GLSLANG_NO_PROFILE,
            .force_default_version_and_profile = false,
            .forward_compatible                = false,
            .messages                          = GLSLANG_MSG_DEFAULT_BIT,
            .resource                          = glslang_default_resource(),
            .callbacks                         = nullptr,
            .callbacks_ctx                     = nullptr,
        };

        glslang_shader_t* shader = glslang_shader_create(&input);
        ASSERT_NE(shader, nullptr);
        ASSERT_TRUE(glslang_shader_preprocess(shader, &input)) << name << ": " << glslang_shader_get_info_log(shader);
        ASSERT_TRUE(glslang_shader_parse(shader, &input)) << name << ": " << glslang_shader_get_info_log(shader);
        glslang_shader_delete(shader);
    }

}

TEST(CompressBands, EmptyAndSingleRect) {
    std::vector<pixman_box32_t> out;
    Render::GL::compressBands(CRegion{}, out);
    EXPECT_TRUE(out.empty());

    const CRegion single{CBox{10, 20, 100, 50}};
    Render::GL::compressBands(single, out);
    ASSERT_EQ(out.size(), 1uz);
    EXPECT_EQ(out[0].x1, 10);
    EXPECT_EQ(out[0].y1, 20);
    EXPECT_EQ(out[0].x2, 110);
    EXPECT_EQ(out[0].y2, 70);
}

TEST(CompressBands, MergesVerticallyAdjacentBandsSplitByMiddleRect) {
    // Two tall vertical bars [100,110]x[100,400] and [500,510]x[100,400] plus an interior rect [250,350]x[200,300].
    // Pixman Y-X banding splits both side bars into 3 bands (7 rects total); compressBands merges them back into 3.
    CRegion reg;
    reg.add(CBox{100, 100, 10, 300});
    reg.add(CBox{500, 100, 10, 300});
    reg.add(CBox{250, 200, 100, 100});

    int rawCount = 0;
    pixman_region32_rectangles(reg.pixman(), &rawCount);
    EXPECT_EQ(rawCount, 7);

    std::vector<pixman_box32_t> compressed;
    Render::GL::compressBands(reg, compressed);
    EXPECT_EQ(compressed.size(), 3uz);
    EXPECT_TRUE(regionsEqual(reg, regionFromRects(compressed)));
}

TEST(CompressBands, DoesNotMergeAcrossVerticalGap) {
    CRegion reg;
    reg.add(CBox{100, 100, 40, 50});
    reg.add(CBox{100, 151, 40, 50}); // 1px vertical gap

    std::vector<pixman_box32_t> compressed;
    Render::GL::compressBands(reg, compressed);
    EXPECT_EQ(compressed.size(), 2uz);
    EXPECT_TRUE(regionsEqual(reg, regionFromRects(compressed)));
}

TEST(CompressBands, PreservesHollowedRoundedFrameWithOverlayDamage) {
    CRegion frame{CBox{50, 50, 800, 600}};
    frame.subtract(CBox{70, 54, 760, 592});
    frame.subtract(CBox{54, 70, 792, 560});
    frame.add(CBox{300, 200, 120, 80});

    int rawCount = 0;
    pixman_region32_rectangles(frame.pixman(), &rawCount);

    std::vector<pixman_box32_t> compressed;
    Render::GL::compressBands(frame, compressed);
    EXPECT_LT(sc<int>(compressed.size()), rawCount);
    EXPECT_TRUE(regionsEqual(frame, regionFromRects(compressed)));
}

TEST_F(CHollowPassTest, BorderPassElementCulledOnInteriorDamageOnly) {
    Render::CRenderContext ctx;
    initContext(ctx);

    CBorderPassElement::SBorderData data;
    data.box        = {100, 100, 600, 400};
    data.borderSize = 2;
    data.round      = Math::SCornerRadii{10.F};
    data.outerRound = Math::SCornerRadii{12.F};

    {
        CBorderPassElement probe{data};
        const auto         hollow = probe.hollowInterior(ctx);
        ASSERT_TRUE(hollow.has_value());
        EXPECT_GT(hollow->x, 100.0);
        EXPECT_GT(hollow->y, 100.0);
        EXPECT_LT(hollow->x + hollow->w, 700.0);
        EXPECT_LT(hollow->y + hollow->h, 500.0);
    }

    // 1. Damage strictly inside hollow interior: culled.
    {
        m_counts->border = 0;
        Render::CRenderPass pass;
        pass.add(makeUnique<CBorderPassElement>(data));
        pass.render(ctx, CRegion{CBox{200, 200, 150, 100}});
        EXPECT_EQ(m_counts->border, 0);
    }

    // 2. Damage touching left border edge: kept.
    {
        m_counts->border = 0;
        Render::CRenderPass pass;
        pass.add(makeUnique<CBorderPassElement>(data));
        pass.render(ctx, CRegion{CBox{98, 250, 10, 40}});
        EXPECT_EQ(m_counts->border, 1);
    }

    // 3. Damage touching rounded top-left corner: kept.
    {
        m_counts->border = 0;
        Render::CRenderPass pass;
        pass.add(makeUnique<CBorderPassElement>(data));
        pass.render(ctx, CRegion{CBox{105, 105, 8, 8}});
        EXPECT_EQ(m_counts->border, 1);
    }

    // 4. Tiny border box cannot be hollowed: interior damage kept.
    {
        CBorderPassElement::SBorderData tiny = data;
        tiny.box                             = {100, 100, 20, 20};
        CBorderPassElement probe{tiny};
        EXPECT_FALSE(probe.hollowInterior(ctx).has_value());

        m_counts->border = 0;
        Render::CRenderPass pass;
        pass.add(makeUnique<CBorderPassElement>(tiny));
        pass.render(ctx, CRegion{CBox{108, 108, 4, 4}});
        EXPECT_EQ(m_counts->border, 1);
    }
}

TEST_F(CHollowPassTest, ShadowPassElementHollowCullingAndSharpDisable) {
    Render::CRenderContext ctx;
    initContext(ctx);

    *CConfigValue<Config::BOOL>("decoration:shadow:enabled").ptr()                                 = true;
    *CConfigValue<Config::BOOL>("decoration:shadow:sharp").ptr()                                   = false;
    *CConfigValue<Config::INTEGER>("decoration:shadow:range").ptr()                                = 20;
    *sc<Config::CCornersData*>(CConfigValue<Config::IComplexConfigValue>("decoration:rounding").ptr()) = Config::CCornersData{10};

    auto win  = makeMappedWindow(CBox{100, 100, 500, 400});
    auto deco = makeShared<CHyprDropShadowDecoration>(win);
    deco->updateWindow(win);

    CShadowPassElement::SShadowData data;
    data.deco   = deco;
    data.window = win;

    {
        CShadowPassElement probe{data};
        const auto         hollow = probe.hollowInterior(ctx);
        ASSERT_TRUE(hollow.has_value());
        EXPECT_GE(hollow->x, 112.0);
        EXPECT_GE(hollow->y, 112.0);
        EXPECT_LE(hollow->x + hollow->w, 588.0);
        EXPECT_LE(hollow->y + hollow->h, 488.0);
    }

    // Damage strictly inside window interior: shadow pass element culled.
    {
        m_counts->shadow = 0;
        Render::CRenderPass pass;
        pass.add(makeUnique<CShadowPassElement>(data));
        pass.render(ctx, CRegion{CBox{200, 200, 100, 100}});
        EXPECT_EQ(m_counts->shadow, 0);
    }

    // Damage outside window edge in shadow halo: shadow pass element drawn.
    {
        m_counts->shadow = 0;
        Render::CRenderPass pass;
        pass.add(makeUnique<CShadowPassElement>(data));
        pass.render(ctx, CRegion{CBox{85, 200, 12, 50}});
        EXPECT_EQ(m_counts->shadow, 1);
    }

    // Sharp shadows fill the interior and must not hollow.
    *CConfigValue<Config::BOOL>("decoration:shadow:sharp").ptr() = true;
    {
        CShadowPassElement probe{data};
        EXPECT_FALSE(probe.hollowInterior(ctx).has_value());

        m_counts->shadow = 0;
        Render::CRenderPass pass;
        pass.add(makeUnique<CShadowPassElement>(data));
        pass.render(ctx, CRegion{CBox{200, 200, 100, 100}});
        EXPECT_EQ(m_counts->shadow, 1);
    }
}

TEST_F(CHollowPassTest, InnerGlowPassElementHollowCulling) {
    Render::CRenderContext ctx;
    initContext(ctx);

    *CConfigValue<Config::BOOL>("decoration:glow:enabled").ptr()                                   = true;
    *CConfigValue<Config::INTEGER>("decoration:glow:range").ptr()                                  = 16;
    *sc<Config::CCornersData*>(CConfigValue<Config::IComplexConfigValue>("decoration:rounding").ptr()) = Config::CCornersData{10};

    auto win  = makeMappedWindow(CBox{100, 100, 500, 400});
    auto deco = makeShared<CHyprInnerGlowDecoration>(win);
    deco->updateWindow(win);

    CInnerGlowPassElement::SInnerGlowData data;
    data.deco   = deco;
    data.window = win;

    {
        CInnerGlowPassElement probe{data};
        const auto            hollow = probe.hollowInterior(ctx);
        ASSERT_TRUE(hollow.has_value());
        // Inset must be at least glowSize (16) + max(rounding=10, 16/6) + 3 = 29
        EXPECT_GE(hollow->x, 129.0);
        EXPECT_GE(hollow->y, 129.0);
        EXPECT_LE(hollow->x + hollow->w, 571.0);
        EXPECT_LE(hollow->y + hollow->h, 471.0);
    }

    // Interior-only damage: culled.
    {
        m_counts->glow = 0;
        Render::CRenderPass pass;
        pass.add(makeUnique<CInnerGlowPassElement>(data));
        pass.render(ctx, CRegion{CBox{220, 220, 120, 80}});
        EXPECT_EQ(m_counts->glow, 0);
    }

    // Damage inside the inner glow band near the top edge: kept.
    {
        m_counts->glow = 0;
        Render::CRenderPass pass;
        pass.add(makeUnique<CInnerGlowPassElement>(data));
        pass.render(ctx, CRegion{CBox{250, 105, 50, 10}});
        EXPECT_EQ(m_counts->glow, 1);
    }
}

TEST_F(CHollowPassTest, CustomHollowElementRespectsHiDPIScale) {
    m_monitor->m_scale           = 1.5F;
    m_monitor->m_transformedSize = {1500, 1500};

    Render::CRenderContext ctx;
    initContext(ctx);

    // Logical bbox [100, 500]^2 -> physical [150, 750]^2; logical hollow [140, 460]^2 -> physical [210, 690]^2.
    {
        auto                rec = makeShared<SCustomRecord>();
        Render::CRenderPass pass;
        pass.add(makeUnique<CHollowCustomElement>(CBox{100, 100, 400, 400}, CBox{140, 140, 320, 320}, rec));
        pass.render(ctx, CRegion{CBox{220, 220, 100, 100}});
        EXPECT_FALSE(rec->drawn);
        EXPECT_TRUE(rec->discarded);
    }

    {
        auto                rec = makeShared<SCustomRecord>();
        Render::CRenderPass pass;
        pass.add(makeUnique<CHollowCustomElement>(CBox{100, 100, 400, 400}, CBox{140, 140, 320, 320}, rec));
        pass.render(ctx, CRegion{CBox{205, 220, 20, 100}});
        EXPECT_TRUE(rec->drawn);
        EXPECT_FALSE(rec->discarded);
    }
}

TEST(ShadowNinePatch, RasterizedTexelsMatchShadowGlslAcrossPowersAndCutout) {
    const float boxW = 320.0F;
    const float boxH = 240.0F;

    for (const int shadowPower : {1, 2, 3, 4}) {
        for (const float roundingPower : {2.0F, 3.0F}) {
            for (const bool hasCutout : {false, true}) {
                const float                     range        = 24.0F;
                const float                     radius       = 12.0F;
                const float                     cutoutInset  = hasCutout ? 26.0F : 0.0F;
                const float                     cutoutRadius = hasCutout ? 10.0F : 0.0F;
                const Render::GL::SShadowNinePatchKey key{
                    .rangeQ         = sc<int32_t>(std::lround(range * 16.0F)),
                    .radiusQ        = sc<int32_t>(std::lround(radius * 16.0F)),
                    .roundingPowerQ = sc<int32_t>(std::lround(roundingPower * 100.0F)),
                    .shadowPower    = shadowPower,
                    .hasCutout      = hasCutout,
                    .cutoutInsetQ   = hasCutout ? sc<int32_t>(std::lround(cutoutInset * 16.0F)) : 0,
                    .cutoutRadiusQ  = hasCutout ? sc<int32_t>(std::lround(cutoutRadius * 16.0F)) : 0,
                };

                int                        tileSize = 0;
                int                        texSize  = 0;
                const std::vector<uint8_t> pixels   = Render::GL::rasterizeShadowNinePatch(key, tileSize, texSize);
                ASSERT_EQ(texSize, 2 * tileSize + 1);
                ASSERT_EQ(pixels.size(), sc<size_t>(texSize) * sc<size_t>(texSize));

                // Verify top-left corner pixels (1:1 texel hit) and stretched top/left/bottom/right edges.
                const float invS = 1.0F / sc<float>(texSize);
                const float uMid = (sc<float>(tileSize) + 0.5F) * invS;

                for (int y = 0; y < tileSize; y += 3) {
                    for (int x = 0; x < tileSize; x += 3) {
                        const float px  = sc<float>(x) + 0.5F;
                        const float py  = sc<float>(y) + 0.5F;
                        const float ref = referenceShadowGlslAlpha(px, py, boxW, boxH, range, radius, roundingPower, sc<float>(shadowPower), hasCutout, cutoutInset, cutoutRadius);
                        const float got = sampleNinePatchBilinear(pixels, texSize, px * invS, py * invS);
                        EXPECT_NEAR(got, ref, 1.0F / 255.0F + 1e-4F)
                            << "corner mismatch at (" << x << "," << y << ") p=" << shadowPower << " rp=" << roundingPower << " cutout=" << hasCutout;
                    }

                    // Sample along top stretched edge at box center X.
                    const float py      = sc<float>(y) + 0.5F;
                    const float refEdge = referenceShadowGlslAlpha(boxW * 0.5F, py, boxW, boxH, range, radius, roundingPower, sc<float>(shadowPower), hasCutout, cutoutInset, cutoutRadius);
                    const float gotEdge = sampleNinePatchBilinear(pixels, texSize, uMid, py * invS);
                    EXPECT_NEAR(gotEdge, refEdge, 1.0F / 255.0F + 1e-4F)
                        << "top edge mismatch at y=" << y << " p=" << shadowPower << " rp=" << roundingPower << " cutout=" << hasCutout;
                }

                // Center texel must be 0 with cutout and 255 without cutout.
                const uint8_t centerTexel = pixels[sc<size_t>(tileSize) * texSize + tileSize];
                EXPECT_EQ(centerTexel, hasCutout ? 0 : 255);
            }
        }
    }
}

TEST(ShadowNinePatch, BuildsEightPerimeterQuadsWithZeroInteriorWhenCutout) {
    std::array<Render::GL::SShadowNinePatchVertex, 54> verts{};
    const int                                          tileSize = 37;
    const int                                          texSize  = 2 * tileSize + 1;

    const size_t perimeterVerts = Render::GL::buildShadowNinePatchQuads(400.0F, 300.0F, tileSize, texSize, false, verts);
    EXPECT_EQ(perimeterVerts, 48uz); // 8 quads * 6 verts, zero interior quad

    // Ensure no triangle covers the center point (0.5, 0.5).
    for (size_t i = 0; i < perimeterVerts; i += 6) {
        float minX = 1.0F, maxX = 0.0F, minY = 1.0F, maxY = 0.0F;
        for (size_t k = 0; k < 6; ++k) {
            minX = std::min(minX, verts[i + k].x);
            maxX = std::max(maxX, verts[i + k].x);
            minY = std::min(minY, verts[i + k].y);
            maxY = std::max(maxY, verts[i + k].y);
        }
        const bool coversCenter = (minX < 0.5F && maxX > 0.5F && minY < 0.5F && maxY > 0.5F);
        EXPECT_FALSE(coversCenter) << "perimeter quad " << (i / 6) << " should not cover center interior";
    }

    const size_t fullVerts = Render::GL::buildShadowNinePatchQuads(400.0F, 300.0F, tileSize, texSize, true, verts);
    EXPECT_EQ(fullVerts, 54uz); // 9 quads * 6 verts
}

TEST(ShadowNinePatch, AsymmetricOffsetAndNonUniformCutoutMatchReferenceAndClipHollow) {
    const float boxW          = 448.0F;
    const float boxH          = 348.0F;
    const float range         = 24.0F;
    const float radius        = 12.0F;
    const float roundingPower = 2.0F;
    const int   shadowPower   = 3;

    // Base texture key is purely a function of (range, radius, roundingPower, shadowPower)
    // and stays identical regardless of shadow:offset or cutout asymmetry.
    const Render::GL::SShadowNinePatchKey baseKey{
        .rangeQ         = sc<int32_t>(std::lround(range * 16.0F)),
        .radiusQ        = sc<int32_t>(std::lround(radius * 16.0F)),
        .roundingPowerQ = sc<int32_t>(std::lround(roundingPower * 100.0F)),
        .shadowPower    = shadowPower,
        .hasCutout      = false,
        .cutoutInsetQ   = 0,
        .cutoutRadiusQ  = 0,
    };

    int                        tileSize = 0;
    int                        texSize  = 0;
    const std::vector<uint8_t> pixels   = Render::GL::rasterizeShadowNinePatch(baseKey, tileSize, texSize);
    ASSERT_GT(tileSize, 0);
    ASSERT_EQ(texSize, 2 * tileSize + 1);

    const std::array<Render::GL::SShadowNinePatchCutout, 3> cases = {
        // Non-zero vertical shadow:offset = (0, 12) with uniform radii
        Render::GL::SShadowNinePatchCutout{
            .enabled       = true,
            .topLeft       = {24.0, 12.0},
            .bottomRight   = {424.0, 312.0},
            .radii         = {12.F, 12.F, 12.F, 12.F},
            .roundingPower = roundingPower,
        },
        // Large offset = (8, 20) exposing part of the 9-patch center strip below the cutout
        Render::GL::SShadowNinePatchCutout{
            .enabled       = true,
            .topLeft       = {16.0, 4.0},
            .bottomRight   = {416.0, 304.0},
            .radii         = {12.F, 12.F, 12.F, 12.F},
            .roundingPower = roundingPower,
        },
        // Non-uniform cutout radii (e.g. rolled-up or translucent titlebar: top=0, bottom=12)
        Render::GL::SShadowNinePatchCutout{
            .enabled       = true,
            .topLeft       = {24.0, 52.0},
            .bottomRight   = {424.0, 324.0},
            .radii         = {0.F, 0.F, 12.F, 12.F},
            .roundingPower = roundingPower,
        },
    };

    const float invS = 1.0F / sc<float>(texSize);
    for (const auto& cutout : cases) {
        const CBox hollow = Render::GL::computeShadowCutoutHollowBox(cutout);
        EXPECT_GT(hollow.width, 0.0);
        EXPECT_GT(hollow.height, 0.0);

        std::array<Render::GL::SShadowNinePatchVertex, 216> verts{};
        const size_t vertCount = Render::GL::buildShadowNinePatchQuadsWithHollow(boxW, boxH, tileSize, texSize, hollow, verts);
        ASSERT_GT(vertCount, 0uz);
        ASSERT_EQ(vertCount % 6uz, 0uz);

        // No emitted quad may overlap the strict hollow interior.
        for (size_t i = 0; i < vertCount; i += 6) {
            float minX = boxW, maxX = 0.0F, minY = boxH, maxY = 0.0F;
            for (size_t k = 0; k < 6; ++k) {
                minX = std::min(minX, verts[i + k].x * boxW);
                maxX = std::max(maxX, verts[i + k].x * boxW);
                minY = std::min(minY, verts[i + k].y * boxH);
                maxY = std::max(maxY, verts[i + k].y * boxH);
            }
            const bool overlapsHollow = (minX < sc<float>(hollow.x + hollow.width) - 1e-3F) && (maxX > sc<float>(hollow.x) + 1e-3F) &&
                (minY < sc<float>(hollow.y + hollow.height) - 1e-3F) && (maxY > sc<float>(hollow.y) + 1e-3F);
            EXPECT_FALSE(overlapsHollow) << "quad " << (i / 6) << " overlaps hollow interior";
        }

        // Sample across the entire shadow box and verify every pixel matches analytical evaluation.
        auto sampleQuadAt = [&](float px, float py, float& outU, float& outV) -> bool {
            for (size_t i = 0; i < vertCount; i += 6) {
                const float x0 = verts[i + 0].x * boxW;
                const float y0 = verts[i + 0].y * boxH;
                const float x1 = verts[i + 5].x * boxW;
                const float y1 = verts[i + 5].y * boxH;
                if (px >= x0 && px <= x1 && py >= y0 && py <= y1 && x1 > x0 && y1 > y0) {
                    const float tx = (px - x0) / (x1 - x0);
                    const float ty = (py - y0) / (y1 - y0);
                    outU           = verts[i + 0].u + (verts[i + 5].u - verts[i + 0].u) * tx;
                    outV           = verts[i + 0].v + (verts[i + 5].v - verts[i + 0].v) * ty;
                    return true;
                }
            }
            return false;
        };

        for (int y = 0; y < sc<int>(boxH); y += 7) {
            for (int x = 0; x < sc<int>(boxW); x += 7) {
                const float px        = sc<float>(x) + 0.5F;
                const float py        = sc<float>(y) + 0.5F;
                const float expected  = Render::GL::evaluateShadowNinePatchWithCutout(px, py, boxW, boxH, range, radius, roundingPower, shadowPower, cutout);
                float       u         = 0.0F;
                float       v         = 0.0F;
                const bool  covered   = sampleQuadAt(px, py, u, v);
                if (!covered) {
                    EXPECT_FLOAT_EQ(expected, 0.0F) << "uncovered pixel (" << px << "," << py << ") had non-zero shadow";
                    continue;
                }
                const float sampled = Render::GL::pointInShadowCutout(px, py, cutout) ? 0.0F : sampleNinePatchBilinear(pixels, texSize, u, v);
                EXPECT_NEAR(sampled, expected, 1.0F / 255.0F + 1e-4F) << "mismatch at (" << px << "," << py << ")";
            }
        }
    }
    (void)invS;
}

TEST(ShaderSpecialization, ShadowSurfaceAndInnerGlowCompileCleanly) {
    glslang_initialize_process();

    auto makeDefines = [](bool cm, bool mirror, bool gradient, bool liquidKey, bool blur) -> std::map<std::string, std::string> {
        return {
            {"USE_RGBA", "1"},
            {"USE_DISCARD", "1"},
            {"USE_TINT", "1"},
            {"USE_ROUNDING", "1"},
            {"USE_CM", cm ? "1" : "0"},
            {"USE_TONEMAP", "0"},
            {"USE_ALT_TONEMAP", "0"},
            {"USE_SDR_MOD", "0"},
            {"USE_BLUR", blur ? "1" : "0"},
            {"USE_ICC", "0"},
            {"USE_MIRROR", mirror ? "1" : "0"},
            {"USE_BLUR_MATTE", "0"},
            {"USE_MOTION_BLUR", "0"},
            {"USE_BLUR_ALPHA_MASK", "0"},
            {"USE_BLUR_PROPORTIONAL", "0"},
            {"USE_EXTERNAL", "0"},
            {"USE_BLUR_MASK", "0"},
            {"USE_LIQUID_FINISH", "0"},
            {"USE_LIQUID_KEY", liquidKey ? "1" : "0"},
            {"USE_DOWNSCALE_AA", "0"},
            {"USE_GENIE_BLUR", "0"},
            {"USE_GENIE_WARP", "0"},
            {"USE_GRADIENT", gradient ? "1" : "0"},
            {"SOURCE_TF", "9"},
            {"TARGET_TF", "9"},
        };
    };

    for (const bool cm : {false, true}) {
        for (const bool mirror : {false, true}) {
            for (const bool grad : {false, true}) {
                Render::CShaderLoader loader(Render::SHADER_INCLUDES, Render::FRAG_SHADERS);
                const auto            shadowSrc = loader.process("shadow.frag", makeDefines(cm, mirror, grad, false, false));
                const auto getShadowPos = shadowSrc.find("getShadow(");
                ASSERT_NE(getShadowPos, std::string::npos);
                EXPECT_EQ(shadowSrc.find("discard;", getShadowPos), std::string::npos);
                parseGlslFragment(shadowSrc, std::format("shadow.frag CM={} MIRROR={} GRAD={}", cm, mirror, grad));

                const auto glowSrc = loader.process("inner_glow.frag", makeDefines(cm, mirror, grad, false, false));
                parseGlslFragment(glowSrc, std::format("inner_glow.frag CM={} MIRROR={} GRAD={}", cm, mirror, grad));
            }
            for (const bool liquidKey : {false, true}) {
                for (const bool blur : {false, true}) {
                    Render::CShaderLoader loader(Render::SHADER_INCLUDES, Render::FRAG_SHADERS);
                    const auto            surfSrc = loader.process("surface.frag", makeDefines(cm, mirror, false, liquidKey, blur));
                    parseGlslFragment(surfSrc, std::format("surface.frag CM={} MIRROR={} LKEY={} BLUR={}", cm, mirror, liquidKey, blur));
                }
            }
        }
    }

    glslang_finalize_process();
}
