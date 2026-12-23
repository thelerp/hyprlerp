#include <Compositor.hpp>
#include <config/ConfigValue.hpp>
#include <config/lua/ConfigManager.hpp>
#include <config/shared/inotify/ConfigWatcher.hpp>
#include <config/supplementary/jeremy/Jeremy.hpp>
#include <event/EventBus.hpp>
#include <eventLoop/EventLoopManager.hpp>
#include <output/Monitor.hpp>
#include <protocols/core/Compositor.hpp>
#include <render/Context.hpp>
#include <render/Renderer.hpp>
#include <render/SceneResources.hpp>
#include <render/ShaderLoader.hpp>
#include <render/ShaderManifest.hpp>
#include <render/pass/BackdropScopePassElement.hpp>
#include <render/pass/Pass.hpp>
#include <render/pass/PreBlurElement.hpp>
#include <render/pass/RectPassElement.hpp>
#include <render/pass/SurfacePassElement.hpp>
#include <render/pass/TexPassElement.hpp>

#include "../helpers/TestMocks.hpp"

#include <aquamarine/backend/Backend.hpp>
#include <glslang/Include/glslang_c_interface.h>
#include <glslang/Public/resource_limits_c.h>
#include <gtest/gtest.h>
#include <hyprutils/os/FileDescriptor.hpp>
#include <sys/socket.h>

#include <array>
#include <cmath>
#include <memory>
#include <string>

namespace {

    class CTestOutput : public Aquamarine::IOutput {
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

    class CPreBlurCountingElementRenderer : public TestMocks::CNullElementRenderer {
      public:
        explicit CPreBlurCountingElementRenderer(int& drawCount) : m_drawCount(drawCount) {}

      protected:
        void draw(Render::CRenderContext&, WP<CPreBlurElement>, const CRegion&) override {
            ++m_drawCount;
        }

      private:
        int& m_drawCount;
    };

    class CStubTexture : public Render::ITexture {
      public:
        CStubTexture() {
            m_size = {1920, 1080};
        }
        bool ok() override {
            return true;
        }
        void setTexParameter(GLenum, GLint) override {}
        void allocate(const Vector2D& size, uint32_t) override {
            m_size = size;
        }
        void update(uint32_t, uint8_t*, uint32_t, const CRegion&) override {}
    };

    class CStubFramebuffer : public Render::IFramebuffer {
      public:
        CStubFramebuffer() {
            m_size        = {1920, 1080};
            m_tex         = makeShared<CStubTexture>();
            m_fbAllocated = true;
        }
        void release() override {
            m_fbAllocated = false;
        }
        bool readPixels(CHLBufferReference, uint32_t, uint32_t, uint32_t, uint32_t) override {
            return false;
        }
        void bind() override {}
        void addStencil(SP<Render::ITexture>) override {}

      protected:
        bool internalAlloc(int w, int h, DRMFormat) override {
            m_size        = {sc<double>(w), sc<double>(h)};
            m_fbAllocated = true;
            return true;
        }
    };

    class CBlurTestRenderer : public TestMocks::CNullRenderer {
      public:
        explicit CBlurTestRenderer(float blurRadius) :
            TestMocks::CNullRenderer(makeUnique<CPreBlurCountingElementRenderer>(m_preBlurDraws)), m_blurRadius(blurRadius) {}

        SP<Render::IFramebuffer> createFB(const std::string& = "") override {
            return makeShared<CStubFramebuffer>();
        }

        SP<Render::ITexture> createStencilTexture(const int, const int) override {
            return makeShared<CStubTexture>();
        }

        void expandBlurDamage(CRegion& damage, float multiplier) const override {
            if (m_blurRadius <= 0.F || damage.empty())
                return;
            damage.expand(std::ceil(m_blurRadius * multiplier));
        }

        void expandBlurDamage(const Render::CRenderContext&, std::optional<Render::eBlurType> variant, CRegion& damage, float multiplier) const override {
            m_expandedVariants.push_back(variant);
            if (m_blurRadius <= 0.F || damage.empty())
                return;
            damage.expand(std::ceil(m_blurRadius * multiplier));
        }

