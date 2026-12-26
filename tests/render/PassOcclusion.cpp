#include <Compositor.hpp>
#include <config/ConfigValue.hpp>
#include <config/lua/ConfigManager.hpp>
#include <config/shared/inotify/ConfigWatcher.hpp>
#include <config/supplementary/jeremy/Jeremy.hpp>
#include <event/EventBus.hpp>
#include <eventLoop/EventLoopManager.hpp>
#include <output/Monitor.hpp>
#include <render/Context.hpp>
#include <render/pass/BackdropScopePassElement.hpp>
#include <render/pass/Pass.hpp>
#include <render/pass/RectPassElement.hpp>
#include <render/pass/TexPassElement.hpp>
#include <render/transformer/Transformer.hpp>

#include "../helpers/TestMocks.hpp"

#include <aquamarine/backend/Backend.hpp>
#include <gtest/gtest.h>
#include <cmath>
#include <memory>

namespace {

    class CPassOcclusionOutput : public Aquamarine::IOutput {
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

    class CPassOcclusionRenderer : public TestMocks::CNullRenderer {
      public:
        explicit CPassOcclusionRenderer(float blurRadius) : m_blurRadius(blurRadius) {}

        void expandBlurDamage(CRegion& damage, float multiplier) const override {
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

        uint64_t m_cachedHash = 0;
        CRegion  m_cachedRegion;

      private:
        float m_blurRadius = 0.F;
    };

    struct SPassRecord {
        bool     drawn        = false;
        bool     discarded    = false;
        uint64_t backdropHash = 0;
        CRegion  damage;
    };

    class CRecordingPassElement : public IPassElement {
      public:
        CRecordingPassElement(CBox box, CRegion opaque, bool liveBlur, SP<SPassRecord> record) :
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
            return "CRecordingPassElement";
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

    class CPassOcclusionTest : public ::testing::Test {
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
            Core::compositor()->m_explicitConfigPath = "pass-occlusion-test.lua";

            Aquamarine::SBackendImplementationOptions backend;
            backend.backendType             = Aquamarine::AQ_BACKEND_NULL;
            Core::compositor()->m_aqBackend = Aquamarine::CBackend::create({backend}, Aquamarine::SBackendOptions{});
            ASSERT_TRUE(Core::compositor()->m_aqBackend);

            EventLoop::mgr() = makeUnique<EventLoop::CEventLoopManager>(m_display.get(), Core::compositor()->m_wlEventLoop);
            Config::Supplementary::Jeremy::flushCachedCfgPath();
            Config::watcher() = makeUnique<Config::CConfigWatcher>();
            Config::mgr()     = makeUnique<Config::Lua::CConfigManager>();
            CConfigValueBase::flushCaches();

            Render::renderer() = makeUnique<CPassOcclusionRenderer>(10.F);

            m_monitor                    = makeShared<Monitor::CMonitor>(makeShared<CPassOcclusionOutput>());
            m_monitor->m_self            = m_monitor;
            m_monitor->m_size            = {1000, 1000};
            m_monitor->m_transformedSize = {1000, 1000};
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

    TEST_F(CPassOcclusionTest, OpaqueAboveLiveBlurCullsBlurAndBackgroundCompletely) {
        Render::CRenderContext ctx;
        initContext(ctx);
        auto                scope = makeShared<SBackdropScope>();
        Render::CRenderPass pass;

        auto                bgRec    = makeShared<SPassRecord>();
        auto                blurRec  = makeShared<SPassRecord>();
        auto                aboveRec = makeShared<SPassRecord>();

        // Back-to-front: background -> [backdrop scope: blur] -> fullscreen opaque above
        pass.add(makeUnique<CRecordingPassElement>(CBox{0, 0, 1000, 1000}, CRegion{CBox{0, 0, 1000, 1000}}, false, bgRec));
        pass.add(makeUnique<CBackdropScopePassElement>(CBackdropScopePassElement::eAction::BEGIN, scope));
        pass.add(makeUnique<CRecordingPassElement>(CBox{100, 100, 200, 200}, CRegion{}, true, blurRec));
        pass.add(makeUnique<CBackdropScopePassElement>(CBackdropScopePassElement::eAction::END, scope));
        pass.add(makeUnique<CRecordingPassElement>(CBox{0, 0, 1000, 1000}, CRegion{CBox{0, 0, 1000, 1000}}, false, aboveRec));

        pass.render(ctx, CRegion{CBox{0, 0, 1000, 1000}});

        EXPECT_TRUE(aboveRec->drawn);
        EXPECT_FALSE(aboveRec->discarded);

        EXPECT_FALSE(blurRec->drawn);
        EXPECT_TRUE(blurRec->discarded);

        EXPECT_FALSE(bgRec->drawn);
        EXPECT_TRUE(bgRec->discarded);

        EXPECT_FALSE(scope->required);
    }

