#include <includes.hpp>
#include <gtest/gtest.h>

#include "../helpers/TestMocks.hpp"

#include <Compositor.hpp>
#include <animation/AnimationManager.hpp>
#include <config/ConfigValue.hpp>
#include <config/lua/ConfigManager.hpp>
#include <config/shared/animation/AnimationTree.hpp>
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
#include <output/MonitorResources.hpp>
#include <protocols/types/Buffer.hpp>
#include <render/Framebuffer.hpp>
#include <render/gl/blur/Kawase.hpp>
#include <state/MonitorState.hpp>
#include <state/workspace/State.hpp>

#include <aquamarine/backend/Backend.hpp>
#include <drm_fourcc.h>

#include <array>
#include <chrono>
#include <string>
#include <vector>

using namespace Render;
using namespace Render::GL;
using namespace std::chrono_literals;

namespace {

    struct SMockBlurPoolStats {
        uint32_t nextFbId    = 1;
        uint32_t nextTexId   = 100;
        int      created     = 0;
        int      allocated   = 0;
        int      released    = 0;
        int      onAllocHits = 0;
    };

    class CMockBlurTexture : public ITexture {
      public:
        explicit CMockBlurTexture(GLuint texId) {
            m_texID = texId;
        }
        void setTexParameter(GLenum, GLint) override {}
        void allocate(const Vector2D& size, uint32_t drmFormat) override {
            m_size      = size;
            m_drmFormat = drmFormat;
        }
        void update(uint32_t, uint8_t*, uint32_t, const CRegion&) override {}
    };

    class CMockBlurFramebuffer : public IFramebuffer {
      public:
        CMockBlurFramebuffer(std::string name, SP<SMockBlurPoolStats> stats) : IFramebuffer(name), m_stats(std::move(stats)), m_fbId(m_stats->nextFbId++) {
            ++m_stats->created;
        }

        void release() override {
            if (m_fbAllocated)
                ++m_stats->released;
            m_fbAllocated = false;
            m_tex.reset();
            m_size      = {};
            m_drmFormat = DRM_FORMAT_INVALID;
        }

        bool readPixels(CHLBufferReference, uint32_t, uint32_t, uint32_t, uint32_t) override {
            return false;
        }

        void bind() override {}
        void addStencil(SP<ITexture> tex) override {
            m_stencilTex = tex;
        }

        uint32_t fbId() const {
            return m_fbId;
        }

      private:
        bool internalAlloc(int w, int h, DRMFormat format) override {
            ++m_stats->allocated;
            auto tex         = makeShared<CMockBlurTexture>(m_stats->nextTexId++);
            tex->m_size      = {sc<double>(w), sc<double>(h)};
            tex->m_drmFormat = format;
            m_tex            = std::move(tex);
            return true;
        }

        SP<SMockBlurPoolStats> m_stats;
        uint32_t               m_fbId = 0;
    };

    class CPoolTestOutput : public Aquamarine::IOutput {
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

    class CPoolMockRenderer : public TestMocks::CNullRenderer {
      public:
        explicit CPoolMockRenderer(SP<SMockBlurPoolStats> stats) : m_stats(std::move(stats)) {}

        SP<IFramebuffer> createFB(const std::string& name) override {
            return makeShared<CMockBlurFramebuffer>(name, m_stats);
        }

      private:
        SP<SMockBlurPoolStats> m_stats;
    };