        bool hasCachedBlurBackdrop(const Render::CRenderContext& /*ctx*/, std::optional<Render::eBlurType> /*variant*/, uint64_t backdropHash, float /*strength*/,
                                   const CRegion& region) const override {
            if (backdropHash == 0 || region.empty() || backdropHash != m_cachedHash)
                return false;
            return region.copy().subtract(m_cachedRegion).empty();
        }

        int                                                 m_preBlurDraws = 0;
        uint64_t                                            m_cachedHash   = 0;
        CRegion                                             m_cachedRegion;
        mutable std::vector<std::optional<Render::eBlurType>> m_expandedVariants;

      private:
        float m_blurRadius = 0.F;
    };

    struct SPassRecord {
        bool     drawn        = false;
        bool     discarded    = false;
        uint64_t backdropHash = 0;
        CRegion  damage;
    };

    class CRecordingElement : public IPassElement {
      public:
        CRecordingElement(CBox box, CRegion opaque, bool liveBlur, SP<SPassRecord> record) :
            m_box(box), m_opaque(std::move(opaque)), m_liveBlur(liveBlur), m_record(std::move(record)) {}

        std::vector<UP<IPassElement>> draw(Render::CRenderContext& ctx) override {
            m_record->drawn        = true;
            m_record->backdropHash = ctx.m_backdropHash;
            m_record->damage       = ctx.m_data.damage.copy();
            return {};
        }

        void discard(Render::CRenderContext&) override {
            m_record->discarded = true;
        }

        bool needsLiveBlur(Render::CRenderContext&) override {
            return m_liveBlur;
        }

        bool needsPrecomputeBlur(Render::CRenderContext&) override {
            return false;
        }

        const char* passName() override {
            return "CRecordingElement";
        }

        ePassElementType type() override {
            return EK_CUSTOM;
        }

        std::optional<CBox> boundingBox(Render::CRenderContext&) override {
            return m_box;
        }

        CRegion opaqueRegion(Render::CRenderContext&) override {
            return m_opaque;
        }

      private:
        CBox            m_box;
        CRegion         m_opaque;
        bool            m_liveBlur = false;
        SP<SPassRecord> m_record;
    };

    class CBlurOcclusionAndSmoothTest : public ::testing::Test {
      protected:
        void SetUp() override {
            m_display.reset(wl_display_create());
            ASSERT_TRUE(m_display);

            m_previousCompositor = std::move(Core::compositor());
            m_previousEventLoop  = std::move(EventLoop::mgr());
            m_previousRenderer   = std::move(Render::renderer());
            m_previousEventBus   = std::move(Event::bus());
            m_previousConfig     = std::move(Config::mgr());
            m_previousWatcher    = std::move(Config::watcher());
            m_installedGlobals   = true;

            Event::bus()                             = makeUnique<Event::CEventBus>();
            Core::compositor()                       = makeUnique<Core::CCompositor>(true);
            Core::compositor()->m_wlDisplay          = m_display.get();
            Core::compositor()->m_wlEventLoop        = wl_display_get_event_loop(m_display.get());
            Core::compositor()->m_drm.fd             = -1;
            Core::compositor()->m_drmRenderNode.fd   = -1;
            Core::compositor()->m_explicitConfigPath = "blur-occlusion-motion-test.lua";

            Aquamarine::SBackendImplementationOptions backend;
            backend.backendType             = Aquamarine::AQ_BACKEND_NULL;
            Core::compositor()->m_aqBackend = Aquamarine::CBackend::create({backend}, Aquamarine::SBackendOptions{});
            ASSERT_TRUE(Core::compositor()->m_aqBackend);

            EventLoop::mgr() = makeUnique<EventLoop::CEventLoopManager>(m_display.get(), Core::compositor()->m_wlEventLoop);
            Config::Supplementary::Jeremy::flushCachedCfgPath();
            Config::watcher() = makeUnique<Config::CConfigWatcher>();
            Config::mgr()     = makeUnique<Config::Lua::CConfigManager>();
            CConfigValueBase::flushCaches();

            Render::renderer() = makeUnique<CBlurTestRenderer>(10.F);
            if (Render::renderer()->m_cursorTicker)
                wl_event_source_timer_update(Render::renderer()->m_cursorTicker, 0);

            m_monitor                    = makeShared<Monitor::CMonitor>(makeShared<CTestOutput>());
            m_monitor->m_self            = m_monitor;
            m_monitor->m_size            = {1920, 1080};
            m_monitor->m_transformedSize = {1920, 1080};
            m_monitor->m_scale           = 1.F;
        }

