#include <Compositor.hpp>
#include <animation/AnimationManager.hpp>
#include <config/ConfigValue.hpp>
#include <config/lua/ConfigManager.hpp>
#include <config/shared/animation/AnimationTree.hpp>
#include <config/shared/inotify/ConfigWatcher.hpp>
#include <event/EventBus.hpp>
#include <eventLoop/EventLoopManager.hpp>
#include <output/Monitor.hpp>
#include <output/MonitorFrameScheduler.hpp>
#include <output/OutputCommitCoordinator.hpp>
#include <protocols/PresentationTime.hpp>
#include <protocols/types/Buffer.hpp>
#include <render/Framebuffer.hpp>
#include <render/Renderer.hpp>
#include <render/SyncFDManager.hpp>

#include <aquamarine/allocator/Swapchain.hpp>
#include <aquamarine/backend/Backend.hpp>
#include <aquamarine/output/Output.hpp>
#include <drm_fourcc.h>
#include <gtest/gtest.h>

#include <chrono>
#include <cerrno>
#include <memory>
#include <vector>

using namespace Monitor;
using namespace std::chrono_literals;

namespace {
    class CQueuedTestOutput : public Aquamarine::IOutput {
      public:
        CQueuedTestOutput() {
            swapchain = Aquamarine::CSwapchain::create(nullptr, nullptr);
            state->setEnabled(false);
        }

        bool commit() override {
            ++m_syncCommitCalls;
            return m_syncCommitResult;
        }
        bool test() override {
            ++m_testCalls;
            return m_testResult;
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
        uint32_t commitCapabilities() const override {
            return m_caps;
        }
        SCommitSubmission commitAsync(const SCommitOptions&) override {
            ++m_asyncCommitCalls;
            if (m_rejectAsyncWithError != 0)
                return {.id = 0, .error = m_rejectAsyncWithError};
            const uint64_t id = m_nextCommitId++;
            m_submittedIds.push_back(id);
            return {.id = id, .error = 0};
        }
        void scheduleFrame(const scheduleFrameReason) override {
            ++m_scheduleFrameCalls;
        }

        uint32_t              m_caps                 = AQ_OUTPUT_COMMIT_CAPABILITY_QUEUED | AQ_OUTPUT_COMMIT_CAPABILITY_TIMED;
        bool                  m_syncCommitResult     = true;
        bool                  m_testResult           = true;
        int                   m_rejectAsyncWithError = 0;
        int                   m_syncCommitCalls      = 0;
        int                   m_asyncCommitCalls     = 0;
        int                   m_testCalls            = 0;
        int                   m_scheduleFrameCalls   = 0;
        uint64_t              m_nextCommitId         = 10;
        std::vector<uint64_t> m_submittedIds;
    };

    class CTestOverlayBuffer : public IHLBuffer {
      public:
        Aquamarine::eBufferCapability caps() override {
            return Aquamarine::BUFFER_CAPABILITY_DATAPTR;
        }
        Aquamarine::eBufferType type() override {
            return Aquamarine::BUFFER_TYPE_DMABUF;
        }
        void update(const CRegion&) override {}
        bool isSynchronous() override {
            return false;
        }
        bool good() override {
            return true;
        }
        void sendRelease() override {}
        void lock() override {
            ++m_lockCalls;
            IHLBuffer::lock();
        }
        void unlock() override {
            ++m_unlockCalls;
            IHLBuffer::unlock();
        }

        int m_lockCalls   = 0;
        int m_unlockCalls = 0;
    };

