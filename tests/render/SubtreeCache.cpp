#include <includes.hpp>
#include <gtest/gtest.h>

#define private public
#include <desktop/view/window/Window.hpp>
#undef private

#include <Compositor.hpp>
#include <animation/AnimationManager.hpp>
#include <config/ConfigValue.hpp>
#include <config/shared/complex/ComplexDataTypes.hpp>
#include <config/lua/ConfigManager.hpp>
#include <config/shared/animation/AnimationTree.hpp>
#include <config/shared/inotify/ConfigWatcher.hpp>
#include <desktop/view/window/WaylandBackend.hpp>
#include <desktop/view/window/Window.hpp>
#include <desktop/view/window/WindowPresentation.hpp>
#include <event/EventBus.hpp>
#include <output/Monitor.hpp>
#include <protocols/core/Compositor.hpp>
#include <render/Context.hpp>
#include <render/Framebuffer.hpp>
#include <render/SceneResources.hpp>
#include <render/Texture.hpp>
#include <render/decorations/DecorationPositioner.hpp>
#include <render/decorations/IHyprWindowDecoration.hpp>
#include <render/decorations/titlebar/DecorStyle.hpp>
#include <render/decorations/titlebar/TitleBar.hpp>
#include <render/pass/TransformedWindowPassElement.hpp>
#include <fullscreen/FullscreenController.hpp>
#include <protocols/types/Buffer.hpp>

#include <aquamarine/allocator/Swapchain.hpp>
#include <aquamarine/output/Output.hpp>
#include <gtest/gtest.h>
#include <hyprutils/os/FileDescriptor.hpp>
#include <sys/socket.h>
#include <array>
#include <cstdint>
#include <memory>
#include <vector>

namespace TitleBarDecor {
    struct STitleBarTestAccess {
        static void settle(CTitleBar& bar, float roll, float hover, float focus, const CHyprColor& col) {
            bar.m_sampleDue = false;
            bar.m_appColor  = col;
            bar.m_above     = roll > 0.F;
            bar.m_roll->setValueAndWarp(roll);
            bar.m_reveal->setValueAndWarp(0.F);
            bar.m_hover->setValueAndWarp(hover);
            bar.m_focus->setValueAndWarp(focus);
            bar.m_color->setValueAndWarp(col);
        }
    };
}

namespace Render {
    namespace {
        struct SSubtreeTestStats {
            int allocated = 0;
            int released  = 0;
            int destroyed = 0;
        };

        class CSubtreeTestTexture : public ITexture {
          public:
            void setTexParameter(GLenum, GLint) override {
                ;
            }
            void allocate(const Vector2D&, uint32_t) override {
                ;
            }
            void update(uint32_t, uint8_t*, uint32_t, const CRegion&) override {
                ;
            }
        };

        class CSubtreeTestFramebuffer : public IFramebuffer {
          public:
            explicit CSubtreeTestFramebuffer(SP<SSubtreeTestStats> stats) : m_stats(std::move(stats)) {
                ;
            }
            ~CSubtreeTestFramebuffer() override {
                ++m_stats->destroyed;
            }
            void release() override {
                if (m_fbAllocated)
                    ++m_stats->released;
                m_fbAllocated = false;
                m_tex.reset();
                m_size = {};
            }
            bool readPixels(CHLBufferReference, uint32_t, uint32_t, uint32_t, uint32_t) override {
                return false;
            }
            void bind() override {
                ;
            }
            void addStencil(SP<ITexture> texture) override {
                m_stencilTex = std::move(texture);
            }

          private:
            bool internalAlloc(int w, int h, DRMFormat format) override {
                ++m_stats->allocated;
                m_tex              = makeShared<CSubtreeTestTexture>();
                m_tex->m_size      = {sc<double>(w), sc<double>(h)};
                m_tex->m_drmFormat = format;
                return true;
            }

            SP<SSubtreeTestStats> m_stats;
        };

        class CBlurFlagPassElement : public IPassElement {
          public:
            CBlurFlagPassElement(bool liveBlur, bool precomputeBlur) : m_liveBlur(liveBlur), m_precomputeBlur(precomputeBlur) {
                ;
            }
            bool needsLiveBlur(CRenderContext&) override {
                return m_liveBlur;
            }
            bool needsPrecomputeBlur(CRenderContext&) override {
                return m_precomputeBlur;
            }
            const char* passName() override {
                return "CBlurFlagPassElement";
            }
            ePassElementType type() override {
                return EK_CUSTOM;
            }

          private:
            bool m_liveBlur       = false;
            bool m_precomputeBlur = false;
        };

        class CSubtreeStubOutput : public Aquamarine::IOutput {
          public:
            CSubtreeStubOutput() {
                swapchain = Aquamarine::CSwapchain::create(nullptr, nullptr);
            }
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