    class CBlurScratchPoolTest : public ::testing::Test {
      protected:
        void SetUp() override {
            m_display.reset(wl_display_create());
            ASSERT_TRUE(m_display);

            m_previousCompositor     = std::move(Core::compositor());
            m_previousEventLoop      = std::move(EventLoop::mgr());
            m_previousSocket2        = std::move(IPC::Socket2::sock());
            m_previousRenderer       = std::move(Render::renderer());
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
            m_installedGlobals       = true;

            Event::bus()                             = makeUnique<Event::CEventBus>();
            Desktop::windowState()                   = makeUnique<Desktop::CWindowState>();
            Desktop::focusState()                    = makeUnique<Desktop::CFocusState>();
            State::monitorState()                    = makeUnique<State::CMonitorStateTracker>();
            State::Workspace::state()                = makeUnique<State::Workspace::CState>();
            Fullscreen::controller()                 = makeUnique<Fullscreen::CFullscreenController>();
            Core::compositor()                       = makeUnique<Core::CCompositor>(true);
            Core::compositor()->m_wlDisplay          = m_display.get();
            Core::compositor()->m_wlEventLoop        = wl_display_get_event_loop(m_display.get());
            Core::compositor()->m_drm.fd             = -1;
            Core::compositor()->m_drmRenderNode.fd   = -1;
            Core::compositor()->m_explicitConfigPath = "blur-scratch-pool-test.lua";

            Aquamarine::SBackendImplementationOptions backendOpts;
            backendOpts.backendType         = Aquamarine::AQ_BACKEND_NULL;
            Core::compositor()->m_aqBackend = Aquamarine::CBackend::create({backendOpts}, Aquamarine::SBackendOptions{});
            ASSERT_TRUE(Core::compositor()->m_aqBackend);

            EventLoop::mgr()     = makeUnique<EventLoop::CEventLoopManager>(m_display.get(), Core::compositor()->m_wlEventLoop);
            IPC::Socket2::sock() = makeUnique<IPC::Socket2::CSocket2>();
            Config::Supplementary::Jeremy::flushCachedCfgPath();
            Config::watcher() = makeUnique<Config::CConfigWatcher>();
            Config::mgr()     = makeUnique<Config::Lua::CConfigManager>();
            CConfigValueBase::flushCaches();
            Animation::mgr()                     = makeUnique<Animation::CHyprAnimationManager>();
            Config::animationTree()              = makeUnique<Config::CAnimationTreeController>();
            Config::workspaceRuleMgr()           = makeUnique<Config::CWorkspaceRuleManager>();
            Layout::mgr()                        = makeUnique<Layout::CLayoutManager>();
            Layout::Supplementary::algoMatcher() = makeUnique<Layout::Supplementary::CWorkspaceAlgoMatcher>();

            m_stats            = makeShared<SMockBlurPoolStats>();
            Render::renderer() = makeUnique<CPoolMockRenderer>(m_stats);

            m_monitor                    = makeShared<Monitor::CMonitor>(makeShared<CPoolTestOutput>());
            m_monitor->m_self            = m_monitor;
            m_monitor->m_name            = "TEST-1";
            m_monitor->m_size            = {3840, 2160};
            m_monitor->m_transformedSize = {3840, 2160};
            m_monitor->m_scale           = 1.F;

            m_resources = makeUnique<Monitor::CMonitorResources>(m_monitor, DRM_FORMAT_ARGB8888, m_monitor->m_transformedSize, NColorManagement::DEFAULT_SRGB_IMAGE_DESCRIPTION);
        }