        void TearDown() override {
            m_monitor.reset();
            if (!m_installedGlobals)
                return;

            Render::renderer() = std::move(m_previousRenderer);
            Config::mgr()      = std::move(m_previousConfig);
            Config::watcher()  = std::move(m_previousWatcher);
            if (Config::mgr())
                CConfigValueBase::flushCaches();
            EventLoop::mgr()   = std::move(m_previousEventLoop);
            Core::compositor() = std::move(m_previousCompositor);
            Event::bus()       = std::move(m_previousEventBus);
            Config::Supplementary::Jeremy::flushCachedCfgPath();
        }

        void initContext(Render::CRenderContext& ctx) {
            ctx.m_data.pMonitor = m_monitor;
            ctx.m_mode          = Render::RENDER_MODE_NORMAL;
        }

        PHLMONITOR m_monitor;

      private:
        std::unique_ptr<wl_display, decltype(&wl_display_destroy)> m_display{nullptr, wl_display_destroy};
        bool                                                       m_installedGlobals = false;
        UP<Core::CCompositor>                                      m_previousCompositor;
        UP<EventLoop::CEventLoopManager>                           m_previousEventLoop;
        UP<Render::IHyprRenderer>                                  m_previousRenderer;
        UP<Event::CEventBus>                                       m_previousEventBus;
        UP<Config::IConfigManager>                                 m_previousConfig;
        UP<Config::CConfigWatcher>                                 m_previousWatcher;
    };

    TEST_F(CBlurOcclusionAndSmoothTest, PreBlurPreservesOcclusionCullingAboveWhileKeepingFullBackdropBelow) {
        Render::CRenderContext ctx;
        initContext(ctx);

        CPreBlurElement preBlurProbe;
        EXPECT_FALSE(preBlurProbe.disableSimplification(ctx));
        EXPECT_TRUE(preBlurProbe.requiresFullDamage(ctx));

        Render::CRenderPass pass;
        auto                wallpaperRec = makeShared<SPassRecord>();
        auto                blurAboveRec = makeShared<SPassRecord>();
        auto                opaqueTopRec = makeShared<SPassRecord>();

        // Back-to-front: wallpaper -> CPreBlurElement -> live-blurred element -> fullscreen opaque window.
        pass.add(makeUnique<CRecordingElement>(CBox{0, 0, 1920, 1080}, CRegion{CBox{0, 0, 1920, 1080}}, false, wallpaperRec));
        pass.add(makeUnique<CPreBlurElement>());
        pass.add(makeUnique<CRecordingElement>(CBox{100, 100, 400, 300}, CRegion{}, true, blurAboveRec));
        pass.add(makeUnique<CRecordingElement>(CBox{0, 0, 1920, 1080}, CRegion{CBox{0, 0, 1920, 1080}}, false, opaqueTopRec));

        pass.render(ctx, CRegion{CBox{0, 0, 100, 100}});

        // Top opaque window draws, occluded live-blurred element above PreBlur is culled.
        EXPECT_TRUE(opaqueTopRec->drawn);
        EXPECT_FALSE(blurAboveRec->drawn);
        EXPECT_TRUE(blurAboveRec->discarded);

        // Wallpaper below PreBlur still receives full monitor damage so PreBlur blurs a valid backdrop.
        ASSERT_TRUE(wallpaperRec->drawn);
        EXPECT_TRUE((CRegion{CBox{0, 0, 1920, 1080}}.subtract(wallpaperRec->damage).empty()));
    }