        class CSubtreeStubDecoration : public IHyprWindowDecoration {
          public:
            CSubtreeStubDecoration(PHLWINDOW w, eDecorationType type) : IHyprWindowDecoration(w), m_type(type) {
                ;
            }
            SDecorationPositioningInfo getPositioningInfo() override {
                return {};
            }
            void            onPositioningReply(const SDecorationPositioningReply&) override {}
            void            draw(Render::CRenderContext&, PHLMONITOR, float const&, const Render::SWindowRenderPresentation&) override {}
            eDecorationType getDecorationType() override {
                return m_type;
            }
            void updateWindow(PHLWINDOW) override {}
            void damageEntire() override {}

          private:
            eDecorationType m_type;
        };

        SP<IFramebuffer> makeAllocFB(const SP<SSubtreeTestStats>& stats, int w, int h, DRMFormat format = DRM_FORMAT_ARGB8888) {
            auto fb = makeShared<CSubtreeTestFramebuffer>(stats);
            EXPECT_TRUE(fb->alloc(w, h, format));
            return fb;
        }

        SSubtreeContentInput makeBaseContentInput() {
            SSubtreeContentInput input;
            input.surfaces.push_back(SSubtreeSurfaceFingerprint{
                .texID          = 42,
                .generation     = 1,
                .texType        = sc<uint8_t>(TEXTURE_RGBA),
                .texOpaque      = true,
                .bufferSize     = {800, 600},
                .surfaceSize    = {800, 600},
                .localOffset    = {0, 0},
                .transform      = 0,
                .bufferScale    = 1,
                .hasSource      = false,
                .hasDest        = false,
                .imageDescId    = 1,
                .alphaModifier  = 1.F,
                .overallOpacity = 1.F,
            });
            input.decorations.push_back(SSubtreeDecorationFingerprint{
                .type      = 3,
                .stateHash = 0x12345678ULL,
            });
            input.windowSize        = {800, 600};
            input.reportedSize      = {800, 600};
            input.canvasLocalOrigin = {1, 1};
            input.alpha             = 1.F;
            input.fadeAlpha         = 1.F;
            input.rounding          = Math::SCornerRadii{10.F};
            input.surfaceRounding   = Math::SCornerRadii{10.F};
            input.roundingPower     = 2.F;
            input.active            = true;
            input.decorated         = true;
            return input;
        }
    }

    TEST(SubtreeCache, HitOnMatchingKeyAndMissOnContentSizeOrFormatChange) {
        auto                   stats = makeShared<SSubtreeTestStats>();
        CSubtreeCache          cache;

        const int              ownerToken = 1;
        const auto             baseInput  = makeBaseContentInput();
        const uint64_t         baseHash   = computeSubtreeContentHash(baseInput);

        const SSubtreeCacheKey key{
            .contentHash     = baseHash,
            .targetPixelSize = {802, 602},
            .drmFormat       = DRM_FORMAT_ARGB8888,
            .monitorScale    = 1.F,
        };

        auto fb      = makeAllocFB(stats, 802, 602, DRM_FORMAT_ARGB8888);
        auto matteFB = makeAllocFB(stats, 802, 602, DRM_FORMAT_ARGB8888);

        ASSERT_TRUE(cache.store(&ownerToken, key, fb, matteFB, 10));
        EXPECT_EQ(cache.entryCount(), 1U);
        EXPECT_GT(cache.totalBytes(), 0U);

        // Exact key hit returns the stored FBOs and updates lastUsedFrame.
        auto* hit = cache.find(&ownerToken, key, 11);
        ASSERT_NE(hit, nullptr);
        EXPECT_EQ(hit->fb, fb);
        EXPECT_EQ(hit->matteFB, matteFB);
        EXPECT_EQ(hit->lastUsedFrame, 11U);

        // Miss when contentHash changes (surface m_generation bump).
        auto bumpedInput = baseInput;
        bumpedInput.surfaces[0].generation += 1;
        auto bumpedKey        = key;
        bumpedKey.contentHash = computeSubtreeContentHash(bumpedInput);
        EXPECT_NE(bumpedKey.contentHash, baseHash);
        EXPECT_EQ(cache.find(&ownerToken, bumpedKey, 12), nullptr);

        // Miss when decoration state changes.
        auto decoChangedInput = baseInput;
        decoChangedInput.decorations[0].stateHash ^= 0xFFULL;
        auto decoKey        = key;
        decoKey.contentHash = computeSubtreeContentHash(decoChangedInput);
        EXPECT_NE(decoKey.contentHash, baseHash);
        EXPECT_EQ(cache.find(&ownerToken, decoKey, 12), nullptr);

        // Miss when targetPixelSize changes.
        auto resizedKey            = key;
        resizedKey.targetPixelSize = {804, 602};
        EXPECT_EQ(cache.find(&ownerToken, resizedKey, 12), nullptr);

        // Miss when drmFormat changes.
        auto formatKey      = key;
        formatKey.drmFormat = DRM_FORMAT_ABGR16161616F;
        EXPECT_EQ(cache.find(&ownerToken, formatKey, 12), nullptr);

        // Miss when monitorScale changes.
        auto scaleKey         = key;
        scaleKey.monitorScale = 2.F;
        EXPECT_EQ(cache.find(&ownerToken, scaleKey, 12), nullptr);

        // Original key still hits because misses do not evict.
        EXPECT_NE(cache.find(&ownerToken, key, 12), nullptr);
    }

