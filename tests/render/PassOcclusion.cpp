#include <Compositor.hpp>
#include <config/ConfigValue.hpp>
#include <config/lua/ConfigManager.hpp>
#include <config/shared/inotify/ConfigWatcher.hpp>
#include <config/supplementary/jeremy/Jeremy.hpp>
#include <event/EventBus.hpp>
#include <managers/eventLoop/EventLoopManager.hpp>
#include <output/Monitor.hpp>
#include <render/Context.hpp>
#include <render/pass/BackdropScopePassElement.hpp>
#include <render/pass/Pass.hpp>

#include "../helpers/LerpTestMocks.hpp"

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

    class CPassOcclusionRenderer : public LerpTest::CNullRenderer {
      public:
        explicit CPassOcclusionRenderer(float blurRadius) : m_blurRadius(blurRadius) {}

        void expandBlurDamage(CRegion& damage, float multiplier) const override {
            if (m_blurRadius <= 0.F || damage.empty())
                return;
            damage.expand(std::ceil(m_blurRadius * multiplier));
        }

      private:
        float m_blurRadius = 0.F;
    };

    struct SPassRecord {
        bool    drawn     = false;
        bool    discarded = false;
        CRegion damage;
    };

    class CRecordingPassElement : public IPassElement {
      public:
        CRecordingPassElement(CBox box, CRegion opaque, bool liveBlur, SP<SPassRecord> record) :
            m_box(box), m_opaque(std::move(opaque)), m_liveBlur(liveBlur), m_record(std::move(record)) {}

        std::vector<UP<IPassElement>> draw(Render::CRenderContext& ctx) override {
            m_record->drawn  = true;
            m_record->damage = ctx.m_data.damage.copy();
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

            m_previousCompositor = std::move(g_pCompositor);
            m_previousEventLoop  = std::move(g_pEventLoopManager);
            m_previousRenderer   = std::move(g_pHyprRenderer);
            m_previousEventBus   = std::move(Event::bus());
            m_previousConfig     = std::move(Config::mgr());
            m_previousWatcher    = std::move(Config::watcher());
            m_installedGlobals   = true;

            Event::bus()                        = makeUnique<Event::CEventBus>();
            g_pCompositor                       = makeUnique<CCompositor>(true);
            g_pCompositor->m_wlDisplay          = m_display.get();
            g_pCompositor->m_wlEventLoop        = wl_display_get_event_loop(m_display.get());
            g_pCompositor->m_drm.fd             = -1;
            g_pCompositor->m_drmRenderNode.fd   = -1;
            g_pCompositor->m_explicitConfigPath = "pass-occlusion-test.lua";

            Aquamarine::SBackendImplementationOptions backend;
            backend.backendType        = Aquamarine::AQ_BACKEND_NULL;
            g_pCompositor->m_aqBackend = Aquamarine::CBackend::create({backend}, Aquamarine::SBackendOptions{});
            ASSERT_TRUE(g_pCompositor->m_aqBackend);

            g_pEventLoopManager = makeUnique<CEventLoopManager>(m_display.get(), g_pCompositor->m_wlEventLoop);
            Config::Supplementary::Jeremy::flushCachedCfgPath();
            Config::watcher() = makeUnique<Config::CConfigWatcher>();
            Config::mgr()     = makeUnique<Config::Lua::CConfigManager>();
            CConfigValueBase::flushCaches();

            g_pHyprRenderer = makeUnique<CPassOcclusionRenderer>(10.F);
            if (g_pHyprRenderer->m_cursorTicker)
                wl_event_source_timer_update(g_pHyprRenderer->m_cursorTicker, 0);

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

            g_pHyprRenderer = std::move(m_previousRenderer);
            Config::mgr()     = std::move(m_previousConfig);
            Config::watcher() = std::move(m_previousWatcher);
            if (Config::mgr())
                CConfigValueBase::flushCaches();
            g_pEventLoopManager = std::move(m_previousEventLoop);
            g_pCompositor       = std::move(m_previousCompositor);
            Event::bus()        = std::move(m_previousEventBus);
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
        UP<CCompositor>                                            m_previousCompositor;
        UP<CEventLoopManager>                                      m_previousEventLoop;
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

}