    TEST_F(CBlurOcclusionAndSmoothTest, PreBlurPartialOcclusionAboveClipsLiveBlurDamage) {
        Render::CRenderContext ctx;
        initContext(ctx);

        Render::CRenderPass pass;
        auto                wallpaperRec = makeShared<SPassRecord>();
        auto                blurAboveRec = makeShared<SPassRecord>();
        auto                opaqueTopRec = makeShared<SPassRecord>();

        // Opaque top window covers right half [300, 1920] of live-blurred [100, 500] x [100, 400].
        pass.add(makeUnique<CRecordingElement>(CBox{0, 0, 1920, 1080}, CRegion{}, false, wallpaperRec));
        pass.add(makeUnique<CPreBlurElement>());
        pass.add(makeUnique<CRecordingElement>(CBox{100, 100, 400, 300}, CRegion{}, true, blurAboveRec));
        pass.add(makeUnique<CRecordingElement>(CBox{300, 0, 1620, 1080}, CRegion{CBox{300, 0, 1620, 1080}}, false, opaqueTopRec));

        pass.render(ctx, CRegion{CBox{0, 0, 1920, 1080}});

        ASSERT_TRUE(blurAboveRec->drawn);
        EXPECT_TRUE(blurAboveRec->damage.copy().intersect(CBox{300, 0, 1620, 1080}).empty());
        EXPECT_FALSE(blurAboveRec->damage.copy().intersect(CBox{100, 100, 200, 300}).empty());

        ASSERT_TRUE(wallpaperRec->drawn);
        EXPECT_TRUE((CRegion{CBox{0, 0, 1920, 1080}}.subtract(wallpaperRec->damage).empty()));
    }

    TEST_F(CBlurOcclusionAndSmoothTest, PreBlurDiscardedWhenReadOnlyAndClearsOcclusionBelowWhenActive) {
        auto* mockRenderer = static_cast<CBlurTestRenderer*>(Render::renderer().get());

        // 1. Read-only effects context without any precompute-blur consumer: EK_PRE_BLUR must be discarded.
        {
            Render::CRenderContext readOnlyCtx;
            ASSERT_TRUE(readOnlyCtx.begin(makeShared<Render::CSceneResources>(SP<Render::IFramebuffer>{})));
            initContext(readOnlyCtx);
            ASSERT_TRUE(readOnlyCtx.readOnlyEffects());

            mockRenderer->m_preBlurDraws = 0;

            Render::CRenderPass pass;
            auto                bgRec     = makeShared<SPassRecord>();
            auto                topOpaque = makeShared<SPassRecord>();
            pass.add(makeUnique<CRecordingElement>(CBox{0, 0, 1920, 1080}, CRegion{}, false, bgRec));
            pass.add(makeUnique<CPreBlurElement>());
            pass.add(makeUnique<CRecordingElement>(CBox{0, 0, 1920, 1080}, CRegion{CBox{0, 0, 1920, 1080}}, false, topOpaque));

            pass.render(readOnlyCtx, CRegion{CBox{0, 0, 100, 100}});
            EXPECT_TRUE(pass.elementDiscarded(1));
            EXPECT_EQ(mockRenderer->m_preBlurDraws, 0);

            readOnlyCtx.reset();
        }

        // 2. Active pre-blur must clear occludedAbove so EK_SURFACE elements below EK_PRE_BLUR are not marked occluded.
        std::array<int, 2> sockets = {-1, -1};
        ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sockets.data()), 0);
        Hyprutils::OS::CFileDescriptor server{sockets[0]};
        Hyprutils::OS::CFileDescriptor peer{sockets[1]};
        wl_client*                     client = wl_client_create(Core::compositor()->m_wlDisplay, server.get());
        ASSERT_NE(client, nullptr);
        server.take();

        auto wlSurface                 = makeShared<CWLSurfaceResource>(makeShared<CWlSurface>(client, 6, 2));
        wlSurface->m_self              = wlSurface;
        wlSurface->m_current.size      = {1920, 1080};
        wlSurface->m_current.bufferSize = {1920, 1080};

        auto makeBelowSurface = [&]() {
            CSurfacePassElement::SRenderData data;
            data.pMonitor    = m_monitor;
            data.pos         = {0, 0};
            data.w           = 1920;
            data.h           = 1080;
            data.surface     = wlSurface;
            data.mainSurface = true;
            return makeUnique<CSurfacePassElement>(data);
        };