    TEST(SubtreeCache, PruneUnusedEvictsAfterTwoIdleFramesAndReleasesFBOs) {
        auto                   stats = makeShared<SSubtreeTestStats>();
        CSubtreeCache          cache;

        const int              owner = 1;
        const SSubtreeCacheKey key{
            .contentHash     = 0xAABBCCULL,
            .targetPixelSize = {256, 256},
            .drmFormat       = DRM_FORMAT_ARGB8888,
            .monitorScale    = 1.F,
        };

        ASSERT_TRUE(cache.store(&owner, key, makeAllocFB(stats, 256, 256), makeAllocFB(stats, 256, 256), 5));
        EXPECT_EQ(cache.entryCount(), 1U);
        EXPECT_EQ(stats->released, 0);
        EXPECT_EQ(stats->destroyed, 0);

        // Same frame and up to 2 idle frames retain the entry.
        cache.pruneUnused(5, 2);
        EXPECT_EQ(cache.entryCount(), 1U);
        cache.pruneUnused(6, 2);
        EXPECT_EQ(cache.entryCount(), 1U);
        cache.pruneUnused(7, 2);
        EXPECT_EQ(cache.entryCount(), 1U);

        // Once more than 2 unused frames have elapsed, the entry is evicted and FBOs released.
        cache.pruneUnused(8, 2);
        EXPECT_EQ(cache.entryCount(), 0U);
        EXPECT_EQ(cache.totalBytes(), 0U);
        EXPECT_EQ(stats->released, 2);
        EXPECT_EQ(stats->destroyed, 2);
        EXPECT_EQ(cache.find(&owner, key, 8), nullptr);
    }

    TEST(SubtreeCache, LRUEvictionRespectsMaxEntriesCap) {
        auto                                            stats = makeShared<SSubtreeTestStats>();
        CSubtreeCache                                   cache;
        std::array<int, CSubtreeCache::MAX_ENTRIES + 4> owners{};

        const auto                                      makeKey = [](uint64_t hash) {
            return SSubtreeCacheKey{
                .contentHash     = hash,
                .targetPixelSize = {64, 64},
                .drmFormat       = DRM_FORMAT_ARGB8888,
                .monitorScale    = 1.F,
            };
        };

        // Fill to MAX_ENTRIES across consecutive frames.
        for (size_t i = 0; i < CSubtreeCache::MAX_ENTRIES; ++i)
            ASSERT_TRUE(cache.store(&owners[i], makeKey(i + 1), makeAllocFB(stats, 64, 64), nullptr, sc<uint64_t>(i + 1)));

        EXPECT_EQ(cache.entryCount(), CSubtreeCache::MAX_ENTRIES);

        // Touch owner 0 so owner 1 becomes the least-recently-used entry.
        ASSERT_NE(cache.find(&owners[0], makeKey(1), 100), nullptr);

        // Storing one more entry must evict owner 1 while preserving owner 0.
        ASSERT_TRUE(cache.store(&owners[CSubtreeCache::MAX_ENTRIES], makeKey(999), makeAllocFB(stats, 64, 64), nullptr, 100));
        EXPECT_EQ(cache.entryCount(), CSubtreeCache::MAX_ENTRIES);
        EXPECT_EQ(cache.find(&owners[1], makeKey(2), 101), nullptr);
        EXPECT_NE(cache.find(&owners[0], makeKey(1), 101), nullptr);
        EXPECT_NE(cache.find(&owners[CSubtreeCache::MAX_ENTRIES], makeKey(999), 101), nullptr);
        EXPECT_EQ(stats->destroyed, 1);
    }

    TEST(SubtreeCache, LRUEvictionRespectsMaxBytesCap) {
        auto          stats = makeShared<SSubtreeTestStats>();
        CSubtreeCache cache;

        // 2048 x 2048 x 4 bytes = 16 MiB per entry; MAX_BYTES = 64 MiB fits 4 entries.
        constexpr int      W = 2048;
        constexpr int      H = 2048;
        std::array<int, 6> owners{};

        const auto         makeKey = [](uint64_t hash) {
            return SSubtreeCacheKey{
                .contentHash     = hash,
                .targetPixelSize = {W, H},
                .drmFormat       = DRM_FORMAT_ARGB8888,
                .monitorScale    = 1.F,
            };
        };

        for (size_t i = 0; i < 4; ++i)
            ASSERT_TRUE(cache.store(&owners[i], makeKey(i + 1), makeAllocFB(stats, W, H), nullptr, sc<uint64_t>(i + 1)));

        EXPECT_EQ(cache.entryCount(), 4U);
        EXPECT_EQ(cache.totalBytes(), CSubtreeCache::MAX_BYTES);

        // Inserting a 5th 16 MiB entry must evict the oldest (owner 0) to stay within 64 MiB.
        ASSERT_TRUE(cache.store(&owners[4], makeKey(5), makeAllocFB(stats, W, H), nullptr, 10));
        EXPECT_LE(cache.totalBytes(), CSubtreeCache::MAX_BYTES);
        EXPECT_EQ(cache.entryCount(), 4U);
        EXPECT_EQ(cache.find(&owners[0], makeKey(1), 11), nullptr);
        EXPECT_NE(cache.find(&owners[4], makeKey(5), 11), nullptr);
        EXPECT_EQ(stats->destroyed, 1);

        // An entry that alone exceeds MAX_BYTES (> 64 MiB) is rejected cleanly.
        const SSubtreeCacheKey oversizedKey{
            .contentHash     = 99,
            .targetPixelSize = {4096, 8192},
            .drmFormat       = DRM_FORMAT_ABGR16161616F,
            .monitorScale    = 1.F,
        };
        auto hugeFB = makeAllocFB(stats, 4096, 8192, DRM_FORMAT_ABGR16161616F);
        EXPECT_FALSE(cache.store(&owners[5], oversizedKey, hugeFB, nullptr, 12));
        EXPECT_EQ(cache.entryCount(), 4U);
        EXPECT_LE(cache.totalBytes(), CSubtreeCache::MAX_BYTES);
    }