    TEST_F(CPassOcclusionTest, OpaquePartiallyAboveLiveBlurCullsBlurAndPreservesBackdropHalo) {
        Render::CRenderContext ctx;
        initContext(ctx);
        Render::CRenderPass pass;

        auto                bgRec    = makeShared<SPassRecord>();
        auto                blurRec  = makeShared<SPassRecord>();
        auto                aboveRec = makeShared<SPassRecord>();

        // Background at [0, 1000]^2, live blur at [100, 300] x [100, 300],
        // opaque above covering right half of blur and beyond: [200, 1000] x [0, 1000].
        // Blur radius is 10 -> 2.F expansion gives 20px halo into [200, 220] x [80, 320].
        pass.add(makeUnique<CRecordingPassElement>(CBox{0, 0, 1000, 1000}, CRegion{}, false, bgRec));
        pass.add(makeUnique<CRecordingPassElement>(CBox{100, 100, 200, 200}, CRegion{}, true, blurRec));
        pass.add(makeUnique<CRecordingPassElement>(CBox{200, 0, 800, 1000}, CRegion{CBox{200, 0, 800, 1000}}, false, aboveRec));

        pass.render(ctx, CRegion{CBox{0, 0, 1000, 1000}});

        ASSERT_TRUE(aboveRec->drawn);
        ASSERT_TRUE(blurRec->drawn);
        ASSERT_TRUE(bgRec->drawn);

        // Blur element's own damage must exclude the opaque surface above it [200, 1000].
        EXPECT_TRUE(blurRec->damage.copy().intersect(CBox{200, 0, 800, 1000}).empty());
        EXPECT_FALSE(blurRec->damage.copy().intersect(CBox{100, 100, 100, 200}).empty());

        // Background below blur must still receive the 20px blur halo under the opaque edge [200, 220] x [100, 300],
        // while staying culled strictly outside the halo [240, 1000] x [0, 1000].
        EXPECT_FALSE(bgRec->damage.copy().intersect(CBox{200, 100, 20, 200}).empty());
        EXPECT_TRUE(bgRec->damage.copy().intersect(CBox{240, 0, 760, 1000}).empty());
    }