        Render::CRenderContext ctx;
        initContext(ctx);
        ASSERT_FALSE(ctx.readOnlyEffects());

        // Control check without EK_PRE_BLUR: fullscreen opaque element above marks the surface occluded.
        {
            Render::CRenderPass pass;
            auto                topOpaque = makeShared<SPassRecord>();
            pass.add(makeBelowSurface());
            pass.add(makeUnique<CRecordingElement>(CBox{0, 0, 1920, 1080}, CRegion{CBox{0, 0, 1920, 1080}}, false, topOpaque));
            pass.render(ctx, CRegion{CBox{0, 0, 1920, 1080}});
            EXPECT_TRUE(pass.elementOccluded(0));
        }

        // With active EK_PRE_BLUR between them: occludedAbove is cleared, so the surface below is not occluded.
        {
            mockRenderer->m_preBlurDraws = 0;

            Render::CRenderPass pass;
            auto                topOpaque = makeShared<SPassRecord>();
            pass.add(makeBelowSurface());
            pass.add(makeUnique<CPreBlurElement>());
            pass.add(makeUnique<CRecordingElement>(CBox{0, 0, 1920, 1080}, CRegion{CBox{0, 0, 1920, 1080}}, false, topOpaque));
            pass.render(ctx, CRegion{CBox{0, 0, 100, 100}});

            EXPECT_FALSE(pass.elementDiscarded(1));
            EXPECT_EQ(mockRenderer->m_preBlurDraws, 1);
            EXPECT_FALSE(pass.elementOccluded(0));
        }