    class CMinimalTestRenderer : public Render::IHyprRenderer {
      public:
        eType type() override {
            return RT_GL;
        }
        Render::SRenderResult endRender(const std::function<void()>&) override {
            return {};
        }
        void                       submitImplicitSync() override {}
        UP<Render::ISyncFDManager> createSyncFDManager() override {
            return nullptr;
        }
        WP<Render::IElementRenderer> elementRenderer() override {
            return nullptr;
        }
        SP<Render::ITexture> createStencilTexture(int, int) override {
            return nullptr;
        }
        SP<Render::ITexture> createTexture(bool) override {
            return nullptr;
        }
        SP<Render::ITexture> createTexture(uint32_t, uint8_t*, uint32_t, const Vector2D&, bool, bool) override {
            return nullptr;
        }
        SP<Render::ITexture> createTexture(const Aquamarine::SDMABUFAttrs&, bool, const NColorManagement::SColorRepresentation&) override {
            return nullptr;
        }
        SP<Render::ITexture> createTexture(int, int, unsigned char*) override {
            return nullptr;
        }
        SP<Render::ITexture> createTexture(cairo_surface_t*) override {
            return nullptr;
        }
        SP<Render::ITexture> createTexture(std::span<const float>, size_t) override {
            return nullptr;
        }
        bool explicitSyncSupported() override {
            return true;
        }
        bool fp16Supported() override {
            return false;
        }
        std::vector<SDRMFormat> getDRMFormats() override {
            return {};
        }
        std::vector<uint64_t> getDRMFormatModifiers(DRMFormat) override {
            return {};
        }
        SP<Render::IFramebuffer> createFB(const std::string&) override {
            return nullptr;
        }
        void disableScissor() override {}
        void blend(bool) override {}
        void drawShadow(Render::CRenderContext&, const CBox&, Math::SCornerRadii, float, int, const Config::CGradientValueData&, float,
                        const Render::SWindowRenderPresentation&) override {}
        void drawShadow(Render::CRenderContext&, const CBox&, Math::SCornerRadii, float, int, const Config::CGradientValueData&, const Config::CGradientValueData&, float, float,
                        const Render::SWindowRenderPresentation&) override {}
        void drawGlow(Render::CRenderContext&, const CBox&, Math::SCornerRadii, float, int, const Config::CGradientValueData&, int, float) override {}
        void drawGlow(Render::CRenderContext&, const CBox&, Math::SCornerRadii, float, int, const Config::CGradientValueData&, const Config::CGradientValueData&, float, int,
                      float) override {}
        void setViewport(int, int, int, int) override {}
        SP<Render::IFramebuffer> blurFramebuffer(Render::CRenderContext&, SP<Render::IFramebuffer>, float, const CRegion&, const Render::SBlurContext&) override {
            return nullptr;
        }
        void refreshBlurProvider() override {}
        void expandBlurDamage(CRegion&, float) const override {}
        bool blurProviderIsAnimated(Render::CRenderContext&) const override {
            return false;
        }
        bool blurProviderRequiresLiveBlur() const override {
            return false;
        }
        bool reloadShaders(const std::string&) override {
            return false;
        }

      private:
        void                      renderOffToMain(Render::CRenderContext&, SP<Render::IFramebuffer>) override {}
        SP<Render::IRenderbuffer> getOrCreateRenderbufferInternal(SP<Aquamarine::IBuffer>, uint32_t) override {
            return nullptr;
        }
    };
}

class ScalingOverlayAndAsyncQueue : public ::testing::Test {
  protected:
    void SetUp() override {
        m_previousCompositor   = std::move(Core::compositor());
        m_previousEventLoop    = std::move(EventLoop::mgr());
        m_previousRenderer     = std::move(Render::renderer());
        m_previousBus          = std::move(Event::bus());
        m_previousWatcher      = std::move(Config::watcher());
        m_previousConfig       = std::move(Config::mgr());
        m_previousAnimations   = std::move(Animation::mgr());
        m_previousTree         = std::move(Config::animationTree());
        m_previousPresentation = std::move(PROTO::presentation);

        Event::bus()       = makeUnique<Event::CEventBus>();
        Core::compositor() = makeUnique<Core::CCompositor>(true);
        Config::watcher()  = makeUnique<Config::CConfigWatcher>();
        Config::mgr()      = makeUnique<Config::Lua::CConfigManager>();
        CConfigValueBase::flushCaches();
        Animation::mgr()        = makeUnique<Animation::CHyprAnimationManager>();
        Config::animationTree() = makeUnique<Config::CAnimationTreeController>();

        m_display.reset(wl_display_create());
        ASSERT_TRUE(m_display);
        Core::compositor()->m_wlDisplay     = m_display.get();
        Core::compositor()->m_wlEventLoop   = wl_display_get_event_loop(m_display.get());
        Core::compositor()->m_drm.fd        = -1;
        Core::compositor()->m_instancePath  = std::string(128, 'x');
        Core::compositor()->m_sessionActive = true;

        Aquamarine::SBackendImplementationOptions backend;
        backend.backendType             = Aquamarine::AQ_BACKEND_NULL;
        Core::compositor()->m_aqBackend = Aquamarine::CBackend::create({backend}, Aquamarine::SBackendOptions{});
        ASSERT_TRUE(Core::compositor()->m_aqBackend);

        EventLoop::mgr()    = makeUnique<EventLoop::CEventLoopManager>(m_display.get(), Core::compositor()->m_wlEventLoop);
        Render::renderer()  = makeUnique<CMinimalTestRenderer>();
        PROTO::presentation = makeUnique<CPresentationProtocol>(&wp_presentation_interface, 2, "scaling-overlay-async-test");

        m_output                            = makeShared<CQueuedTestOutput>();
        m_monitor                           = makeShared<CMonitor>(m_output);
        m_monitor->m_self                   = m_monitor;
        m_monitor->m_name                   = "TEST-ASYNC-1";
        m_monitor->m_enabled                = true;
        m_monitor->m_refreshRate            = 120.F;
        m_monitor->m_size                   = {1920, 1080};
        m_monitor->m_pixelSize              = {1920, 1080};
        m_monitor->m_transformedSize        = {1920, 1080};
        m_monitor->m_scale                  = 1.F;
        m_monitor->m_frameScheduler         = makeUnique<CMonitorFrameScheduler>(m_monitor);
        m_monitor->m_frameScheduler->m_self = WP<CMonitorFrameScheduler>(m_monitor->m_frameScheduler);
    }