    TEST(SubtreeCache, InvalidateClearAndReuseReleaseAllFBOsCleanly) {
        auto                   stats = makeShared<SSubtreeTestStats>();
        CSubtreeCache          cache;

        const int              ownerA = 1;
        const int              ownerB = 2;
        const SSubtreeCacheKey keyA{.contentHash = 10, .targetPixelSize = {128, 128}, .drmFormat = DRM_FORMAT_ARGB8888, .monitorScale = 1.F};
        const SSubtreeCacheKey keyB{.contentHash = 20, .targetPixelSize = {128, 128}, .drmFormat = DRM_FORMAT_ARGB8888, .monitorScale = 1.F};

        ASSERT_TRUE(cache.store(&ownerA, keyA, makeAllocFB(stats, 128, 128), makeAllocFB(stats, 128, 128), 1));
        ASSERT_TRUE(cache.store(&ownerB, keyB, makeAllocFB(stats, 128, 128), nullptr, 1));
        EXPECT_EQ(cache.entryCount(), 2U);

        // Invalidate ownerA releases only ownerA's two FBOs.
        cache.invalidate(&ownerA);
        EXPECT_EQ(cache.entryCount(), 1U);
        EXPECT_EQ(cache.find(&ownerA, keyA, 2), nullptr);
        EXPECT_NE(cache.find(&ownerB, keyB, 2), nullptr);
        EXPECT_EQ(stats->released, 2);
        EXPECT_EQ(stats->destroyed, 2);

        // takeReusable pops ownerB's FBO without reallocating or destroying it.
        SP<IFramebuffer> reusedFB;
        SP<IFramebuffer> reusedMatte;
        ASSERT_TRUE(cache.takeReusable(&ownerB, {128, 128}, DRM_FORMAT_ARGB8888, false, reusedFB, reusedMatte));
        ASSERT_TRUE(reusedFB);
        EXPECT_FALSE(reusedMatte);
        EXPECT_EQ(cache.entryCount(), 0U);
        EXPECT_EQ(cache.totalBytes(), 0U);

        // Re-store and verify clear() drops all remaining references.
        ASSERT_TRUE(cache.store(&ownerB, keyB, std::move(reusedFB), nullptr, 3));
        EXPECT_EQ(cache.entryCount(), 1U);
        cache.clear();
        EXPECT_EQ(cache.entryCount(), 0U);
        EXPECT_EQ(cache.totalBytes(), 0U);
        EXPECT_EQ(stats->released, 3);
        EXPECT_EQ(stats->destroyed, 3);
    }

    TEST(SubtreeCache, ComputeSubtreeContentHashSensitivity) {
        const auto     base     = makeBaseContentInput();
        const uint64_t baseHash = computeSubtreeContentHash(base);

        // Identical input is deterministic.
        EXPECT_EQ(computeSubtreeContentHash(base), baseHash);

        // Surface m_generation bump changes hash.
        {
            auto mod = base;
            mod.surfaces[0].generation += 1;
            EXPECT_NE(computeSubtreeContentHash(mod), baseHash);
        }

        // Surface texID change changes hash.
        {
            auto mod              = base;
            mod.surfaces[0].texID = 99;
            EXPECT_NE(computeSubtreeContentHash(mod), baseHash);
        }

        // Adding a subsurface changes hash.
        {
            auto mod = base;
            mod.surfaces.push_back(SSubtreeSurfaceFingerprint{
                .texID       = 77,
                .generation  = 1,
                .bufferSize  = {200, 100},
                .surfaceSize = {200, 100},
                .localOffset = {10, 20},
            });
            EXPECT_NE(computeSubtreeContentHash(mod), baseHash);
        }

        // Window alpha / fadeAlpha changes hash.
        {
            auto mod  = base;
            mod.alpha = 0.75F;
            EXPECT_NE(computeSubtreeContentHash(mod), baseHash);
        }
        {
            auto mod      = base;
            mod.fadeAlpha = 0.5F;
            EXPECT_NE(computeSubtreeContentHash(mod), baseHash);
        }

        // Rounding and roundingPower changes hash.
        {
            auto mod     = base;
            mod.rounding = Math::SCornerRadii{16.F};
            EXPECT_NE(computeSubtreeContentHash(mod), baseHash);
        }
        {
            auto mod          = base;
            mod.roundingPower = 3.F;
            EXPECT_NE(computeSubtreeContentHash(mod), baseHash);
        }

        // Active state and blur / matte flags change hash.
        {
            auto mod   = base;
            mod.active = !base.active;
            EXPECT_NE(computeSubtreeContentHash(mod), baseHash);
        }
        {
            auto mod          = base;
            mod.hasBlur       = true;
            mod.needsMatte    = true;
            mod.matteLocalBox = {1, 1, 800, 600};
            EXPECT_NE(computeSubtreeContentHash(mod), baseHash);
        }

        // Viewport source/dest and buffer transform changes hash.
        {
            auto mod                       = base;
            mod.surfaces[0].hasSource      = true;
            mod.surfaces[0].viewportSource = {0, 0, 400, 300};
            EXPECT_NE(computeSubtreeContentHash(mod), baseHash);
        }
        {
            auto mod                  = base;
            mod.surfaces[0].transform = 1;
            EXPECT_NE(computeSubtreeContentHash(mod), baseHash);
        }
    }