    TEST_F(CPassOcclusionTest, OpaqueBelowLiveBlurOccludesBehindWhileRenderingInsideBlurFootprint) {
        Render::CRenderContext ctx;
        initContext(ctx);
        Render::CRenderPass pass;

        auto                bgOutsideRec = makeShared<SPassRecord>();
        auto                bgFullRec    = makeShared<SPassRecord>();
        auto                opaqueBelow  = makeShared<SPassRecord>();
        auto                blurAbove    = makeShared<SPassRecord>();

        // Back-to-front:
        // 1. bgOutside strictly outside blur footprint ([600, 900] x [600, 900])
        // 2. bgFull covering whole monitor ([0, 1000]^2)
        // 3. opaqueBelow covering whole monitor ([0, 1000]^2)
        // 4. blurAbove at [100, 300] x [100, 300] (2.F expanded footprint = [80, 320] x [80, 320])
        pass.add(makeUnique<CRecordingPassElement>(CBox{600, 600, 300, 300}, CRegion{}, false, bgOutsideRec));
        pass.add(makeUnique<CRecordingPassElement>(CBox{0, 0, 1000, 1000}, CRegion{}, false, bgFullRec));
        pass.add(makeUnique<CRecordingPassElement>(CBox{0, 0, 1000, 1000}, CRegion{CBox{0, 0, 1000, 1000}}, false, opaqueBelow));
        pass.add(makeUnique<CRecordingPassElement>(CBox{100, 100, 200, 200}, CRegion{}, true, blurAbove));

        pass.render(ctx, CRegion{CBox{0, 0, 1000, 1000}});

        EXPECT_TRUE(blurAbove->drawn);
        ASSERT_TRUE(opaqueBelow->drawn);
        // opaqueBelow itself still renders across the full damage including the blur footprint.
        EXPECT_FALSE(opaqueBelow->damage.copy().intersect(CBox{80, 80, 240, 240}).empty());

        // Elements strictly behind opaqueBelow are fully occluded even inside blurAbove's footprint.
        EXPECT_FALSE(bgOutsideRec->drawn);
        EXPECT_TRUE(bgOutsideRec->discarded);
        EXPECT_FALSE(bgFullRec->drawn);
        EXPECT_TRUE(bgFullRec->discarded);
    }

    TEST_F(CPassOcclusionTest, PartialOpaqueBelowLiveBlurOccludesCoveredHalfOnly) {
        Render::CRenderContext ctx;
        initContext(ctx);
        Render::CRenderPass pass;

        auto                bgRec       = makeShared<SPassRecord>();
        auto                opaqueBelow = makeShared<SPassRecord>();
        auto                blurAbove   = makeShared<SPassRecord>();

        // opaqueBelow covers left half [0, 200] x [0, 1000]; blurAbove sits at [100, 300] x [100, 300]
        // (expanded footprint [80, 320] x [80, 320]).
        pass.add(makeUnique<CRecordingPassElement>(CBox{0, 0, 1000, 1000}, CRegion{}, false, bgRec));
        pass.add(makeUnique<CRecordingPassElement>(CBox{0, 0, 200, 1000}, CRegion{CBox{0, 0, 200, 1000}}, false, opaqueBelow));
        pass.add(makeUnique<CRecordingPassElement>(CBox{100, 100, 200, 200}, CRegion{}, true, blurAbove));

        pass.render(ctx, CRegion{CBox{0, 0, 1000, 1000}});

        ASSERT_TRUE(blurAbove->drawn);
        ASSERT_TRUE(opaqueBelow->drawn);
        ASSERT_TRUE(bgRec->drawn);

        // opaqueBelow still renders its portion of the live-blur band [80, 200] x [80, 320].
        EXPECT_FALSE(opaqueBelow->damage.copy().intersect(CBox{80, 80, 120, 240}).empty());
        // bgRec is occluded behind opaqueBelow ([0, 200]) even inside the blur band,
        // while still rendering the uncovered half [200, 320] x [80, 320].
        EXPECT_TRUE(bgRec->damage.copy().intersect(CBox{0, 0, 200, 1000}).empty());
        EXPECT_FALSE(bgRec->damage.copy().intersect(CBox{200, 80, 120, 240}).empty());
    }

    TEST_F(CPassOcclusionTest, PartialDamageOnUncachedLiveBlurExpandsToFullVisibleBlurRegion) {
        Render::CRenderContext ctx;
        initContext(ctx);

        Render::CRenderPass pass;
        auto                bgRec   = makeShared<SPassRecord>();
        auto                blurRec = makeShared<SPassRecord>();

        // On cache miss, uncached live blur must expand to the full visible blur region + 1.5*R+8 halo
        // so direct-composite buffers are never halo-contaminated across partial damage boundaries.
        pass.add(makeUnique<CRecordingPassElement>(CBox{0, 0, 1000, 1000}, CRegion{}, false, bgRec));
        pass.add(makeUnique<CRecordingPassElement>(CBox{100, 850, 800, 100}, CRegion{}, true, blurRec));

        const CRegion result = pass.render(ctx, CRegion{CBox{480, 850, 40, 100}});

        ASSERT_TRUE(bgRec->drawn);
        ASSERT_TRUE(blurRec->drawn);
        // blurRadius = 10 -> 1.5*10 + 8 = 23px halo around [100, 850, 800, 100] -> [77, 827, 846, 146]
        CRegion expectedBg{CBox{77, 827, 846, 146}};
        CRegion expectedBlur{CBox{100, 850, 800, 100}};
        EXPECT_TRUE(expectedBg.subtract(bgRec->damage).empty());
        EXPECT_TRUE(expectedBlur.subtract(result).empty());
        EXPECT_TRUE(expectedBlur.copy().subtract(ctx.m_data.finalDamage).empty());
    }