    void TearDown() override {
        m_monitor.reset();
        m_output.reset();
        PROTO::presentation     = std::move(m_previousPresentation);
        Render::renderer()      = std::move(m_previousRenderer);
        EventLoop::mgr()        = std::move(m_previousEventLoop);
        Animation::mgr()        = std::move(m_previousAnimations);
        Config::animationTree() = std::move(m_previousTree);
        Config::mgr()           = std::move(m_previousConfig);
        Config::watcher()       = std::move(m_previousWatcher);
        if (Config::mgr())
            CConfigValueBase::flushCaches();
        Core::compositor() = std::move(m_previousCompositor);
        Event::bus()       = std::move(m_previousBus);
    }

    void dispatchIdle() {
        wl_event_loop_dispatch_idle(Core::compositor()->m_wlEventLoop);
    }

    std::unique_ptr<wl_display, decltype(&wl_display_destroy)> m_display{nullptr, wl_display_destroy};
    SP<CQueuedTestOutput>                                      m_output;
    PHLMONITOR                                                 m_monitor;

  private:
    UP<Core::CCompositor>                m_previousCompositor;
    UP<EventLoop::CEventLoopManager>     m_previousEventLoop;
    UP<Render::IHyprRenderer>            m_previousRenderer;
    UP<Event::CEventBus>                 m_previousBus;
    UP<Config::CConfigWatcher>           m_previousWatcher;
    UP<Config::IConfigManager>           m_previousConfig;
    UP<Animation::CHyprAnimationManager> m_previousAnimations;
    UP<Config::CAnimationTreeController> m_previousTree;
    UP<CPresentationProtocol>            m_previousPresentation;
};

TEST_F(ScalingOverlayAndAsyncQueue, ScanoutPlaneBoxesScale1080pTo4KAndLetterbox16By9On16By10) {
    // 1080p fullscreen surface on a 4K display (scale 2 logical 1920x1080 -> pixel 3840x2160)
    const auto scaled4K = Monitor::computeScanoutPlaneBoxes(SScanoutPlaneBoxesInput{
        .bufferSize         = {1920, 1080},
        .bufferScale        = 1,
        .surfaceTransform   = WL_OUTPUT_TRANSFORM_NORMAL,
        .hasViewportSource  = false,
        .viewportSource     = {},
        .logicalDstBox      = {0, 0, 1920, 1080},
        .monitorLogicalSize = {1920, 1080},
        .monitorPixelSize   = {3840, 2160},
        .monitorTransform   = WL_OUTPUT_TRANSFORM_NORMAL,
        .monitorScale       = 2.F,
    });
    ASSERT_TRUE(scaled4K.has_value());
    EXPECT_TRUE(scaled4K->custom);
    EXPECT_EQ(scaled4K->srcBox, (CBox{0, 0, 1920, 1080}));
    EXPECT_EQ(scaled4K->dstBox, (CBox{0, 0, 3840, 2160}));

    // 16:9 letterboxed video subsurface centered on a 16:10 1920x1200 display (scale 1)
    const auto letterbox1610 = Monitor::computeScanoutPlaneBoxes(SScanoutPlaneBoxesInput{
        .bufferSize         = {1920, 1080},
        .bufferScale        = 1,
        .surfaceTransform   = WL_OUTPUT_TRANSFORM_NORMAL,
        .hasViewportSource  = false,
        .viewportSource     = {},
        .logicalDstBox      = {0, 60, 1920, 1080},
        .monitorLogicalSize = {1920, 1200},
        .monitorPixelSize   = {1920, 1200},
        .monitorTransform   = WL_OUTPUT_TRANSFORM_NORMAL,
        .monitorScale       = 1.F,
    });
    ASSERT_TRUE(letterbox1610.has_value());
    EXPECT_TRUE(letterbox1610->custom);
    EXPECT_EQ(letterbox1610->srcBox, (CBox{0, 0, 1920, 1080}));
    EXPECT_EQ(letterbox1610->dstBox, (CBox{0, 60, 1920, 1080}));

    // 16:9 letterboxed video subsurface on a 2880x1800 display at 1.5x scale (logical 1920x1200)
    const auto letterboxScaled = Monitor::computeScanoutPlaneBoxes(SScanoutPlaneBoxesInput{
        .bufferSize         = {1920, 1080},
        .bufferScale        = 1,
        .surfaceTransform   = WL_OUTPUT_TRANSFORM_NORMAL,
        .hasViewportSource  = false,
        .viewportSource     = {},
        .logicalDstBox      = {0, 60, 1920, 1080},
        .monitorLogicalSize = {1920, 1200},
        .monitorPixelSize   = {2880, 1800},
        .monitorTransform   = WL_OUTPUT_TRANSFORM_NORMAL,
        .monitorScale       = 1.5F,
    });
    ASSERT_TRUE(letterboxScaled.has_value());
    EXPECT_TRUE(letterboxScaled->custom);
    EXPECT_EQ(letterboxScaled->srcBox, (CBox{0, 0, 1920, 1080}));
    EXPECT_EQ(letterboxScaled->dstBox, (CBox{0, 90, 2880, 1620}));

    // Viewport crop with bufferScale=2 and out-of-range clamp to buffer bounds
    const auto cropped = Monitor::computeScanoutPlaneBoxes(SScanoutPlaneBoxesInput{
        .bufferSize         = {1920, 1080},
        .bufferScale        = 2,
        .surfaceTransform   = WL_OUTPUT_TRANSFORM_NORMAL,
        .hasViewportSource  = true,
        .viewportSource     = {80, 45, 900, 520},
        .logicalDstBox      = {0, 0, 1920, 1080},
        .monitorLogicalSize = {1920, 1080},
        .monitorPixelSize   = {1920, 1080},
        .monitorTransform   = WL_OUTPUT_TRANSFORM_NORMAL,
        .monitorScale       = 1.F,
    });
    ASSERT_TRUE(cropped.has_value());
    EXPECT_TRUE(cropped->custom);
    EXPECT_EQ(cropped->srcBox, (CBox{160, 90, 1760, 990}));
    EXPECT_EQ(cropped->dstBox, (CBox{0, 0, 1920, 1080}));

    // Native 1:1 uncropped fullscreen does not require custom primary plane boxes
    const auto native1to1 = Monitor::computeScanoutPlaneBoxes(SScanoutPlaneBoxesInput{
        .bufferSize         = {1920, 1080},
        .bufferScale        = 1,
        .surfaceTransform   = WL_OUTPUT_TRANSFORM_NORMAL,
        .hasViewportSource  = false,
        .viewportSource     = {},
        .logicalDstBox      = {0, 0, 1920, 1080},
        .monitorLogicalSize = {1920, 1080},
        .monitorPixelSize   = {1920, 1080},
        .monitorTransform   = WL_OUTPUT_TRANSFORM_NORMAL,
        .monitorScale       = 1.F,
    });
    ASSERT_TRUE(native1to1.has_value());
    EXPECT_FALSE(native1to1->custom);

    // Out-of-monitor destination is rejected
    const auto outOfBounds = Monitor::computeScanoutPlaneBoxes(SScanoutPlaneBoxesInput{
        .bufferSize         = {1920, 1080},
        .bufferScale        = 1,
        .surfaceTransform   = WL_OUTPUT_TRANSFORM_NORMAL,
        .hasViewportSource  = false,
        .viewportSource     = {},
        .logicalDstBox      = {100, 0, 1920, 1080},
        .monitorLogicalSize = {1920, 1080},
        .monitorPixelSize   = {1920, 1080},
        .monitorTransform   = WL_OUTPUT_TRANSFORM_NORMAL,
        .monitorScale       = 1.F,
    });
    EXPECT_FALSE(outOfBounds.has_value());

    // SFailedScanoutKey differentiates rounded srcBox / dstBox on resize or aspect change
    CMonitor::SFailedScanoutKey key{
        .format   = DRM_FORMAT_XRGB8888,
        .modifier = DRM_FORMAT_MOD_LINEAR,
        .size     = {1920, 1080},
        .srcBox   = {0, 0, 1920, 1080},
        .dstBox   = {0, 60, 1920, 1080},
        .tearing  = false,
    };
    EXPECT_TRUE(key.matches(nullptr, DRM_FORMAT_XRGB8888, DRM_FORMAT_MOD_LINEAR, {1920, 1080}, false, {0, 0, 1920, 1080}, {0, 60, 1920, 1080}));
    EXPECT_FALSE(key.matches(nullptr, DRM_FORMAT_XRGB8888, DRM_FORMAT_MOD_LINEAR, {1920, 1080}, false, {0, 0, 1920, 1080}, {0, 0, 1920, 1200}));
    EXPECT_FALSE(key.matches(nullptr, DRM_FORMAT_XRGB8888, DRM_FORMAT_MOD_LINEAR, {1920, 1080}, false, {160, 90, 1600, 900}, {0, 60, 1920, 1080}));
}

TEST_F(ScalingOverlayAndAsyncQueue, OverlayPlanesDefaultOffAndCandidateRejectionGates) {
    auto overlayConfig = CConfigValue<Config::BOOL>("render:overlay_planes");
    EXPECT_FALSE(*overlayConfig);

#ifdef AQUAMARINE_HAS_OVERLAY_PLANES
    SOverlayEligibilityInput base{
        .configEnabled       = true,
        .hasOverlayPlanes    = true,
        .monitorEnabled      = true,
        .dpmsOn              = true,
        .isMirror            = false,
        .hasMirrors          = false,
        .directScanoutActive = false,
        .sessionLocked       = false,
        .overviewActive      = false,
        .outputCaptured      = false,
        .multiGpu            = false,
        .softwareCursor      = false,
        .screenShaderActive  = false,
        .hasRoundedCorners   = false,
        .occluded            = false,
        .hasEffectsOrBlur    = false,
        .hasPopups           = false,
        .opaque              = true,
        .isDmaBuf            = true,
        .formatSupported     = true,
        .transformMatches    = true,
        .colorManagementOk   = true,
        .insideMonitorBounds = true,
    };

    EXPECT_TRUE(Monitor::isOverlayCandidateEligible(base));

    {
        auto disabled          = base;
        disabled.configEnabled = false;
        EXPECT_FALSE(Monitor::isOverlayCandidateEligible(disabled));
    }
    {
        auto occluded     = base;
        occluded.occluded = true;
        EXPECT_FALSE(Monitor::isOverlayCandidateEligible(occluded));
    }
    {
        auto rounded              = base;
        rounded.hasRoundedCorners = true;
        EXPECT_FALSE(Monitor::isOverlayCandidateEligible(rounded));
    }
    {
        auto locked          = base;
        locked.sessionLocked = true;
        EXPECT_FALSE(Monitor::isOverlayCandidateEligible(locked));
    }
    {
        auto mirrored     = base;
        mirrored.isMirror = true;
        EXPECT_FALSE(Monitor::isOverlayCandidateEligible(mirrored));
    }
    {
        auto hasMirrors       = base;
        hasMirrors.hasMirrors = true;
        EXPECT_FALSE(Monitor::isOverlayCandidateEligible(hasMirrors));
    }
    {
        auto overview           = base;
        overview.overviewActive = true;
        EXPECT_FALSE(Monitor::isOverlayCandidateEligible(overview));
    }
    {
        auto captured           = base;
        captured.outputCaptured = true;
        EXPECT_FALSE(Monitor::isOverlayCandidateEligible(captured));
    }
    {
        auto ds                = base;
        ds.directScanoutActive = true;
        EXPECT_FALSE(Monitor::isOverlayCandidateEligible(ds));
    }
    {
        auto effects             = base;
        effects.hasEffectsOrBlur = true;
        EXPECT_FALSE(Monitor::isOverlayCandidateEligible(effects));
    }
    {
        auto popups      = base;
        popups.hasPopups = true;
        EXPECT_FALSE(Monitor::isOverlayCandidateEligible(popups));
    }
    {
        auto swCursor           = base;
        swCursor.softwareCursor = true;
        EXPECT_FALSE(Monitor::isOverlayCandidateEligible(swCursor));
    }
    {
        auto screenShader               = base;
        screenShader.screenShaderActive = true;
        EXPECT_FALSE(Monitor::isOverlayCandidateEligible(screenShader));
    }
    {
        auto badFormat            = base;
        badFormat.formatSupported = false;
        EXPECT_FALSE(Monitor::isOverlayCandidateEligible(badFormat));
    }

    // With default-off config, selectOverlayCandidate returns false and clears any stale overlay state.
    m_output->state->setOverlayPlanes({Aquamarine::SOverlayPlaneState{}});
    ASSERT_EQ(m_output->state->overlayPlanes().size(), 1U);
    EXPECT_FALSE(Monitor::selectOverlayCandidate(*m_monitor));
    EXPECT_TRUE(m_output->state->overlayPlanes().empty());
    EXPECT_FALSE(m_monitor->hasActiveOverlay());
#endif
}

TEST_F(ScalingOverlayAndAsyncQueue, TwoSlotCommitCoordinatorQueuesMatchesByIdAndRecoversOnFailure) {
    *CConfigValue<Config::BOOL>("render:async_commit").ptr() = true;

    auto& coord = *m_monitor->m_commitCoordinator;
    ASSERT_TRUE(coord.asyncEnabled());
    ASSERT_TRUE(coord.supportsQueuedOverlap());
    EXPECT_TRUE(coord.canBeginFrame());
    EXPECT_EQ(coord.pendingCount(), 0U);
    EXPECT_TRUE(coord.shouldForwardCommitEvent());

    // Submit slot 1 (id = 10)
    COutputCommitCoordinator::SFrame f1{.kind = COutputCommitCoordinator::FRAME_COMPOSED, .copyFBPrepared = true};
    EXPECT_EQ(coord.submit(std::move(f1)), COutputCommitCoordinator::SUBMIT_ASYNC);
    EXPECT_EQ(coord.pendingCount(), 1U);
    EXPECT_TRUE(coord.hasPendingCommit());
    EXPECT_TRUE(coord.canBeginFrame());
    EXPECT_TRUE(coord.ownsCommit(10));
    EXPECT_FALSE(coord.shouldForwardCommitEvent());

    // Submit slot 2 (id = 11) while slot 1 is still in flight
    COutputCommitCoordinator::SFrame f2{.kind = COutputCommitCoordinator::FRAME_COMPOSED, .copyFBPrepared = true};
    EXPECT_EQ(coord.submit(std::move(f2)), COutputCommitCoordinator::SUBMIT_ASYNC);
    EXPECT_EQ(coord.pendingCount(), 2U);
    EXPECT_FALSE(coord.canBeginFrame());
    EXPECT_TRUE(coord.ownsCommit(10));
    EXPECT_TRUE(coord.ownsCommit(11));

    // 3rd submit while full is rejected cleanly without issuing a conflicting synchronous commit
    const int                        syncBefore = m_output->m_syncCommitCalls;
    COutputCommitCoordinator::SFrame f3{.kind = COutputCommitCoordinator::FRAME_COMPOSED, .copyFBPrepared = true};
    EXPECT_EQ(coord.submit(std::move(f3)), COutputCommitCoordinator::SUBMIT_FAILED);
    EXPECT_EQ(m_output->m_syncCommitCalls, syncBefore);
    EXPECT_EQ(coord.pendingCount(), 2U);

    // Defer a state commit; it must wait until BOTH queued async commits complete
    EXPECT_TRUE(coord.deferStateCommit());

    int  commitEvents = 0;
    auto listener     = m_monitor->m_events.commit.listen([&commitEvents] { ++commitEvents; });

    // Complete commit results and present out-of-order by commitID
    coord.onCommitResult({.id = 11, .status = Aquamarine::IOutput::AQ_OUTPUT_COMMIT_SUBMITTED});
    coord.onCommitResult({.id = 10, .status = Aquamarine::IOutput::AQ_OUTPUT_COMMIT_SUBMITTED});
    EXPECT_EQ(commitEvents, 2);

    coord.onPresented(11, true);
    EXPECT_EQ(coord.pendingCount(), 1U);
    EXPECT_FALSE(coord.ownsCommit(11));
    EXPECT_TRUE(coord.ownsCommit(10));
    EXPECT_TRUE(coord.canBeginFrame());
    EXPECT_EQ(m_output->m_syncCommitCalls, syncBefore);

    coord.onPresented(10, true);
    EXPECT_EQ(coord.pendingCount(), 0U);
    EXPECT_FALSE(coord.hasPendingCommit());
    EXPECT_TRUE(coord.shouldForwardCommitEvent());
    EXPECT_EQ(m_output->m_syncCommitCalls, syncBefore + 1);

    // Failure recovery on one of two queued slots leaves surviving slot intact and never stalls
    COutputCommitCoordinator::SFrame f4{.kind = COutputCommitCoordinator::FRAME_COMPOSED, .copyFBPrepared = true};
    COutputCommitCoordinator::SFrame f5{.kind = COutputCommitCoordinator::FRAME_COMPOSED, .copyFBPrepared = true};
    EXPECT_EQ(coord.submit(std::move(f4)), COutputCommitCoordinator::SUBMIT_ASYNC); // id = 12
    EXPECT_EQ(coord.submit(std::move(f5)), COutputCommitCoordinator::SUBMIT_ASYNC); // id = 13
    ASSERT_EQ(coord.pendingCount(), 2U);

    const int schedBefore = m_output->m_scheduleFrameCalls;
    coord.onCommitResult({.id = 12, .status = Aquamarine::IOutput::AQ_OUTPUT_COMMIT_FAILED, .error = EBUSY});
    EXPECT_EQ(coord.pendingCount(), 1U);
    EXPECT_FALSE(coord.ownsCommit(12));
    EXPECT_TRUE(coord.ownsCommit(13));
    EXPECT_TRUE(coord.canBeginFrame());

    dispatchIdle();
    EXPECT_GT(m_output->m_scheduleFrameCalls, schedBefore);

    // Failed presentation of surviving slot drains cleanly without leaking or stalling
    coord.onPresented(13, false);
    EXPECT_EQ(coord.pendingCount(), 0U);
    EXPECT_FALSE(coord.hasPendingCommit());
    EXPECT_TRUE(coord.canBeginFrame());

    // cancelPending drains both slots cleanly
    COutputCommitCoordinator::SFrame f6{.kind = COutputCommitCoordinator::FRAME_COMPOSED, .copyFBPrepared = true};
    COutputCommitCoordinator::SFrame f7{.kind = COutputCommitCoordinator::FRAME_COMPOSED, .copyFBPrepared = true};
    EXPECT_EQ(coord.submit(std::move(f6)), COutputCommitCoordinator::SUBMIT_ASYNC);
    EXPECT_EQ(coord.submit(std::move(f7)), COutputCommitCoordinator::SUBMIT_ASYNC);
    ASSERT_EQ(coord.pendingCount(), 2U);
    coord.cancelPending();
    EXPECT_EQ(coord.pendingCount(), 0U);
    EXPECT_FALSE(coord.hasPendingCommit());
    EXPECT_TRUE(coord.canBeginFrame());
}

TEST_F(ScalingOverlayAndAsyncQueue, FrameSchedulerEnablesTripleBufferingWithQueuedAsyncCommit) {
    *CConfigValue<Config::BOOL>("render:new_render_scheduling").ptr() = true;
    *CConfigValue<Config::BOOL>("render:async_commit").ptr()          = true;

    ASSERT_TRUE(m_monitor->m_commitCoordinator->asyncEnabled());
    ASSERT_TRUE(m_monitor->m_commitCoordinator->supportsQueuedOverlap());

    auto& sched = *m_monitor->m_frameScheduler;
    EXPECT_EQ(sched.tripleBufferFrames(), 0);

    // Heavy transition engages triple-buffer hysteresis even with async_commit enabled
    sched.notifyHeavyTransition();
    EXPECT_GE(sched.tripleBufferFrames(), 4);

    // Heavy GPU frame completion (exceeding 120Hz 8.33ms interval) engages full hysteresis
    const auto now = CMonitorFrameScheduler::stc::now();
    sched.recordRenderTime(12ms, now - 16ms, true);
    sched.recordRenderTime(12ms, now - 8ms, true);
    sched.recordRenderTime(12ms, now, true);
    sched.onSyncFired();
    EXPECT_GE(sched.tripleBufferFrames(), 10);
}

#ifdef AQUAMARINE_HAS_OVERLAY_PLANES
TEST_F(ScalingOverlayAndAsyncQueue, OverlayBufferLocksOnlyOnSuccessfulBackendLockedCommit) {
    auto& coord = *m_monitor->m_commitCoordinator;

    // Clearing an active overlay before commit never locks the buffer.
    {
        auto buf = makeShared<CTestOverlayBuffer>();
        m_output->state->setOverlayPlanes({Aquamarine::SOverlayPlaneState{.buffer = buf}});
        m_monitor->m_scanout.setPendingOverlayBuffer(buf);
        m_monitor->clearActiveOverlay(false);

        EXPECT_EQ(buf->m_lockCalls, 0);
        EXPECT_FALSE(buf->locked());
        EXPECT_TRUE(m_monitor->takePendingOverlayBuffer().expired());
        EXPECT_TRUE(m_output->state->overlayPlanes().empty());
    }

    // Failed synchronous commit must never lock the overlay buffer.
    {
        *CConfigValue<Config::BOOL>("render:async_commit").ptr() = false;
        m_output->m_syncCommitResult                             = false;

        auto buf             = makeShared<CTestOverlayBuffer>();
        buf->lockedByBackend = true;
        m_output->state->setOverlayPlanes({Aquamarine::SOverlayPlaneState{.buffer = buf}});
        m_monitor->m_scanout.setPendingOverlayBuffer(buf);

        COutputCommitCoordinator::SFrame frame{
            .kind           = COutputCommitCoordinator::FRAME_COMPOSED,
            .overlayBuffer  = m_monitor->takePendingOverlayBuffer(),
            .copyFBPrepared = true,
        };
        EXPECT_EQ(coord.submit(std::move(frame)), COutputCommitCoordinator::SUBMIT_FAILED);
        EXPECT_EQ(buf->m_lockCalls, 0);
        EXPECT_FALSE(buf->locked());
        m_output->m_syncCommitResult = true;
    }

    // Successful synchronous commit with lockedByBackend == false does not lock.
    {
        auto buf             = makeShared<CTestOverlayBuffer>();
        buf->lockedByBackend = false;
        m_output->state->setOverlayPlanes({Aquamarine::SOverlayPlaneState{.buffer = buf}});
        m_monitor->m_scanout.setPendingOverlayBuffer(buf);

        COutputCommitCoordinator::SFrame frame{
            .kind           = COutputCommitCoordinator::FRAME_COMPOSED,
            .overlayBuffer  = m_monitor->takePendingOverlayBuffer(),
            .copyFBPrepared = true,
        };
        EXPECT_EQ(coord.submit(std::move(frame)), COutputCommitCoordinator::SUBMIT_SYNCHRONOUS);
        EXPECT_EQ(buf->m_lockCalls, 0);
        EXPECT_FALSE(buf->locked());
    }

    // Successful synchronous commit with lockedByBackend == true locks once and unlocks on backendRelease.
    {
        auto buf             = makeShared<CTestOverlayBuffer>();
        buf->lockedByBackend = true;
        m_output->state->setOverlayPlanes({Aquamarine::SOverlayPlaneState{.buffer = buf}});
        m_monitor->m_scanout.setPendingOverlayBuffer(buf);

        COutputCommitCoordinator::SFrame frame{
            .kind           = COutputCommitCoordinator::FRAME_COMPOSED,
            .overlayBuffer  = m_monitor->takePendingOverlayBuffer(),
            .copyFBPrepared = true,
        };
        EXPECT_EQ(coord.submit(std::move(frame)), COutputCommitCoordinator::SUBMIT_SYNCHRONOUS);
        EXPECT_EQ(buf->m_lockCalls, 1);
        EXPECT_TRUE(buf->locked());

        buf->events.backendRelease.emit();
        EXPECT_EQ(buf->m_unlockCalls, 1);
        EXPECT_FALSE(buf->locked());
    }

    // Async commit: failed result never locks; submitted result locks once when backend locked.
    {
        *CConfigValue<Config::BOOL>("render:async_commit").ptr() = true;
        ASSERT_TRUE(coord.asyncEnabled());

        auto failBuf             = makeShared<CTestOverlayBuffer>();
        failBuf->lockedByBackend = false;
        m_output->state->setOverlayPlanes({Aquamarine::SOverlayPlaneState{.buffer = failBuf}});
        m_monitor->m_scanout.setPendingOverlayBuffer(failBuf);

        COutputCommitCoordinator::SFrame failFrame{
            .kind           = COutputCommitCoordinator::FRAME_COMPOSED,
            .overlayBuffer  = m_monitor->takePendingOverlayBuffer(),
            .copyFBPrepared = true,
        };
        ASSERT_EQ(coord.submit(std::move(failFrame)), COutputCommitCoordinator::SUBMIT_ASYNC);
        const uint64_t failId = m_output->m_submittedIds.back();
        coord.onCommitResult({.id = failId, .status = Aquamarine::IOutput::AQ_OUTPUT_COMMIT_FAILED, .error = EBUSY});
        EXPECT_EQ(failBuf->m_lockCalls, 0);
        EXPECT_FALSE(failBuf->locked());

        auto okBuf             = makeShared<CTestOverlayBuffer>();
        okBuf->lockedByBackend = false;
        m_output->state->setOverlayPlanes({Aquamarine::SOverlayPlaneState{.buffer = okBuf}});
        m_monitor->m_scanout.setPendingOverlayBuffer(okBuf);

        COutputCommitCoordinator::SFrame okFrame{
            .kind           = COutputCommitCoordinator::FRAME_COMPOSED,
            .overlayBuffer  = m_monitor->takePendingOverlayBuffer(),
            .copyFBPrepared = true,
        };
        ASSERT_EQ(coord.submit(std::move(okFrame)), COutputCommitCoordinator::SUBMIT_ASYNC);
        EXPECT_EQ(okBuf->m_lockCalls, 0);

        okBuf->lockedByBackend = true;
        const uint64_t okId    = m_output->m_submittedIds.back();
        coord.onCommitResult({.id = okId, .status = Aquamarine::IOutput::AQ_OUTPUT_COMMIT_SUBMITTED});
        EXPECT_EQ(okBuf->m_lockCalls, 1);
        EXPECT_TRUE(okBuf->locked());

        okBuf->events.backendRelease.emit();
        EXPECT_EQ(okBuf->m_unlockCalls, 1);
        EXPECT_FALSE(okBuf->locked());
        coord.onPresented(okId, true);
    }
}

TEST(OverlayRoundedCornerGeometry, AllowsInsetVideoSubsurfaceInsideRoundedWindow) {
    const CBox               outer{100, 100, 1000, 700};
    const Math::SCornerRadii rounded{12.F};

    // Inset video player area (below titlebar / browser chrome, away from all 4 rounded corners) is clean.
    const CBox insetVideo{100, 148, 1000, 560};
    EXPECT_FALSE(boxIntersectsRoundedCorners(insetVideo, outer, rounded));

    // Centered Picture-in-Picture / video box with margins on all sides is clean.
    const CBox centeredVideo{120, 120, 960, 660};
    EXPECT_FALSE(boxIntersectsRoundedCorners(centeredVideo, outer, rounded));

    // Touching top-left or bottom-right rounded corner must be rejected.
    EXPECT_TRUE(boxIntersectsRoundedCorners(CBox{100, 100, 400, 300}, outer, rounded));
    EXPECT_TRUE(boxIntersectsRoundedCorners(CBox{700, 500, 400, 300}, outer, rounded));

    // Extending outside the parent window box is conservatively treated as intersecting.
    EXPECT_TRUE(boxIntersectsRoundedCorners(CBox{90, 200, 500, 300}, outer, rounded));

    // Non-rounded window always returns false.
    EXPECT_FALSE(boxIntersectsRoundedCorners(outer, outer, Math::SCornerRadii{}));
}

TEST(OverlayTestKey, MatchesOnlyWhenSurfaceFormatModifierBoxesAndRangeMatch) {
    const CBox      src{0, 0, 1920, 1080};
    const CBox      dst{100, 148, 960, 540};

    SOverlayTestKey key{
        .format     = DRM_FORMAT_NV12,
        .modifier   = DRM_FORMAT_MOD_LINEAR,
        .size       = {1920, 1080},
        .srcBox     = src,
        .dstBox     = dst,
        .colorRange = Aquamarine::AQ_OUTPUT_COLOR_RANGE_LIMITED,
    };

    EXPECT_TRUE(key.matches(nullptr, DRM_FORMAT_NV12, DRM_FORMAT_MOD_LINEAR, {1920, 1080}, src, dst, Aquamarine::AQ_OUTPUT_COLOR_RANGE_LIMITED));
    EXPECT_FALSE(key.matches(nullptr, DRM_FORMAT_XRGB8888, DRM_FORMAT_MOD_LINEAR, {1920, 1080}, src, dst, Aquamarine::AQ_OUTPUT_COLOR_RANGE_LIMITED));
    EXPECT_FALSE(key.matches(nullptr, DRM_FORMAT_NV12, DRM_FORMAT_MOD_LINEAR, {1920, 1080}, src, CBox{101, 148, 960, 540}, Aquamarine::AQ_OUTPUT_COLOR_RANGE_LIMITED));
    EXPECT_FALSE(key.matches(nullptr, DRM_FORMAT_NV12, DRM_FORMAT_MOD_LINEAR, {1920, 1080}, src, dst, Aquamarine::AQ_OUTPUT_COLOR_RANGE_FULL));
}
#endif