    TEST(SubtreeCache, SceneResourcesAdvanceFramePrunesCacheAndKeyHashMatchesEquality) {
        auto                   stats     = makeShared<SSubtreeTestStats>();
        auto                   resources = makeShared<CSceneResources>(PHLMONITORREF{});
        const int              owner     = 7;
        const SSubtreeCacheKey keyA{
            .contentHash     = 0x11223344ULL,
            .targetPixelSize = {320, 240},
            .drmFormat       = DRM_FORMAT_ARGB8888,
            .monitorScale    = 1.5F,
        };
        const SSubtreeCacheKey keyB = keyA;
        EXPECT_EQ(keyA, keyB);
        EXPECT_EQ(SSubtreeCacheKeyHash{}(keyA), SSubtreeCacheKeyHash{}(keyB));

        const uint64_t f0 = resources->subtreeFrameIndex();
        ASSERT_TRUE(resources->subtreeCache().store(&owner, keyA, makeAllocFB(stats, 320, 240), nullptr, f0));
        EXPECT_EQ(resources->subtreeCache().entryCount(), 1U);

        resources->advanceSubtreeFrame();
        EXPECT_EQ(resources->subtreeCache().entryCount(), 1U);
        resources->advanceSubtreeFrame();
        EXPECT_EQ(resources->subtreeCache().entryCount(), 1U);
        resources->advanceSubtreeFrame();
        EXPECT_EQ(resources->subtreeCache().entryCount(), 0U);
        EXPECT_EQ(stats->destroyed, 1);
    }

    TEST(SubtreeCache, TransformedWindowBlocksCachingWhenNestedPassNeedsBlurOrIsolated) {
        CRenderContext ctx;
        auto           resources = makeShared<CSceneResources>(PHLMONITORREF{});
        ASSERT_TRUE(ctx.begin(resources));

        auto liveBlurPass = makeUnique<CRenderPass>();
        liveBlurPass->add(makeUnique<CBlurFlagPassElement>(true, false));
        CTransformedWindowPassElement liveEl{CTransformedWindowPassElement::SData{.pass = std::move(liveBlurPass)}};
        EXPECT_FALSE(liveEl.canCacheSubtree(ctx));

        auto preBlurPass = makeUnique<CRenderPass>();
        preBlurPass->add(makeUnique<CBlurFlagPassElement>(false, true));
        CTransformedWindowPassElement preEl{CTransformedWindowPassElement::SData{.pass = std::move(preBlurPass)}};
        EXPECT_FALSE(preEl.canCacheSubtree(ctx));

        ctx.reset();
        auto isolatedResources = makeShared<CSceneResources>(SP<IFramebuffer>{});
        ASSERT_TRUE(ctx.begin(isolatedResources));
        auto cleanPass = makeUnique<CRenderPass>();
        cleanPass->add(makeUnique<CBlurFlagPassElement>(false, false));
        CTransformedWindowPassElement isolatedEl{CTransformedWindowPassElement::SData{.pass = std::move(cleanPass)}};
        EXPECT_FALSE(isolatedEl.canCacheSubtree(ctx));
        ctx.reset();
    }

    TEST(SubtreeCache, WindowDestroyEventEvictsSubtreeCacheAndDynamicDecorationsBypassCache) {
        auto                                                       prevBus        = std::move(Event::bus());
        auto                                                       prevCompositor = std::move(Core::compositor());
        auto                                                       prevWatcher    = std::move(Config::watcher());
        auto                                                       prevConfig     = std::move(Config::mgr());
        auto                                                       prevAnimations = std::move(Animation::mgr());
        auto                                                       prevAnimTree   = std::move(Config::animationTree());
        auto                                                       prevCoreComp   = std::move(PROTO::compositor);
        auto                                                       prevDecoPos    = std::move(Render::decorationPositioner());

        std::unique_ptr<wl_display, decltype(&wl_display_destroy)> display(wl_display_create(), wl_display_destroy);
        ASSERT_TRUE(display);

        std::array<int, 2> sockets = {-1, -1};
        ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sockets.data()), 0);
        Hyprutils::OS::CFileDescriptor serverFd{sockets[0]};
        Hyprutils::OS::CFileDescriptor clientFd{sockets[1]};
        wl_client*                     client = wl_client_create(display.get(), serverFd.get());
        ASSERT_NE(client, nullptr);
        (void)serverFd.take();

