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
#include <render/Framebuffer.hpp>
#include <render/Renderer.hpp>
#include <render/SyncFDManager.hpp>

#include <aquamarine/allocator/Swapchain.hpp>
#include <aquamarine/backend/Backend.hpp>
#include <aquamarine/output/Output.hpp>
#include <gtest/gtest.h>

#include <chrono>
#include <memory>

using namespace Monitor;
using namespace std::chrono_literals;

namespace {
    class CPacingTestOutput : public Aquamarine::IOutput {
      public:
        CPacingTestOutput() {
            swapchain = Aquamarine::CSwapchain::create(nullptr, nullptr);
            state->setEnabled(false);
        }

        bool commit() override {
            ++m_commitCalls;
            return m_commitResult;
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

        bool m_commitResult = true;
        int  m_commitCalls  = 0;
    };

    class CPacingTestRenderer : public Render::IHyprRenderer {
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

class CFrameSchedulerPacingTest : public ::testing::Test {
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

        *CConfigValue<Config::BOOL>("render:new_render_scheduling").ptr() = true;
        *CConfigValue<Config::BOOL>("render:async_commit").ptr()          = false;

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
        Core::compositor()->m_sessionActive = true;

        EventLoop::mgr()    = makeUnique<EventLoop::CEventLoopManager>(m_display.get(), Core::compositor()->m_wlEventLoop);
        Render::renderer()  = makeUnique<CPacingTestRenderer>();
        PROTO::presentation = makeUnique<CPresentationProtocol>(&wp_presentation_interface, 2, "pacing-presentation-test");

        m_output                            = makeShared<CPacingTestOutput>();
        m_monitor                           = makeShared<CMonitor>(m_output);
        m_monitor->m_self                   = m_monitor;
        m_monitor->m_name                   = "TEST-1";
        m_monitor->m_enabled                = true;
        m_monitor->m_refreshRate            = 60.F;
        m_monitor->m_size                   = {1920, 1080};
        m_monitor->m_pixelSize              = {1920, 1080};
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

    CMonitorFrameScheduler& sched() {
        return *m_monitor->m_frameScheduler;
    }

    void dispatchIdle() {
        wl_event_loop_dispatch_idle(Core::compositor()->m_wlEventLoop);
    }

    void seedPresenting(CMonitorFrameScheduler::stc::time_point wakeup, CMonitorFrameScheduler::stc::time_point target, bool jitDeferred) {
        sched().m_presentingFrame = CMonitorFrameScheduler::SInFlightFrame{
            .scheduledWakeup = wakeup,
            .renderBegun     = wakeup,
            .targetVBlank    = target,
            .jitDeferred     = jitDeferred,
        };
    }

    void seedStaged(CMonitorFrameScheduler::stc::time_point wakeup, std::optional<CMonitorFrameScheduler::stc::time_point> target, bool thirdSyncDone, int tbFrames) {
        sched().m_stagedFrame = CMonitorFrameScheduler::SInFlightFrame{
            .scheduledWakeup = wakeup,
            .renderBegun     = wakeup,
            .targetVBlank    = target,
            .jitDeferred     = false,
        };
        sched().m_pendingThird       = true;
        sched().m_thirdSyncDone      = thirdSyncDone;
        sched().m_tripleBufferFrames = tbFrames;
        sched().m_renderAtFrame      = false;
    }

    bool renderAtFrame() const {
        return m_monitor->m_frameScheduler->m_renderAtFrame;
    }
    bool pendingThird() const {
        return m_monitor->m_frameScheduler->m_pendingThird;
    }
    bool thirdSyncDone() const {
        return m_monitor->m_frameScheduler->m_thirdSyncDone;
    }
    bool hasPresentingFrame() const {
        return m_monitor->m_frameScheduler->m_presentingFrame.has_value();
    }
    bool hasStagedFrame() const {
        return m_monitor->m_frameScheduler->m_stagedFrame.has_value();
    }