        void TearDown() override {
            m_resources.reset();
            m_monitor.reset();
            if (!m_installedGlobals)
                return;

            Fullscreen::controller()             = std::move(m_previousFullscreen);
            State::Workspace::state()            = std::move(m_previousWsState);
            State::monitorState()                = std::move(m_previousMonitorState);
            Layout::Supplementary::algoMatcher() = std::move(m_previousAlgoMatcher);
            Layout::mgr()                        = std::move(m_previousLayout);
            Config::workspaceRuleMgr()           = std::move(m_previousWorkspaceRules);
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

        SP<SMockBlurPoolStats>         m_stats;
        PHLMONITOR                     m_monitor;
        UP<Monitor::CMonitorResources> m_resources;

      private:
        std::unique_ptr<wl_display, decltype(&wl_display_destroy)> m_display{nullptr, wl_display_destroy};
        bool                                                       m_installedGlobals = false;
        UP<Core::CCompositor>                                      m_previousCompositor;
        UP<EventLoop::CEventLoopManager>                           m_previousEventLoop;
        UP<IPC::Socket2::CSocket2>                                 m_previousSocket2;
        UP<Render::IHyprRenderer>                                  m_previousRenderer;
        UP<Desktop::CWindowState>                                  m_previousWindows;
        UP<Desktop::CFocusState>                                   m_previousFocus;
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
    };

}

TEST_F(CBlurScratchPoolTest, MultipleProvidersShareIdenticalScratchPyramidFBs) {
    auto&     scratch   = m_resources->blurScratch();
    const int baseShift = blurPyramidBaseShift(3840, 2160);
    auto      onAlloc   = [&](const SP<IFramebuffer>&) { ++m_stats->onAllocHits; };

    const int allocsBefore = m_stats->allocated;

    // Provider 1 (Kawase, 3 passes) allocates shared levels[1..3].
    ASSERT_TRUE(scratch.acquire({3840, 2160}, DRM_FORMAT_ARGB8888, baseShift, 3, false, nullptr, onAlloc));
    EXPECT_EQ(m_stats->allocated - allocsBefore, 3);
    EXPECT_EQ(m_stats->onAllocHits, 3);

    std::array<uint32_t, 4> kawaseFbIds{};
    std::array<GLuint, 4>   kawaseTexIds{};
    for (int i = 1; i <= 3; ++i) {
        ASSERT_TRUE(scratch.levels[i]);
        ASSERT_TRUE(scratch.levels[i]->isAllocated());
        ASSERT_TRUE(scratch.levels[i]->getTexture());
        kawaseFbIds[i]  = dynamicPointerCast<CMockBlurFramebuffer>(scratch.levels[i])->fbId();
        kawaseTexIds[i] = scratch.levels[i]->getTexture()->m_texID;
    }

    // Provider 2 (Glass, 3 passes) reuses identical FBO/texture IDs with zero extra allocations.
    ASSERT_TRUE(scratch.acquire({3840, 2160}, DRM_FORMAT_ARGB8888, baseShift, 3, false, nullptr, onAlloc));
    EXPECT_EQ(m_stats->allocated - allocsBefore, 3);
    for (int i = 1; i <= 3; ++i) {
        EXPECT_EQ(dynamicPointerCast<CMockBlurFramebuffer>(scratch.levels[i])->fbId(), kawaseFbIds[i]);
        EXPECT_EQ(scratch.levels[i]->getTexture()->m_texID, kawaseTexIds[i]);
    }

    // Provider 3 (Liquid, 2 passes) also reuses levels[1..2] without thrashing level 3 mid-frame.
    ASSERT_TRUE(scratch.acquire({3840, 2160}, DRM_FORMAT_ARGB8888, baseShift, 2, false, nullptr, onAlloc));
    EXPECT_EQ(m_stats->allocated - allocsBefore, 3);
    for (int i = 1; i <= 2; ++i) {
        EXPECT_EQ(dynamicPointerCast<CMockBlurFramebuffer>(scratch.levels[i])->fbId(), kawaseFbIds[i]);
        EXPECT_EQ(scratch.levels[i]->getTexture()->m_texID, kawaseTexIds[i]);
    }
    EXPECT_TRUE(scratch.levels[3] && scratch.levels[3]->isAllocated());
}

TEST_F(CBlurScratchPoolTest, SharedScratchOwnershipInvalidatesAcrossProviders) {
    auto&     scratch   = m_resources->blurScratch();
    const int baseShift = blurPyramidBaseShift(1920, 1080);

    ASSERT_TRUE(scratch.acquire({1920, 1080}, DRM_FORMAT_ARGB8888, baseShift, 2, true));

    constexpr uint64_t LIQUID_ID = 10;
    constexpr uint64_t KAWASE_ID = 20;

    // Liquid writes and caches levels[1].
    scratch.markLevels1Write(LIQUID_ID, true);
    const uint64_t liquidGen = scratch.levels1Gen;
    EXPECT_EQ(scratch.levels1OwnerId, LIQUID_ID);

    // Subsequent partial cache update by Liquid keeps the same generation.
    scratch.markLevels1Write(LIQUID_ID, true);
    EXPECT_EQ(scratch.levels1OwnerId, LIQUID_ID);
    EXPECT_EQ(scratch.levels1Gen, liquidGen);

    // Kawase overwriting levels[1] as scratch invalidates Liquid's cached scratch generation.
    scratch.markLevels1Write(KAWASE_ID, false);
    EXPECT_EQ(scratch.levels1OwnerId, 0u);
    EXPECT_NE(scratch.levels1Gen, liquidGen);

    // Same ownership/generation isolation for halfUp.
    scratch.markHalfUpWrite(KAWASE_ID, true);
    const uint64_t halfUpGen = scratch.halfUpGen;
    EXPECT_EQ(scratch.halfUpOwnerId, KAWASE_ID);

    scratch.markHalfUpWrite(LIQUID_ID, false);
    EXPECT_EQ(scratch.halfUpOwnerId, 0u);
    EXPECT_NE(scratch.halfUpGen, halfUpGen);
}

TEST_F(CBlurScratchPoolTest, PassShrinkAndIdleFramesReleaseUnusedScratchLevels) {
    auto&     scratch   = m_resources->blurScratch();
    const int baseShift = blurPyramidBaseShift(1920, 1080);

    ASSERT_TRUE(scratch.acquire({1920, 1080}, DRM_FORMAT_ARGB8888, baseShift, 4, true));
    EXPECT_EQ(scratch.peakLevel, 4);
    const uint32_t lvl1Id = dynamicPointerCast<CMockBlurFramebuffer>(scratch.levels[1])->fbId();
    const uint32_t lvl2Id = dynamicPointerCast<CMockBlurFramebuffer>(scratch.levels[2])->fbId();

    // Shrink workload to 2 passes without halfUp for UNUSED_LEVEL_IDLE_FRAMES frames.
    for (uint32_t f = 0; f < Monitor::SBlurScratchPyramid::UNUSED_LEVEL_IDLE_FRAMES; ++f) {
        ASSERT_TRUE(scratch.acquire({1920, 1080}, DRM_FORMAT_ARGB8888, baseShift, 2, false));
        m_resources->tickBlurScratchFrame();
    }

    ASSERT_TRUE(scratch.levels[1] && scratch.levels[1]->isAllocated());
    ASSERT_TRUE(scratch.levels[2] && scratch.levels[2]->isAllocated());
    EXPECT_EQ(dynamicPointerCast<CMockBlurFramebuffer>(scratch.levels[1])->fbId(), lvl1Id);
    EXPECT_EQ(dynamicPointerCast<CMockBlurFramebuffer>(scratch.levels[2])->fbId(), lvl2Id);
    EXPECT_FALSE(scratch.levels[3]);
    EXPECT_FALSE(scratch.levels[4]);
    EXPECT_FALSE(scratch.halfUp);
    EXPECT_EQ(scratch.peakLevel, 2);

    // Claim levels[1] as cached; transient level 2 releases after UNUSED_LEVEL_IDLE_FRAMES,
    // while cached levels[1] survives until FULL_SCRATCH_IDLE_FRAMES.
    scratch.markLevels1Write(7, true);
    for (uint32_t f = 0; f < Monitor::SBlurScratchPyramid::UNUSED_LEVEL_IDLE_FRAMES; ++f)
        m_resources->tickBlurScratchFrame();

    EXPECT_TRUE(scratch.levels[1] && scratch.levels[1]->isAllocated());
    EXPECT_FALSE(scratch.levels[2]);

    for (uint32_t f = Monitor::SBlurScratchPyramid::UNUSED_LEVEL_IDLE_FRAMES; f < Monitor::SBlurScratchPyramid::FULL_SCRATCH_IDLE_FRAMES; ++f)
        m_resources->tickBlurScratchFrame();

    EXPECT_FALSE(scratch.hasAllocatedBuffers());

    // DPMS trim releases all scratch buffers immediately.
    ASSERT_TRUE(scratch.acquire({1920, 1080}, DRM_FORMAT_ARGB8888, baseShift, 3, true));
    ASSERT_TRUE(scratch.hasAllocatedBuffers());
    m_resources->trimForDPMSOff();
    EXPECT_FALSE(scratch.hasAllocatedBuffers());
}

TEST(KawaseMultiSlotCache, PacksDisjointRegionsAndIsolatesOverlappingZLayers) {
    constexpr size_t             MAX_SLOTS = CDualKawaseBlurProvider::MAX_CACHE_SLOTS;
    std::vector<SKawaseSlotMeta> slots;

    const CRegion                dock{CBox{400, 1000, 1120, 80}};
    const CRegion                topBar{CBox{0, 0, 1920, 36}};
    const CRegion                win1{CBox{100, 100, 500, 600}};
    const CRegion                win2Overlap{CBox{300, 200, 500, 600}};
    const CRegion                win3Overlap{CBox{350, 250, 500, 600}};
    const CRegion                win4Overlap{CBox{380, 280, 500, 600}};
    const CRegion                win5Overlap{CBox{400, 300, 500, 600}};

    // 1. First hash allocates slot 0.
    EXPECT_EQ(selectKawaseCacheSlot(slots, 101, dock, MAX_SLOTS), 0u);
    slots.push_back({.entries = {{.belowHash = 101, .validRegion = dock}}, .lastUsedSeq = 1});

    // 2. Disjoint hash packs into slot 0 with zero extra slot allocation.
    EXPECT_EQ(selectKawaseCacheSlot(slots, 102, topBar, MAX_SLOTS), 0u);
    slots[0].entries.push_back({.belowHash = 102, .validRegion = topBar});
    slots[0].lastUsedSeq = 2;

    // 3. Another disjoint window also packs into slot 0.
    EXPECT_EQ(selectKawaseCacheSlot(slots, 103, win1, MAX_SLOTS), 0u);
    slots[0].entries.push_back({.belowHash = 103, .validRegion = win1});
    slots[0].lastUsedSeq = 3;

    // 4. Overlapping window at a higher Z-level gets slot 1 instead of clobbering slot 0.
    EXPECT_EQ(selectKawaseCacheSlot(slots, 104, win2Overlap, MAX_SLOTS), 1u);
    slots.push_back({.entries = {{.belowHash = 104, .validRegion = win2Overlap}}, .lastUsedSeq = 4});

    // 5. Re-querying existing hashes finds their exact slots.
    EXPECT_EQ(selectKawaseCacheSlot(slots, 103, win1, MAX_SLOTS), 0u);
    EXPECT_EQ(selectKawaseCacheSlot(slots, 104, win2Overlap, MAX_SLOTS), 1u);

    // 6. Grow up to MAX_CACHE_SLOTS (4) for deeply stacked overlapping glass windows.
    EXPECT_EQ(selectKawaseCacheSlot(slots, 105, win3Overlap, MAX_SLOTS), 2u);
    slots.push_back({.entries = {{.belowHash = 105, .validRegion = win3Overlap}}, .lastUsedSeq = 5});
    EXPECT_EQ(selectKawaseCacheSlot(slots, 106, win4Overlap, MAX_SLOTS), 3u);
    slots.push_back({.entries = {{.belowHash = 106, .validRegion = win4Overlap}}, .lastUsedSeq = 6});

    // 7. Touch slot 0 so slot 1 becomes the LRU victim when a 5th overlapping Z-layer arrives.
    slots[0].lastUsedSeq = 10;
    EXPECT_EQ(selectKawaseCacheSlot(slots, 107, win5Overlap, MAX_SLOTS), 1u);
}

TEST(KawaseAdaptiveMotion, ReducesPassesDuringMotionAndCompensatesRadius) {
    int64_t passes = 0;
    float   radius = 0.F;

    // Idle: passes and radius are unchanged.
    adjustAdaptiveMotionBlur(3, 5.0F, false, passes, radius);
    EXPECT_EQ(passes, 3);
    EXPECT_FLOAT_EQ(radius, 5.0F);

    // Motion with passes >= 2: drops 1 pass and compensates radius by 1.45x.
    adjustAdaptiveMotionBlur(3, 5.0F, true, passes, radius);
    EXPECT_EQ(passes, 2);
    EXPECT_FLOAT_EQ(radius, 7.25F);

    adjustAdaptiveMotionBlur(2, 4.0F, true, passes, radius);
    EXPECT_EQ(passes, 1);
    EXPECT_FLOAT_EQ(radius, 5.8F);

    // Motion with passes <= 1: never drops below 1 pass (no-op).
    adjustAdaptiveMotionBlur(1, 5.0F, true, passes, radius);
    EXPECT_EQ(passes, 1);
    EXPECT_FLOAT_EQ(radius, 5.0F);
}