        Event::bus()                      = makeUnique<Event::CEventBus>();
        Core::compositor()                = makeUnique<Core::CCompositor>(true);
        Core::compositor()->m_wlDisplay   = display.get();
        Core::compositor()->m_wlEventLoop = wl_display_get_event_loop(display.get());
        Config::watcher()                 = makeUnique<Config::CConfigWatcher>();
        Config::mgr()                     = makeUnique<Config::Lua::CConfigManager>();
        CConfigValueBase::flushCaches();
        Animation::mgr()               = makeUnique<Animation::CHyprAnimationManager>();
        Config::animationTree()        = makeUnique<Config::CAnimationTreeController>();
        PROTO::compositor              = makeUnique<CWLCompositorProtocol>(&wl_compositor_interface, 6, "subtree-test-compositor");
        Render::decorationPositioner() = makeUnique<Render::CDecorationPositioner>();

        auto monitor    = makeShared<Monitor::CMonitor>(makeShared<CSubtreeStubOutput>());
        monitor->m_self = monitor;

        auto resources = makeShared<CSceneResources>(PHLMONITORREF{monitor});
        auto stats     = makeShared<SSubtreeTestStats>();

        auto window  = Desktop::View::CWindow::create(makeUnique<Desktop::View::CWaylandBackend>(nullptr));
        auto surf    = makeShared<CWLSurfaceResource>(makeShared<CWlSurface>(client, 6, 2));
        surf->m_self = surf;
        window->wlSurface()->assign(surf, window);

        // Verify decoration cache-bypass policy in canCacheSubtree().
        {
            CRenderContext ctx;
            ASSERT_TRUE(ctx.begin(resources));

            auto makeElement = [&] {
                auto pass = makeUnique<CRenderPass>();
                pass->add(makeUnique<CBlurFlagPassElement>(false, false));
                return CTransformedWindowPassElement{CTransformedWindowPassElement::SData{
                    .pass   = std::move(pass),
                    .window = window,
                }};
            };

            auto borderDeco = makeShared<CSubtreeStubDecoration>(window, DECORATION_BORDER);
            window->presentation().addDecoration(borderDeco);
            EXPECT_TRUE(makeElement().canCacheSubtree(ctx));

            auto groupbarDeco = makeShared<CSubtreeStubDecoration>(window, DECORATION_GROUPBAR);
            window->presentation().addDecoration(groupbarDeco);
            EXPECT_FALSE(makeElement().canCacheSubtree(ctx));

            window->presentation().removeDecoration(groupbarDeco.get());
            EXPECT_TRUE(makeElement().canCacheSubtree(ctx));

            auto customDeco = makeShared<CSubtreeStubDecoration>(window, DECORATION_CUSTOM);
            window->presentation().addDecoration(customDeco);
            EXPECT_FALSE(makeElement().canCacheSubtree(ctx));

            window->presentation().removeDecoration(customDeco.get());
            window->presentation().removeDecoration(borderDeco.get());
            ctx.reset();
        }

        // Store an entry keyed by the window pointer and destroy the window so ~CWindow() emits window.destroy with strongRef == 0.
        const SSubtreeCacheKey key{
            .contentHash     = 0x55667788ULL,
            .targetPixelSize = {256, 256},
            .drmFormat       = DRM_FORMAT_ARGB8888,
            .monitorScale    = 1.F,
        };
        const void* rawOwner = window.get();
        ASSERT_TRUE(resources->subtreeCache().store(rawOwner, key, makeAllocFB(stats, 256, 256), nullptr, resources->subtreeFrameIndex()));
        EXPECT_EQ(resources->subtreeCache().entryCount(), 1U);

        window->wlSurface()->unassign();
        window.reset();

        EXPECT_EQ(resources->subtreeCache().entryCount(), 0U);
        EXPECT_EQ(resources->subtreeCache().totalBytes(), 0U);
        EXPECT_EQ(stats->destroyed, 1);

        resources.reset();
        monitor.reset();
        surf.reset();
        wl_display_destroy_clients(display.get());