    TEST_F(CPassOcclusionTest, StackedUncachedLiveBlurExpandsFullVisibleRegionsWithoutContamination) {
        m_monitor->m_size            = {1200, 1000};
        m_monitor->m_transformedSize = {1200, 1000};

        Render::CRenderContext ctx;
        initContext(ctx);

        Render::CRenderPass pass;
        auto                bgRec    = makeShared<SPassRecord>();
        auto                lowerRec = makeShared<SPassRecord>();
        auto                upperRec = makeShared<SPassRecord>();

        // Back-to-front: background -> lower blur [100, 100, 1000, 800] -> upper blur [200, 200, 800, 600].
        // Small 20x20 input damage at center must expand both uncached blur layers to their full visible boxes.
        pass.add(makeUnique<CRecordingPassElement>(CBox{0, 0, 1200, 1000}, CRegion{}, false, bgRec));
        pass.add(makeUnique<CRecordingPassElement>(CBox{100, 100, 1000, 800}, CRegion{}, true, lowerRec));
        pass.add(makeUnique<CRecordingPassElement>(CBox{200, 200, 800, 600}, CRegion{}, true, upperRec));

        pass.render(ctx, CRegion{CBox{590, 490, 20, 20}});

        ASSERT_TRUE(bgRec->drawn);
        ASSERT_TRUE(lowerRec->drawn);
        ASSERT_TRUE(upperRec->drawn);

        EXPECT_TRUE((CRegion{CBox{100, 100, 1000, 800}}.subtract(ctx.m_data.finalDamage).empty()));
        EXPECT_TRUE((CRegion{CBox{200, 200, 800, 600}}.subtract(upperRec->damage).empty()));
        EXPECT_TRUE((CRegion{CBox{100, 100, 1000, 800}}.subtract(lowerRec->damage).empty()));
        EXPECT_TRUE((CRegion{CBox{77, 77, 1046, 846}}.subtract(bgRec->damage).empty()));
    }

    TEST_F(CPassOcclusionTest, PartialDamageOnCachedLiveBlurStaysPartialAndBackdropHashIsInvariant) {
        Render::CRenderContext ctx;
        initContext(ctx);
        auto* mockRenderer = static_cast<CPassOcclusionRenderer*>(Render::renderer().get());

        auto  recFull = makeShared<SPassRecord>();
        {
            Render::CRenderPass pass;
            pass.add(makeUnique<CRectPassElement>(CRectPassElement::SRectData{.box = CBox{0, 800, 400, 200}, .color = Colors::RED}));
            pass.add(makeUnique<CRectPassElement>(CRectPassElement::SRectData{.box = CBox{600, 800, 400, 200}, .color = Colors::BLUE}));
            pass.add(makeUnique<CRecordingPassElement>(CBox{100, 850, 800, 100}, CRegion{}, true, recFull));
            pass.render(ctx, CRegion{CBox{0, 0, 1000, 1000}});
        }
        ASSERT_TRUE(recFull->drawn);
        ASSERT_NE(recFull->backdropHash, 0ULL);

        mockRenderer->m_cachedHash   = recFull->backdropHash;
        mockRenderer->m_cachedRegion = CRegion{CBox{100, 850, 800, 100}};

        // Warm cache + partial left-side damage: hash must stay invariant and right side stay undamaged.
        auto recPartial = makeShared<SPassRecord>();
        {
            Render::CRenderPass pass;
            pass.add(makeUnique<CRectPassElement>(CRectPassElement::SRectData{.box = CBox{0, 800, 400, 200}, .color = Colors::RED}));
            pass.add(makeUnique<CRectPassElement>(CRectPassElement::SRectData{.box = CBox{600, 800, 400, 200}, .color = Colors::BLUE}));
            pass.add(makeUnique<CRecordingPassElement>(CBox{100, 850, 800, 100}, CRegion{}, true, recPartial));
            pass.render(ctx, CRegion{CBox{150, 880, 40, 40}});
        }

        ASSERT_TRUE(recPartial->drawn);
        EXPECT_EQ(recPartial->backdropHash, recFull->backdropHash);
        EXPECT_FALSE(recPartial->damage.copy().intersect(CBox{150, 880, 40, 40}).empty());
        EXPECT_TRUE(recPartial->damage.copy().intersect(CBox{700, 850, 200, 100}).empty());
    }