    std::unique_ptr<wl_display, decltype(&wl_display_destroy)> m_display{nullptr, wl_display_destroy};
    SP<CPacingTestOutput>                                      m_output;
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

TEST_F(CFrameSchedulerPacingTest, OverlappingThirdFramePreservesPresentingMissTracking) {
    const auto now      = CMonitorFrameScheduler::stc::now();
    const auto interval = m_monitor->refreshInterval();
    const auto targetN  = now;

    seedPresenting(targetN - 10ms, targetN, true);
    seedStaged(targetN - 2ms, std::nullopt, true, 4);

    // Prevent the doLater from committing yet so we inspect onPresented directly.
    m_output->m_commitResult = false;
    m_monitor->m_commitCoordinator->stageRenderedDamage(CRegion{}, false);

    const auto marginBefore = sched().safetyMargin();
    EXPECT_EQ(sched().droppedVBlanks(), 0U);

    // Frame N presents one full refresh late while Frame N+1 is staged.
    sched().onPresented(targetN + interval);

    EXPECT_GE(sched().droppedVBlanks(), 1U);
    EXPECT_GT(sched().safetyMargin(), marginBefore);
}

TEST_F(CFrameSchedulerPacingTest, FailedStagedCommitRestoresFrameSchedulingWithoutFreezing) {
    const auto now = CMonitorFrameScheduler::stc::now();

    seedPresenting(now - 10ms, now, false);
    seedStaged(now - 2ms, std::nullopt, true, 4);

    m_output->m_commitResult = false;
    m_monitor->m_commitCoordinator->stageRenderedDamage(CRegion{}, false);

    sched().onPresented(now);
    dispatchIdle();

    EXPECT_EQ(m_output->m_commitCalls, 1);
    EXPECT_TRUE(renderAtFrame());
    EXPECT_FALSE(pendingThird());
    EXPECT_FALSE(thirdSyncDone());
    EXPECT_FALSE(hasStagedFrame());
}

TEST_F(CFrameSchedulerPacingTest, SuccessfulStagedCommitPromotesStagedSlotToPresenting) {
    const auto now          = CMonitorFrameScheduler::stc::now();
    const auto stagedTarget = now + 33ms;

    seedPresenting(now - 10ms, now, false);
    seedStaged(now - 2ms, stagedTarget, false, 0);

    m_output->m_commitResult = true;
    m_monitor->m_commitCoordinator->stageRenderedDamage(CRegion{}, true);

    sched().onPresented(now);
    dispatchIdle();

    EXPECT_EQ(m_output->m_commitCalls, 1);
    EXPECT_TRUE(renderAtFrame());
    EXPECT_FALSE(hasStagedFrame());
    EXPECT_TRUE(hasPresentingFrame());
    ASSERT_TRUE(sched().targetVBlank().has_value());
    EXPECT_EQ(*sched().targetVBlank(), stagedTarget);
}

TEST_F(CFrameSchedulerPacingTest, CancelledPresentWithStagedThirdFrameRestoresFrameScheduling) {
    const auto now = CMonitorFrameScheduler::stc::now();

    seedPresenting(now - 10ms, now, false);
    seedStaged(now - 2ms, std::nullopt, true, 4);
    m_monitor->m_commitCoordinator->stageRenderedDamage(CRegion{}, false);

    EXPECT_FALSE(renderAtFrame());
    EXPECT_TRUE(pendingThird());

    // Simulate a modeset cancelling the in-flight page-flip (presented=false, commitID=0).
    sched().onPresentFailed();

    EXPECT_TRUE(renderAtFrame());
    EXPECT_FALSE(pendingThird());
    EXPECT_FALSE(thirdSyncDone());
    EXPECT_FALSE(hasPresentingFrame());
    EXPECT_FALSE(hasStagedFrame());
    EXPECT_FALSE(m_monitor->m_commitCoordinator->hasStagedRender());
}