        Render::decorationPositioner() = std::move(prevDecoPos);
        PROTO::compositor              = std::move(prevCoreComp);
        Animation::mgr()               = std::move(prevAnimations);
        Config::animationTree()        = std::move(prevAnimTree);
        Config::mgr()                  = std::move(prevConfig);
        Config::watcher()              = std::move(prevWatcher);
        if (Config::mgr())
            CConfigValueBase::flushCaches();
        Core::compositor() = std::move(prevCompositor);
        Event::bus()       = std::move(prevBus);
    }

    TEST(SubtreeCache, TitleBarSubtreeCacheKeyHitsOnStaticStateAndInvalidatesOnChange) {
        auto                                                       prevBus        = std::move(Event::bus());
        auto                                                       prevCompositor = std::move(Core::compositor());
        auto                                                       prevWatcher    = std::move(Config::watcher());
        auto                                                       prevConfig     = std::move(Config::mgr());
        auto                                                       prevAnimations = std::move(Animation::mgr());
        auto                                                       prevAnimTree   = std::move(Config::animationTree());
        auto                                                       prevCoreComp   = std::move(PROTO::compositor);
        auto                                                       prevDecoPos    = std::move(Render::decorationPositioner());
        auto                                                       prevFS         = std::move(Fullscreen::controller());

        std::unique_ptr<wl_display, decltype(&wl_display_destroy)> display(wl_display_create(), wl_display_destroy);
        ASSERT_TRUE(display);

        std::array<int, 2> sockets = {-1, -1};
        ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sockets.data()), 0);
        Hyprutils::OS::CFileDescriptor serverFd{sockets[0]};
        Hyprutils::OS::CFileDescriptor clientFd{sockets[1]};
        wl_client*                     client = wl_client_create(display.get(), serverFd.get());
        ASSERT_NE(client, nullptr);
        (void)serverFd.take();

        Event::bus()                      = makeUnique<Event::CEventBus>();
        Core::compositor()                = makeUnique<Core::CCompositor>(true);
        Core::compositor()->m_wlDisplay   = display.get();
        Core::compositor()->m_wlEventLoop = wl_display_get_event_loop(display.get());
        Config::watcher()                 = makeUnique<Config::CConfigWatcher>();
        Config::mgr()                     = makeUnique<Config::Lua::CConfigManager>();
        CConfigValueBase::flushCaches();
        Animation::mgr()               = makeUnique<Animation::CHyprAnimationManager>();
        Config::animationTree()        = makeUnique<Config::CAnimationTreeController>();
        PROTO::compositor              = makeUnique<CWLCompositorProtocol>(&wl_compositor_interface, 6, "subtree-titlebar-test");
        Render::decorationPositioner() = makeUnique<Render::CDecorationPositioner>();
        Fullscreen::controller()       = makeUnique<Fullscreen::CFullscreenController>();
        TitleBarDecor::Style::init();

        *CConfigValue<Config::BOOL>("decoration:lerp_titlebars:enabled").ptr()                             = true;
        *sc<Config::CCornersData*>(CConfigValue<Config::IComplexConfigValue>("decoration:rounding").ptr()) = Config::CCornersData{12};
        TitleBarDecor::Style::reloaded();

        auto monitor     = makeShared<Monitor::CMonitor>(makeShared<CSubtreeStubOutput>());
        monitor->m_self  = monitor;
        monitor->m_scale = 1.0F;

        auto resources = makeShared<CSceneResources>(PHLMONITORREF{monitor});
        auto window    = Desktop::View::CWindow::create(makeUnique<Desktop::View::CWaylandBackend>(nullptr));
        auto surf      = makeShared<CWLSurfaceResource>(makeShared<CWlSurface>(client, 6, 2));
        surf->m_self   = surf;
        window->wlSurface()->assign(surf, window);
        window->m_monitor  = monitor;
        window->m_isMapped = true;
        window->setBox(CBox{100, 100, 600, 400});
        window->finishAnimation();
        const_cast<Desktop::View::CWindowMetadata&>(window->metadata()).updateTitle("Initial Title");

        auto titleBar = makeShared<TitleBarDecor::CTitleBar>(window);
        window->presentation().addDecoration(titleBar);

        // CTitleBar opts into subtree caching in canCacheSubtree().
        {
            CRenderContext ctx;
            ASSERT_TRUE(ctx.begin(resources));
            auto pass = makeUnique<CRenderPass>();
            pass->add(makeUnique<CBlurFlagPassElement>(false, false));
            CTransformedWindowPassElement el{CTransformedWindowPassElement::SData{
                .pass   = std::move(pass),
                .window = window,
            }};
            EXPECT_TRUE(el.canCacheSubtree(ctx));
            ctx.reset();
        }

        // Pending initial app-color sample bypasses cache so paint() runs sample().
        EXPECT_FALSE(titleBar->subtreeCacheHash(monitor, 1.0F).has_value());

        // Settled rolled-out bar produces a deterministic hash invariant to drag translation.
        const CHyprColor opaqueBg{0.15F, 0.16F, 0.18F, 1.0F};
        TitleBarDecor::STitleBarTestAccess::settle(*titleBar, 1.0F, 0.0F, 1.0F, opaqueBg);
        const auto hashBase = titleBar->subtreeCacheHash(monitor, 1.0F);
        ASSERT_TRUE(hashBase.has_value());
        EXPECT_EQ(titleBar->subtreeCacheHash(monitor, 1.0F), hashBase);

        window->setBox(CBox{350, 240, 600, 400});
        window->finishAnimation();
        EXPECT_EQ(titleBar->subtreeCacheHash(monitor, 1.0F), hashBase);

        // State mutations must invalidate the hash.
        const_cast<Desktop::View::CWindowMetadata&>(window->metadata()).updateTitle("Updated Title");
        const auto hashTitle = titleBar->subtreeCacheHash(monitor, 1.0F);
        ASSERT_TRUE(hashTitle.has_value());
        EXPECT_NE(*hashTitle, *hashBase);
        const_cast<Desktop::View::CWindowMetadata&>(window->metadata()).updateTitle("Initial Title");

        EXPECT_NE(titleBar->subtreeCacheHash(monitor, 0.85F), hashBase);

        monitor->m_scale = 1.5F;
        EXPECT_NE(titleBar->subtreeCacheHash(monitor, 1.0F), hashBase);
        monitor->m_scale = 1.0F;

        TitleBarDecor::STitleBarTestAccess::settle(*titleBar, 1.0F, 0.5F, 1.0F, opaqueBg);
        EXPECT_NE(titleBar->subtreeCacheHash(monitor, 1.0F), hashBase);

        TitleBarDecor::STitleBarTestAccess::settle(*titleBar, 1.0F, 0.0F, 0.2F, opaqueBg);
        EXPECT_NE(titleBar->subtreeCacheHash(monitor, 1.0F), hashBase);

        TitleBarDecor::STitleBarTestAccess::settle(*titleBar, 0.5F, 0.0F, 1.0F, opaqueBg);
        EXPECT_NE(titleBar->subtreeCacheHash(monitor, 1.0F), hashBase);

        window->setBox(CBox{350, 240, 720, 400});
        window->finishAnimation();
        TitleBarDecor::STitleBarTestAccess::settle(*titleBar, 1.0F, 0.0F, 1.0F, opaqueBg);
        EXPECT_NE(titleBar->subtreeCacheHash(monitor, 1.0F), hashBase);

        // Opaque rolled-out titlebar expands shadow cutout and restores uniform top radii.
        {
            CBox               cutoutBox{350, 240, 720, 400};
            Math::SCornerRadii radii{0.F, 0.F, 12.F, 12.F};
            EXPECT_TRUE(TitleBarDecor::CTitleBar::expandOpaqueCutout(window, 1.0F, cutoutBox, radii));
            EXPECT_DOUBLE_EQ(cutoutBox.y, 240.0 - TitleBarDecor::Style::height());
            EXPECT_DOUBLE_EQ(cutoutBox.height, 400.0 + TitleBarDecor::Style::height());
            EXPECT_FLOAT_EQ(radii.topLeft, 12.F);
            EXPECT_FLOAT_EQ(radii.topRight, 12.F);
            EXPECT_FLOAT_EQ(radii.bottomRight, 12.F);
            EXPECT_FLOAT_EQ(radii.bottomLeft, 12.F);
        }

        // Translucent window alpha or translucent titlebar color must NOT expand cutout.
        {
            CBox               cutoutBox{350, 240, 720, 400};
            Math::SCornerRadii radii{0.F, 0.F, 12.F, 12.F};
            EXPECT_FALSE(TitleBarDecor::CTitleBar::expandOpaqueCutout(window, 0.85F, cutoutBox, radii));
            EXPECT_DOUBLE_EQ(cutoutBox.y, 240.0);
            EXPECT_FLOAT_EQ(radii.topLeft, 0.F);
        }
        {
            TitleBarDecor::STitleBarTestAccess::settle(*titleBar, 1.0F, 0.0F, 1.0F, CHyprColor{0.15F, 0.16F, 0.18F, 0.7F});
            CBox               cutoutBox{350, 240, 720, 400};
            Math::SCornerRadii radii{0.F, 0.F, 12.F, 12.F};
            EXPECT_FALSE(TitleBarDecor::CTitleBar::expandOpaqueCutout(window, 1.0F, cutoutBox, radii));
        }
        // Rolled-up titlebar (!above) must NOT expand cutout.
        {
            TitleBarDecor::STitleBarTestAccess::settle(*titleBar, 0.0F, 0.0F, 1.0F, opaqueBg);
            CBox               cutoutBox{350, 240, 720, 400};
            Math::SCornerRadii radii{0.F, 0.F, 12.F, 12.F};
            EXPECT_FALSE(TitleBarDecor::CTitleBar::expandOpaqueCutout(window, 1.0F, cutoutBox, radii));
        }

        window->presentation().removeDecoration(titleBar.get());
        titleBar.reset();
        window->wlSurface()->unassign();
        window.reset();
        resources.reset();
        monitor.reset();
        surf.reset();
        wl_display_destroy_clients(display.get());

        TitleBarDecor::Style::exit();
        Fullscreen::controller()       = std::move(prevFS);
        Render::decorationPositioner() = std::move(prevDecoPos);
        PROTO::compositor              = std::move(prevCoreComp);
        Animation::mgr()               = std::move(prevAnimations);
        Config::animationTree()        = std::move(prevAnimTree);
        Config::mgr()                  = std::move(prevConfig);
        Config::watcher()              = std::move(prevWatcher);
        if (Config::mgr())
            CConfigValueBase::flushCaches();
        Core::compositor() = std::move(prevCompositor);
        Event::bus()       = std::move(prevBus);
    }
}