    TEST_F(CPassOcclusionTest, BackdropScopeExcludesOwnDecorationsFromBackdropHash) {
        Render::CRenderContext ctx;
        initContext(ctx);

        auto recA = makeShared<SPassRecord>();
        {
            Render::CRenderPass pass;
            auto                scope = makeShared<SBackdropScope>();
            pass.add(makeUnique<CRectPassElement>(CRectPassElement::SRectData{.box = CBox{0, 0, 1000, 1000}, .color = Colors::BLUE}));
            pass.add(makeUnique<CBackdropScopePassElement>(CBackdropScopePassElement::eAction::BEGIN, scope));
            // Window's own decoration inside its backdrop scope at position A
            pass.add(makeUnique<CRectPassElement>(CRectPassElement::SRectData{.box = CBox{100, 100, 400, 300}, .color = Colors::RED}));
            pass.add(makeUnique<CRecordingPassElement>(CBox{120, 120, 360, 260}, CRegion{}, true, recA));
            pass.add(makeUnique<CBackdropScopePassElement>(CBackdropScopePassElement::eAction::END, scope));
            pass.render(ctx, CRegion{CBox{0, 0, 1000, 1000}});
        }

        auto recB = makeShared<SPassRecord>();
        {
            Render::CRenderPass pass;
            auto                scope = makeShared<SBackdropScope>();
            pass.add(makeUnique<CRectPassElement>(CRectPassElement::SRectData{.box = CBox{0, 0, 1000, 1000}, .color = Colors::BLUE}));
            pass.add(makeUnique<CBackdropScopePassElement>(CBackdropScopePassElement::eAction::BEGIN, scope));
            // Same backdrop, but own decoration inside scope moved/resized
            pass.add(makeUnique<CRectPassElement>(CRectPassElement::SRectData{.box = CBox{140, 130, 420, 310}, .color = Colors::GREEN}));
            pass.add(makeUnique<CRecordingPassElement>(CBox{160, 150, 380, 270}, CRegion{}, true, recB));
            pass.add(makeUnique<CBackdropScopePassElement>(CBackdropScopePassElement::eAction::END, scope));
            pass.render(ctx, CRegion{CBox{0, 0, 1000, 1000}});
        }

        ASSERT_TRUE(recA->drawn);
        ASSERT_TRUE(recB->drawn);
        ASSERT_NE(recA->backdropHash, 0ULL);
        EXPECT_EQ(recA->backdropHash, recB->backdropHash);
    }