        wlSurface.reset();
        wl_client_destroy(client);
    }

    TEST_F(CBlurOcclusionAndSmoothTest, PlanBackdropScopesSkipsCachedBlurHits) {
        Render::CRenderContext ctx;
        initContext(ctx);
        auto* mockRenderer = static_cast<CBlurTestRenderer*>(Render::renderer().get());

        // Frame 1 (cache miss): decoration drawn before live blur inside scope -> scope->required must be true.
        auto scopeMiss = makeShared<SBackdropScope>();
        auto blurMiss  = makeShared<SPassRecord>();
        {
            Render::CRenderPass pass;
            pass.add(makeUnique<CRectPassElement>(CRectPassElement::SRectData{.box = CBox{0, 0, 1920, 1080}, .color = Colors::BLUE}));
            pass.add(makeUnique<CBackdropScopePassElement>(CBackdropScopePassElement::eAction::BEGIN, scopeMiss));
            pass.add(makeUnique<CRectPassElement>(CRectPassElement::SRectData{.box = CBox{80, 80, 440, 340}, .color = Colors::RED.modifyA(0.5F)}));
            pass.add(makeUnique<CRecordingElement>(CBox{100, 100, 400, 300}, CRegion{}, true, blurMiss));
            pass.add(makeUnique<CBackdropScopePassElement>(CBackdropScopePassElement::eAction::END, scopeMiss));
            pass.render(ctx, CRegion{CBox{0, 0, 1920, 1080}});
        }
        ASSERT_TRUE(blurMiss->drawn);
        ASSERT_NE(blurMiss->backdropHash, 0ULL);
        EXPECT_TRUE(scopeMiss->required);
        EXPECT_FALSE(scopeMiss->damage.empty());

        // Frame 2 (100% cache hit): same backdrop hash + covered region -> scope->required must be false (no copy).
        mockRenderer->m_cachedHash   = blurMiss->backdropHash;
        mockRenderer->m_cachedRegion = CRegion{CBox{100, 100, 400, 300}};

        auto scopeHit = makeShared<SBackdropScope>();
        auto blurHit  = makeShared<SPassRecord>();
        {
            Render::CRenderPass pass;
            pass.add(makeUnique<CRectPassElement>(CRectPassElement::SRectData{.box = CBox{0, 0, 1920, 1080}, .color = Colors::BLUE}));
            pass.add(makeUnique<CBackdropScopePassElement>(CBackdropScopePassElement::eAction::BEGIN, scopeHit));
            pass.add(makeUnique<CRectPassElement>(CRectPassElement::SRectData{.box = CBox{80, 80, 440, 340}, .color = Colors::RED.modifyA(0.5F)}));
            pass.add(makeUnique<CRecordingElement>(CBox{100, 100, 400, 300}, CRegion{}, true, blurHit));
            pass.add(makeUnique<CBackdropScopePassElement>(CBackdropScopePassElement::eAction::END, scopeHit));
            pass.render(ctx, CRegion{CBox{150, 150, 100, 100}});
        }
        ASSERT_TRUE(blurHit->drawn);
        EXPECT_EQ(blurHit->backdropHash, blurMiss->backdropHash);
        EXPECT_FALSE(scopeHit->required);
        EXPECT_TRUE(scopeHit->damage.empty());
    }

    TEST_F(CBlurOcclusionAndSmoothTest, BeginBackdropScopeExpandsOnlyRecordedVariants) {
        auto*                  mockRenderer = static_cast<CBlurTestRenderer*>(Render::renderer().get());
        Render::CRenderContext ctx;
        initContext(ctx);

        ctx.m_data.currentFB = makeShared<CStubFramebuffer>();
        mockRenderer->m_expandedVariants.clear();

        auto scope      = makeShared<SBackdropScope>();
        scope->required = true;
        scope->damage   = CRegion{CBox{100, 100, 200, 200}};
        scope->addBlurVariant(Render::eBlurType::BLUR_LIQUID);

        Render::renderer()->beginBackdropScope(ctx, scope);
        Render::renderer()->endBackdropScope(ctx, scope);

        ASSERT_EQ(mockRenderer->m_expandedVariants.size(), 1U);
        EXPECT_EQ(mockRenderer->m_expandedVariants[0], Render::eBlurType::BLUR_LIQUID);
    }

    TEST(LiquidSmoothShader, CompilesWithGlslangAndMatchesNineTapGaussianWeights) {
        // Exact 9-tap discrete kernel: (84, 72, 45, 20, 6) / 370.
        constexpr double W0_ORIG = 84.0 / 370.0;
        constexpr double W1_ORIG = 72.0 / 370.0;
        constexpr double W2_ORIG = 45.0 / 370.0;
        constexpr double W3_ORIG = 20.0 / 370.0;
        constexpr double W4_ORIG = 6.0 / 370.0;

        constexpr double W0  = 0.22702702;
        constexpr double W12 = 0.31621622;
        constexpr double O12 = 1.38461538;
        constexpr double W34 = 0.07027027;
        constexpr double O34 = 3.23076923;

        // Bilinear 5-tap weights must sum to 1.0 and reconstruct each discrete tap weight.
        EXPECT_NEAR(W0 + 2.0 * (W12 + W34), 1.0, 1e-7);
        EXPECT_NEAR(W0, W0_ORIG, 1e-7);
        EXPECT_NEAR(W12 * (2.0 - O12), W1_ORIG, 1e-6);
        EXPECT_NEAR(W12 * (O12 - 1.0), W2_ORIG, 1e-6);
        EXPECT_NEAR(W34 * (4.0 - O34), W3_ORIG, 1e-6);
        EXPECT_NEAR(W34 * (O34 - 3.0), W4_ORIG, 1e-6);

        glslang_initialize_process();
        Render::CShaderLoader loader(Render::SHADER_INCLUDES, Render::FRAG_SHADERS);
        const auto            name   = std::string{Render::FRAG_SHADERS[Render::SH_FRAG_LIQUIDSMOOTH]};
        const auto            source = loader.process(name, {});

        // Confirm the bilinear texture() path is active.
        EXPECT_NE(source.find("texture(distTex"), std::string::npos);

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
        ASSERT_TRUE(glslang_shader_preprocess(shader, &input)) << glslang_shader_get_info_log(shader);
        ASSERT_TRUE(glslang_shader_parse(shader, &input)) << glslang_shader_get_info_log(shader);
        glslang_shader_delete(shader);
        glslang_finalize_process();
    }

}