    TEST_F(CPassOcclusionTest, ClippedTexAndRectBoundingBoxesRespectClipBounds) {
        Render::CRenderContext ctx;
        initContext(ctx);
        m_monitor->m_scale = 1.25F;

        CTexPassElement clippedByRegion{CTexPassElement::SRenderData{
            .box        = {-400, -200, 3840, 1800},
            .clipRegion = CRegion{CBox{0, 40, 1920, 960}},
        }};
        const auto      bbRegion = clippedByRegion.boundingBox(ctx);
        ASSERT_TRUE(bbRegion.has_value());
        EXPECT_EQ(*bbRegion, (CBox{0, 32, 1536, 768}));

        CTexPassElement clippedByBox{CTexPassElement::SRenderData{
            .box     = {0, 0, 1920, 1080},
            .clipBox = {125, 250, 500, 250},
        }};
        const auto      bbBox = clippedByBox.boundingBox(ctx);
        ASSERT_TRUE(bbBox.has_value());
        EXPECT_EQ(*bbBox, (CBox{100, 200, 400, 200}));

        CRectPassElement rectClipped{CRectPassElement::SRectData{
            .box     = {0, 0, 1920, 1080},
            .clipBox = {250, 125, 250, 500},
        }};
        const auto       bbRect = rectClipped.boundingBox(ctx);
        ASSERT_TRUE(bbRect.has_value());
        EXPECT_EQ(*bbRect, (CBox{200, 100, 200, 400}));
    }

    TEST_F(CPassOcclusionTest, TopRoundedTitleBarRectReportsOpaqueInterior) {
        Render::CRenderContext ctx;
        initContext(ctx);
        m_monitor->m_scale = 1.25F;

        CRectPassElement titleBar{CRectPassElement::SRectData{
            .box     = {0, 0, 1250, 100},
            .color   = CHyprColor{0.15F, 0.15F, 0.18F, 1.F},
            .round   = Math::SCornerRadii{25.F, 25.F, 0.F, 0.F},
            .clipBox = {0, 0, 1250, 35},
        }};
        auto             opaque = titleBar.opaqueRegion(ctx);
        EXPECT_FALSE(opaque.empty());
        // Center of titlebar (x=20..980, y=0..28) must be opaque
        EXPECT_TRUE((CRegion{CBox{25, 2, 950, 24}}.subtract(opaque).empty()));
        // Top-left and top-right rounded corners must NOT be marked opaque
        EXPECT_TRUE((opaque.copy().intersect(CBox{0, 0, 18, 18}).empty()));
        EXPECT_TRUE((opaque.copy().intersect(CBox{982, 0, 18, 18}).empty()));
    }

    TEST_F(CPassOcclusionTest, FractionalScaleTexAndRectBoundingBoxesCoverRightAndBottomEdges) {
        Render::CRenderContext ctx;
        initContext(ctx);
        m_monitor->m_scale = 1.5F;

        // Physical box [152, 454) x [200, 242): at 1.5x, 152/1.5 = 101.333 and 302/1.5 = 201.333.
        // Rounding in logical space previously shrank x+w from 454 to 453, dropping pixel column 453.
        const CBox       physBox{152, 200, 302, 42};
        CTexPassElement  texEl{CTexPassElement::SRenderData{.box = physBox}};
        CRectPassElement rectEl{CRectPassElement::SRectData{.box = physBox, .color = Colors::WHITE}};

        const auto       texBB  = texEl.boundingBox(ctx);
        const auto       rectBB = rectEl.boundingBox(ctx);
        ASSERT_TRUE(texBB.has_value());
        ASSERT_TRUE(rectBB.has_value());

        const CBox texPhys  = Render::pixelBoxForLogical(*texBB, 1.5);
        const CBox rectPhys = Render::pixelBoxForLogical(*rectBB, 1.5);
        EXPECT_LE(texPhys.x, physBox.x);
        EXPECT_LE(texPhys.y, physBox.y);
        EXPECT_GE(texPhys.x + texPhys.w, physBox.x + physBox.w);
        EXPECT_GE(texPhys.y + texPhys.h, physBox.y + physBox.h);
        EXPECT_LE(rectPhys.x, physBox.x);
        EXPECT_LE(rectPhys.y, physBox.y);
        EXPECT_GE(rectPhys.x + rectPhys.w, physBox.x + physBox.w);
        EXPECT_GE(rectPhys.y + rectPhys.h, physBox.y + physBox.h);
    }

}
